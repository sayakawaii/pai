// Host path: protocol frames lifted from subscribers or the uplink to the
// host, and frames sent back, behind one API whatever hardware lifts them
// (docs/adr/0005-host-path.md).
//
// A Backend is one piece of hardware that can lift frames: the PON MAC
// through PAI traps (PonBackend), or the switch behind it through SAI ACL
// traps (SaiBackend, pai/hostpath/sai.h). HostPath routes each rule to a backend, adds the
// subscriber's identity to every lifted frame and sends frames to a
// subscriber or an uplink port. Optional: PAI itself does not need it.
//
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include <pai/pai.h>

namespace pai::hostpath {

enum class Protocol : uint32_t {
    Eapol = PAI_TRAP_PROTOCOL_EAPOL,
    Dhcpv4 = PAI_TRAP_PROTOCOL_DHCPV4,
    Dhcpv6 = PAI_TRAP_PROTOCOL_DHCPV6,
    Igmp = PAI_TRAP_PROTOCOL_IGMP,
    Mld = PAI_TRAP_PROTOCOL_MLD,
    PppoeDiscovery = PAI_TRAP_PROTOCOL_PPPOE_DISCOVERY,
    Arp = PAI_TRAP_PROTOCOL_ARP,
    Nd = PAI_TRAP_PROTOCOL_ND,
    Cfm = PAI_TRAP_PROTOCOL_CFM,
    Custom = PAI_TRAP_PROTOCOL_CUSTOM,
};

enum class Action : uint32_t {
    Trap = PAI_TRAP_ACTION_TRAP,  // to the host only
    Copy = PAI_TRAP_ACTION_COPY,  // to the host and forwarded
    Drop = PAI_TRAP_ACTION_DROP,
};

// Where frames come from: subscribers (upstream on the PON) or an uplink
// (network side of the switch).
enum class Side { Subscriber, Uplink };

inline constexpr uint32_t kAllUplinks = 0xFFFFFFFF;

struct Match {
    Protocol protocol = Protocol::Eapol;
    // Outer VID as the frame arrives (on the PON for subscriber rules):
    // PAI_VLAN_ANY, PAI_VLAN_UNTAGGED or 0..4094.
    uint16_t outer_vid = PAI_VLAN_ANY;
    // Custom only.
    std::optional<uint16_t> ethertype;
    std::optional<uint8_t> ip_protocol;
    std::optional<uint16_t> l4_port;
};

// How the frames of a GEM-port rule look in the switch: on the PON port's
// switch port, outermost the GEM port's internal tag or its line VID, and
// under an internal tag the line VID (PAI_VLAN_ANY: any, PAI_VLAN_UNTAGGED:
// none).
struct InSwitch {
    pai_object_id_t pon_port = PAI_NULL_OBJECT_ID;
    uint16_t outer_vid = PAI_VLAN_ANY;
    uint16_t inner_vid = PAI_VLAN_ANY;
    bool operator==(const InSwitch&) const = default;
};

struct Rule {
    Side side = Side::Subscriber;
    Match match;
    // Subscriber rules: the OLT (PAI_NULL_OBJECT_ID), a PON port, an ONU or a
    // GEM port. Uplink rules: an uplink port or kAllUplinks.
    pai_object_id_t scope = PAI_NULL_OBJECT_ID;
    uint32_t uplink_port = kAllUplinks;
    Action action = Action::Trap;
    std::optional<uint32_t> rate_pps;
    // Set by HostPath on a rule scoped to a GEM port from its UNI bindings,
    // for backends that lift in the switch; kept up to date as bindings
    // change.
    std::optional<InSwitch> in_switch;
};

using RuleId = uint64_t;

struct Subscriber {
    pai_object_id_t pon_port = PAI_NULL_OBJECT_ID;
    pai_object_id_t onu = PAI_NULL_OBJECT_ID;
    pai_object_id_t gem_port = PAI_NULL_OBJECT_ID;
    uint16_t gem_id = 0;
    std::optional<uint32_t> uni;  // when a UNI binding covers the frame
};

struct Packet {
    Side side = Side::Subscriber;
    RuleId rule = 0;
    std::vector<uint8_t> frame;
    uint16_t outer_vid = PAI_VLAN_UNTAGGED;  // of `frame`
    Subscriber subscriber;                   // Side::Subscriber
    uint32_t uplink_port = 0;                // Side::Uplink
};

// Which UNI of an ONU a GEM port carries, for which subscriber VID; and,
// for a backend that lifts subscriber frames in the switch, how the switch
// tells the GEM port apart: its line VID on the PON port (1:1 VLANs) or its
// internal tag (PAI_GEM_PORT_ATTR_INTERNAL_TAG, N:1 VLANs). Frames of `vid`
// cross the switch with `line_vid` pushed over them (line_push) or with
// their tag translated to it; HostPath undoes that on lifted frames and does
// it on frames sent through the switch.
struct UniBinding {
    pai_object_id_t pon_port = PAI_NULL_OBJECT_ID;
    pai_object_id_t onu = PAI_NULL_OBJECT_ID;
    pai_object_id_t gem_port = PAI_NULL_OBJECT_ID;
    uint16_t gem_id = 0;
    uint32_t uni = 0;
    uint16_t vid = PAI_VLAN_ANY;       // subscriber VID on the PON
    uint16_t line_vid = PAI_VLAN_ANY;  // VID the switch sees, if unique to this GEM port
    bool line_push = false;
    uint16_t internal_tag = 0;         // 0: none; the same on every binding of the GEM port
};

// A frame a backend lifted. Backends that know the GEM port set it; others
// set the PON port and the outer VID the frame carried in the switch, and
// HostPath finds the GEM port through the UNI bindings.
struct Lifted {
    uint64_t handle = 0;  // the backend's rule handle
    Side side = Side::Subscriber;
    std::vector<uint8_t> frame;
    pai_object_id_t pon_port = PAI_NULL_OBJECT_ID;
    pai_object_id_t onu = PAI_NULL_OBJECT_ID;
    pai_object_id_t gem_port = PAI_NULL_OBJECT_ID;
    uint16_t gem_id = 0;
    uint16_t line_vid = PAI_VLAN_UNTAGGED;  // when gem_port is not set
    uint32_t uplink_port = 0;
};

// Where a frame for a subscriber goes. A backend that sends into the GEM
// port uses gem_port; one that sends into the switch towards the PON port
// needs the line VID or internal tag the PON MAC selects the GEM port by.
struct Downstream {
    pai_object_id_t pon_port = PAI_NULL_OBJECT_ID;
    pai_object_id_t gem_port = PAI_NULL_OBJECT_ID;
    // From the binding for the frame's outer VID: the frame crosses the
    // switch with line_vid pushed (line_push) or its tag rewritten to it.
    uint16_t line_vid = PAI_VLAN_ANY;  // PAI_VLAN_ANY: none
    bool line_push = false;
    uint16_t internal_tag = 0;
};

class Backend {
public:
    using Sink = std::function<void(Lifted&&)>;
    virtual ~Backend() = default;
    virtual const char* name() const = 0;
    virtual bool lifts(Side side) const = 0;
    // Whether subscriber rules depend on Rule::in_switch.
    virtual bool lifts_in_switch() const { return false; }
    // PAI_STATUS_NOT_SUPPORTED when this backend cannot honour the rule as
    // asked; it must not install a wider one.
    virtual pai_status_t add(const Rule& rule, uint64_t* handle) = 0;
    virtual pai_status_t remove(uint64_t handle) = 0;
    virtual pai_status_t send_to_subscriber(const Downstream& to, std::span<const uint8_t> frame) = 0;
    virtual pai_status_t send_to_uplink(uint32_t port, std::span<const uint8_t> frame) = 0;
    // HostPath installs itself here.
    void set_sink(Sink sink) { sink_ = std::move(sink); }

protected:
    void lifted(Lifted&& l) {
        if (sink_) sink_(std::move(l));
    }

private:
    Sink sink_;
};

// Backend A: traps in the PON MAC through the PAI C API. The application
// keeps pumping pai_next_event and passes every notification to handle().
class PonBackend final : public Backend {
public:
    explicit PonBackend(pai_handle_t* handle) : h_(handle) {}
    const char* name() const override { return "pon"; }
    bool lifts(Side side) const override;
    pai_status_t add(const Rule& rule, uint64_t* handle) override;
    pai_status_t remove(uint64_t handle) override;
    pai_status_t send_to_subscriber(const Downstream& to, std::span<const uint8_t> frame) override;
    pai_status_t send_to_uplink(uint32_t, std::span<const uint8_t>) override { return PAI_STATUS_NOT_SUPPORTED; }
    // true when the notification was a lifted frame (consumed).
    bool handle(const pai_notification_t& ev);

private:
    uint16_t gem_id(pai_object_id_t gem_port);
    pai_handle_t* h_;
    std::mutex m_;
    std::map<pai_object_id_t, uint16_t> gem_ids_;
};

// Frames the host received but could not attribute, and frames delivered.
struct Counters {
    uint64_t delivered = 0;
    uint64_t unresolved = 0;  // no rule or no GEM port for the frame
    uint64_t unplaced = 0;    // rules no backend took again after a binding change
};

class HostPath {
public:
    // Backends in order of preference: a subscriber rule goes to the first
    // backend that lifts subscriber frames and accepts it, an uplink rule
    // likewise. Not owned; they must outlive the HostPath.
    explicit HostPath(std::vector<Backend*> backends);
    ~HostPath();
    HostPath(const HostPath&) = delete;
    HostPath& operator=(const HostPath&) = delete;

    // Called on the thread that runs the backend (the event pump).
    void on_packet(std::function<void(const Packet&)> callback);

    pai_status_t add(const Rule& rule, RuleId* id);
    // All or nothing: on failure the rules already added are removed again.
    pai_status_t add(std::span<const Rule> rules, std::vector<RuleId>* ids);
    pai_status_t remove(RuleId id);

    // One binding per (GEM port, VID); internal tags unique per PON port.
    // Rules on the GEM port are placed again when how its frames look in
    // the switch changes.
    pai_status_t bind_uni(const UniBinding& binding);
    void unbind_uni(pai_object_id_t gem_port, uint16_t vid);
    void unbind_gem_port(pai_object_id_t gem_port);

    pai_status_t send_to_subscriber(pai_object_id_t gem_port, std::span<const uint8_t> frame);
    // The GEM port bound to (onu, uni, vid); vid PAI_VLAN_ANY matches a
    // binding for any VID.
    pai_status_t send_to_subscriber(pai_object_id_t onu, uint32_t uni, uint16_t vid, std::span<const uint8_t> frame);
    pai_status_t send_to_uplink(uint32_t port, std::span<const uint8_t> frame);

    Counters counters() const;

private:
    struct Installed {
        Backend* backend;  // null: no backend accepts it as bindings stand
        uint64_t handle;
        Rule rule;
    };
    pai_status_t place(Rule rule, Installed& in);
    pai_status_t add_locked(const Rule& rule, RuleId* id);
    void replace_gem_rules(pai_object_id_t gem_port);
    std::optional<InSwitch> in_switch(const Rule& rule) const;
    void deliver(Backend* from, Lifted&& l);
    const UniBinding* by_gem(pai_object_id_t gem_port, uint16_t vid) const;
    const UniBinding* by_line(pai_object_id_t pon_port, uint16_t vid) const;
    const UniBinding* from_line(pai_object_id_t gem_port, std::vector<uint8_t>& frame) const;

    std::vector<Backend*> backends_;
    mutable std::mutex m_;
    std::function<void(const Packet&)> callback_;
    RuleId next_ = 1;
    std::map<RuleId, Installed> rules_;
    std::vector<UniBinding> bindings_;
    Counters counters_;
};

// Outer VID of an Ethernet frame (802.1Q, 802.1ad or 0x9100 tag), or
// PAI_VLAN_UNTAGGED.
uint16_t outer_vid(std::span<const uint8_t> frame);

// Whether a frame is one `match` lifts, by the definitions of
// pai_trap_protocol_t (a custom L4 port matches source or destination).
bool matches(const Match& match, std::span<const uint8_t> frame);

}  // namespace pai::hostpath
