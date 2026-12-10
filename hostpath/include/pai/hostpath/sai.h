// Host path backend in the Ethernet switch, through SAI.
//
// SaiSwitch loads a SAI implementation at run time (sai_api_initialize,
// sai_api_query) and creates its switch. SaiBackend lifts frames there: each
// rule becomes ingress ACL entries that trap to a user-defined host
// interface trap (one trap group and packet policer per rated rule), and
// frames go to and from the host through one netdev host interface per
// switch port. Lifted frames are checked against the rules again before they
// are delivered, so the host only sees what the rules ask for even where the
// switch hands the netdev more.
//
// Linux only (AF_PACKET); bringing the netdevs up needs CAP_NET_ADMIN.
//
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <pai/hostpath/hostpath.h>

namespace pai::hostpath {

// Ethernet port counters (RFC 2863 interfaces, RFC 2819 etherStats); a
// counter the switch does not keep reads 0.
struct PortCounters {
    uint64_t in_octets = 0, in_ucast = 0, in_mcast = 0, in_bcast = 0, in_errors = 0, in_discards = 0;
    uint64_t out_octets = 0, out_ucast = 0, out_mcast = 0, out_bcast = 0, out_errors = 0, out_discards = 0;
    uint64_t crc_align_errors = 0, undersize = 0, oversize = 0;
    // Frames by length: 64, 65-127, 128-255, 256-511, 512-1023, 1024-1518,
    // 1519-2047, 2048-4095, 4096-9216, 9217-16383 octets.
    uint64_t in_sizes[10] = {}, out_sizes[10] = {};
};

class SaiSwitch {
public:
    struct Options {
        std::string library = "libsai.so";
        // Values for the SAI service method table (profile_get_value).
        std::map<std::string, std::string> profile;
    };
    // One per process, as SAI itself. nullptr and `error` set on failure.
    static std::unique_ptr<SaiSwitch> open(const Options& options, std::string* error);
    ~SaiSwitch();
    SaiSwitch(const SaiSwitch&) = delete;
    SaiSwitch& operator=(const SaiSwitch&) = delete;

    uint64_t id() const { return switch_; }
    // SAI API method table (sai_api_t), nullptr if not provided.
    void* api(int sai_api) const;
    // The switch's ports and their hardware lanes.
    std::vector<uint64_t> ports() const;
    std::vector<uint32_t> lanes(uint64_t port) const;
    // The port whose lanes include `lane`, 0 if none.
    uint64_t port_by_lane(uint32_t lane) const;
    // The port's counters; false if the switch has no port statistics.
    bool port_counters(uint64_t port, PortCounters& out) const;

private:
    SaiSwitch() = default;
    void* lib_ = nullptr;
    void* query_ = nullptr;
    void* uninit_ = nullptr;
    uint64_t switch_ = 0;
};

class SaiBackend final : public Backend {
public:
    struct Port {
        uint64_t sai_port = 0;
        std::string netdev;  // name of the host interface created for the port
    };
    struct Config {
        // Uplink ports by the index rules and packets use (an OpenOLT NNI
        // intf_id, say).
        std::map<uint32_t, Port> uplinks;
        // The switch port facing each PAI PON port, for subscriber rules.
        std::map<pai_object_id_t, Port> pon_ports;
        uint32_t cpu_queue = 7;  // trap groups' CPU queue
    };

    SaiBackend(SaiSwitch& sw, Config config);
    ~SaiBackend() override;
    // Creates the host interfaces, the ACL table and the default trap, and
    // starts reading the netdevs.
    pai_status_t start();
    void stop();

    const char* name() const override { return "sai"; }
    bool lifts(Side side) const override;
    bool lifts_in_switch() const override { return true; }
    // Subscriber rules scoped to the OLT, to a configured PON port, or to a
    // GEM port the switch tells apart by its tags (Rule::in_switch: internal
    // tag and line VID, or a line VID of its own); uplink rules on a
    // configured uplink or all of them.
    pai_status_t add(const Rule& rule, uint64_t* handle) override;
    pai_status_t remove(uint64_t handle) override;
    // Into the switch towards the PON port: the frame's tag set to the line
    // VID (pushed or rewritten), then the GEM port's internal tag pushed;
    // NOT_SUPPORTED without either.
    pai_status_t send_to_subscriber(const Downstream& to, std::span<const uint8_t> frame) override;
    pai_status_t send_to_uplink(uint32_t port, std::span<const uint8_t> frame) override;

private:
    struct Installed {
        Rule rule;
        std::vector<uint64_t> entries;  // ACL entries
        uint64_t policer = 0, group = 0, trap = 0;
    };
    struct Netdev {
        int fd = -1;
        Side side = Side::Uplink;
        uint32_t uplink = 0;
        pai_object_id_t pon_port = PAI_NULL_OBJECT_ID;
        uint64_t hostif = 0;
        std::string name;
    };
    pai_status_t open_netdev(const Port& port, Netdev& nd);
    pai_status_t entries(const Rule& rule, uint64_t trap, std::vector<uint64_t>& out);
    void release(Installed& in);
    void run();
    void received(const Netdev& nd, std::vector<uint8_t>&& frame);
    pai_status_t write(int fd, std::span<const uint8_t> frame);

    SaiSwitch& sw_;
    Config cfg_;
    std::mutex m_;
    std::map<uint64_t, Installed> rules_;
    uint64_t next_ = 1;
    std::vector<Netdev> netdevs_;
    uint64_t table_ = 0, table_entry_ = 0, default_group_ = 0, default_trap_ = 0;
    int stop_fd_ = -1;
    std::atomic<bool> running_{false};
    std::thread reader_;
};

// Multicast replication in the switch (SAI L2MC). A stream entering on an
// uplink in a multicast VLAN is copied, by its (*,G) entry, out of each
// switch port facing a PON port with members; the PON MAC sends it once
// there, on the PON port's multicast GEM port. Unknown groups are not
// flooded. Ports join the VLAN tagged.
class SaiMulticast {
public:
    struct Group {
        uint16_t vid = 0;
        uint32_t address = 0;        // IPv4 group address, host byte order
        std::set<uint64_t> uplinks;  // SAI ports the stream enters on
        std::set<uint64_t> outputs;  // SAI ports facing PON ports with members
        bool operator==(const Group&) const = default;
    };

    explicit SaiMulticast(SaiSwitch& sw);
    // Removes what it created.
    ~SaiMulticast();
    SaiMulticast(const SaiMulticast&) = delete;
    SaiMulticast& operator=(const SaiMulticast&) = delete;

    // Makes the switch's groups those of `want`, one per VID and address:
    // what is no longer wanted goes first. A VLAN the switch already has is
    // refused (ITEM_ALREADY_EXISTS): this class owns its multicast VLANs.
    pai_status_t sync(const std::vector<Group>& want);
    std::vector<Group> groups() const;

    // SAI objects, for inspection: the VLAN of `vid`, the L2MC group of a VID
    // and address (0 if none) and its members.
    uint64_t vlan(uint16_t vid) const;
    uint64_t l2mc_group(uint16_t vid, uint32_t address) const;
    std::vector<uint64_t> l2mc_members(uint16_t vid, uint32_t address) const;

private:
    struct Vlan {
        uint64_t oid = 0;
        std::map<uint64_t, uint64_t> members;  // SAI port -> VLAN member
    };
    struct Installed {
        Group group;
        uint64_t oid = 0;                      // L2MC group
        std::map<uint64_t, uint64_t> members;  // SAI port -> L2MC group member
        bool entry = false;
    };
    using Key = std::pair<uint16_t, uint32_t>;
    pai_status_t bridge_port(uint64_t port, uint64_t* out);
    pai_status_t remove_group(Installed& in);
    pai_status_t entry(const Installed& in, bool create);
    // Dynamic FDB entries learnt on the VLAN (and bridge port) hold it.
    void flush(uint64_t vlan, uint64_t bridge_port);
    pai_status_t remove_vlan_member(uint64_t vlan, uint64_t port, uint64_t member);
    void clear();

    SaiSwitch& sw_;
    mutable std::mutex m_;
    std::map<uint64_t, uint64_t> bridge_ports_;  // SAI port -> bridge port
    std::set<uint64_t> own_bridge_ports_;        // created here
    std::map<uint16_t, Vlan> vlans_;
    std::map<Key, Installed> groups_;
};

}  // namespace pai::hostpath
