// SPDX-License-Identifier: Apache-2.0
#include "agent.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>

#include <pai/hostpath/hostpath.h>
#include <pai/hostpath/sai.h>

namespace pai::openolt {
namespace {

namespace oo = ::openolt;
namespace tp = ::tech_profile;
using grpc::Status;
using grpc::StatusCode;

constexpr std::size_t kIndicationQueue = 65536;

Status to_status(pai_status_t rc, const std::string& what) {
    if (rc == PAI_STATUS_SUCCESS) return Status::OK;
    std::string msg = what + ": " + pai_status_name(rc);
    if (const char* e = pai_last_error(); e && *e) msg += std::string(" (") + e + ")";
    StatusCode code = StatusCode::INTERNAL;
    switch (rc) {
    case PAI_STATUS_INVALID_PARAMETER:
    case PAI_STATUS_INVALID_ATTRIBUTE:
    case PAI_STATUS_INVALID_ATTR_VALUE:
    case PAI_STATUS_MANDATORY_ATTR_MISSING:
    case PAI_STATUS_ATTR_NOT_SETTABLE: code = StatusCode::INVALID_ARGUMENT; break;
    case PAI_STATUS_INVALID_OBJECT_ID:
    case PAI_STATUS_ITEM_NOT_FOUND: code = StatusCode::NOT_FOUND; break;
    case PAI_STATUS_ITEM_ALREADY_EXISTS: code = StatusCode::ALREADY_EXISTS; break;
    case PAI_STATUS_OBJECT_IN_USE: code = StatusCode::FAILED_PRECONDITION; break;
    case PAI_STATUS_TABLE_FULL:
    case PAI_STATUS_NO_MEMORY: code = StatusCode::RESOURCE_EXHAUSTED; break;
    case PAI_STATUS_NOT_SUPPORTED: code = StatusCode::UNIMPLEMENTED; break;
    case PAI_STATUS_BUSY: code = StatusCode::UNAVAILABLE; break;
    case PAI_STATUS_TIMEOUT: code = StatusCode::DEADLINE_EXCEEDED; break;
    default: break;
    }
    return Status(code, msg);
}

Status not_found(const std::string& what) { return Status(StatusCode::NOT_FOUND, what); }

pai_attribute_t attr_u32(pai_attr_id_t id, uint32_t v) {
    pai_attribute_t a{};
    a.id = id;
    a.value.u32 = v;
    return a;
}
pai_attribute_t attr_u16(pai_attr_id_t id, uint16_t v) {
    pai_attribute_t a{};
    a.id = id;
    a.value.u16 = v;
    return a;
}
pai_attribute_t attr_u8(pai_attr_id_t id, uint8_t v) {
    pai_attribute_t a{};
    a.id = id;
    a.value.u8 = v;
    return a;
}
pai_attribute_t attr_u64(pai_attr_id_t id, uint64_t v) {
    pai_attribute_t a{};
    a.id = id;
    a.value.u64 = v;
    return a;
}
pai_attribute_t attr_bool(pai_attr_id_t id, bool v) {
    pai_attribute_t a{};
    a.id = id;
    a.value.booldata = v;
    return a;
}
pai_attribute_t attr_oid(pai_attr_id_t id, pai_object_id_t v) {
    pai_attribute_t a{};
    a.id = id;
    a.value.oid = v;
    return a;
}

const char* tech_name(pai_pon_tech_t t) {
    switch (t) {
    case PAI_PON_TECH_GPON: return "GPON";
    case PAI_PON_TECH_XGPON: return "XGPON";
    case PAI_PON_TECH_XGSPON: return "XGS-PON";
    case PAI_PON_TECH_NGPON2: return "NGPON2";
    case PAI_PON_TECH_50GPON: return "50G-PON";
    default: return "UNKNOWN";
    }
}

uint32_t tech_speed_mbps(pai_pon_tech_t t) {
    switch (t) {
    case PAI_PON_TECH_GPON: return 2488;
    case PAI_PON_TECH_50GPON: return 50000;
    default: return 10000;
    }
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void set_sn(oo::SerialNumber* out, const pai_serial_number_t& sn) {
    out->set_vendor_id(std::string(reinterpret_cast<const char*>(sn.vendor_id), 4));
    out->set_vendor_specific(std::string(reinterpret_cast<const char*>(sn.vssn), 4));
}

const char* on_off(bool raised) { return raised ? "on" : "off"; }

uint32_t now_s() {
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

// Port numbers the adapter gives OLT interfaces.
uint32_t nni_port_no(uint32_t intf) { return (1u << 24) | intf; }
uint32_t pon_port_no(uint32_t intf) { return (2u << 28) | intf; }

// Upstream T-CONT of one tech profile instance on one UNI.
struct TpKey {
    uint32_t intf, onu, uni, tp;
    auto operator<=>(const TpKey&) const = default;
};

struct OnuRec {
    pai_object_id_t oid = PAI_NULL_OBJECT_ID;
    pai_serial_number_t sn{};
    bool admin = true;
    bool disabled = false;
    bool up = false;  // last OnuIndication said oper up
};

struct TcontRec {
    pai_object_id_t oid = PAI_NULL_OBJECT_ID;
    pai_object_id_t profile = PAI_NULL_OBJECT_ID;
    uint32_t alloc_id = 0;
};

using FlowKey = std::pair<uint64_t, std::string>;  // (flow_id, flow_type)

// OpenOLT may set up a tech profile instance's downstream queues and flows
// before its upstream scheduler; a PAI GEM port needs its T-CONT, so until
// then the GEM port (oid null) and its flows wait here.
struct GemRec {
    pai_object_id_t oid = PAI_NULL_OBJECT_ID;
    TpKey tp{};
    bool upstream = false;
    bool downstream = false;
    bool encrypted = false;
    uint16_t internal_tag = 0;  // subscriber traps in the switch
    std::vector<std::pair<FlowKey, std::vector<pai_attribute_t>>> pending_flows;
    std::vector<std::pair<FlowKey, hostpath::Rule>> pending_traps;
};

// A trap_to_host flow: what goes back in its PacketIndications.
struct TrapRec {
    uint32_t intf = 0, onu = 0, uni = 0;
    uint64_t flow_id = 0, cookie = 0;
    uint32_t port_no = 0;
    std::vector<hostpath::RuleId> rules;
};

// (outer, inner) VID match of an OpenOLT classifier.
std::pair<uint16_t, uint16_t> vlan_match(const oo::Classifier& c) {
    uint16_t outer = PAI_VLAN_ANY, inner = PAI_VLAN_ANY;
    if (c.pkt_tag_type() == "untagged")
        outer = PAI_VLAN_UNTAGGED;
    else if (c.pkt_tag_type() == "single_tag" || c.pkt_tag_type() == "double_tag" || c.o_vid())
        outer = static_cast<uint16_t>(c.o_vid());
    if (c.pkt_tag_type() == "double_tag" && c.i_vid()) inner = static_cast<uint16_t>(c.i_vid());
    return {outer, inner};
}

bool either_port(const oo::Classifier& c, uint32_t a, uint32_t b) {
    return (c.src_port() == a || c.src_port() == b) && (c.dst_port() == a || c.dst_port() == b) &&
           (c.src_port() || c.dst_port());
}

// The protocol an OpenOLT trap classifier picks out; nullopt when it names
// none.
std::optional<hostpath::Match> trap_match(const oo::Classifier& c) {
    using hostpath::Protocol;
    hostpath::Match m;
    if (c.pkt_tag_type() == "untagged")
        m.outer_vid = PAI_VLAN_UNTAGGED;
    else if (c.o_vid() && c.o_vid() < 4095)
        m.outer_vid = static_cast<uint16_t>(c.o_vid());
    const uint32_t eth = c.eth_type(), ip = c.ip_proto();
    if (eth == 0x888E)
        m.protocol = Protocol::Eapol;
    else if (ip == 17 && eth != 0x86DD && either_port(c, 67, 68))
        m.protocol = Protocol::Dhcpv4;
    else if (ip == 17 && eth != 0x0800 && either_port(c, 546, 547))
        m.protocol = Protocol::Dhcpv6;
    else if (ip == 2 && eth != 0x86DD)
        m.protocol = Protocol::Igmp;
    else if (eth == 0x8863)
        m.protocol = Protocol::PppoeDiscovery;
    else if (eth == 0x0806)
        m.protocol = Protocol::Arp;
    else if (eth == 0x8902)
        m.protocol = Protocol::Cfm;
    else if (eth >= 0x0600 && eth <= 0xFFFF) {
        m.protocol = Protocol::Custom;
        m.ethertype = static_cast<uint16_t>(eth);
        if (ip && ip < 256) m.ip_protocol = static_cast<uint8_t>(ip);
        if ((ip == 6 || ip == 17) && (c.dst_port() || c.src_port()))
            m.l4_port = static_cast<uint16_t>(c.dst_port() ? c.dst_port() : c.src_port());
    } else
        return std::nullopt;
    return m;
}

}  // namespace

std::vector<uint8_t> omci_payload(const std::string& pkt) {
    bool hex = !pkt.empty() && pkt.size() % 2 == 0;
    for (char c : pkt) {
        if (hex_digit(c) < 0) {
            hex = false;
            break;
        }
    }
    if (!hex) return {pkt.begin(), pkt.end()};
    std::vector<uint8_t> out(pkt.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<uint8_t>(hex_digit(pkt[2 * i]) << 4 | hex_digit(pkt[2 * i + 1]));
    return out;
}

bool is_mac(const std::string& s) {
    if (s.size() != 17) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (i % 3 == 2 ? s[i] != ':' : hex_digit(s[i]) < 0) return false;
    }
    return true;
}

std::string derive_mac(const Options& o) {
    uint64_t h = 1469598103934665603ull;  // FNV-1a
    auto mix = [&](const std::string& s) {
        for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
        h = (h ^ 0xFF) * 1099511628211ull;
    };
    mix(o.driver);
    for (const auto& [k, v] : o.config) {
        mix(k);
        mix(v);
    }
    uint8_t b[6] = {0x02};  // locally administered, unicast
    for (int i = 1; i < 6; ++i) b[i] = static_cast<uint8_t>(h >> (8 * (i - 1)));
    char out[18];
    std::snprintf(out, sizeof out, "%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4], b[5]);
    return out;
}

struct Agent::Impl {
    Options opt;
    pai_handle_t* h = nullptr;
    pai_object_id_t olt = PAI_NULL_OBJECT_ID;
    uint32_t heartbeat = 0;

    std::mutex m;  // object maps below
    std::vector<pai_object_id_t> pons;
    std::map<pai_object_id_t, uint32_t> pon_index;
    std::map<std::pair<uint32_t, uint32_t>, OnuRec> onus;
    std::map<pai_object_id_t, std::pair<uint32_t, uint32_t>> onu_key;
    std::map<TpKey, TcontRec> tconts;
    std::map<std::pair<uint32_t, uint32_t>, GemRec> gems;  // (intf, gem id)
    std::map<FlowKey, std::vector<pai_object_id_t>> flows;
    std::map<std::pair<uint32_t, uint32_t>, std::set<FlowKey>> onu_flows;  // (intf, ONU-ID)
    // Host path: subscriber traps go to the driver's (pon_backend) or, with
    // subscriber_switch, to the switch's, which also has the NNI traps
    // (sai_backend). Without one, trap flows of that side are accepted with
    // nothing programmed.
    std::unique_ptr<hostpath::SaiSwitch> sai_switch;
    std::unique_ptr<hostpath::SaiBackend> sai_backend;
#ifdef PAI_HOSTPATH_HAS_SAI
    std::unique_ptr<hostpath::SaiMulticast> switch_mc;
    std::map<uint32_t, uint64_t> pon_switch_ports;  // OpenOLT PON intf -> SAI port
#endif
    std::unique_ptr<hostpath::PonBackend> pon_backend;
    std::unique_ptr<hostpath::HostPath> host;
    std::map<uint32_t, uint64_t> nni_ports;  // OpenOLT NNI intf -> SAI port
    bool subscriber_switch = false;
    std::map<uint32_t, std::set<uint16_t>> internal_tags;  // in use, per PON intf
    std::map<FlowKey, TrapRec> traps;
    std::map<hostpath::RuleId, FlowKey> rule_flow;
    // Subscriber VIDs each upstream flow takes across the switch (GEM port, VID).
    std::map<FlowKey, std::vector<std::pair<pai_object_id_t, uint16_t>>> line_bindings;
    // Multicast: a group member is a PON interface with the multicast GEM
    // port the adapter picked for it; a multicast flow becomes a downstream
    // flow on that GEM port for every PON its group reaches. PAI flows match
    // VLANs only, so the flows of groups sharing a VLAN share one PAI flow.
    // Without multicast GEM ports in the driver nothing is programmed.
    bool multicast = false;
    std::map<uint32_t, std::map<uint32_t, uint32_t>> groups;  // group -> PON intf -> GEM ID
    struct McastFlow {
        uint32_t group = 0;
        uint16_t outer = PAI_VLAN_ANY, inner = PAI_VLAN_ANY;
        uint32_t priority = 0;
        uint32_t address = 0;  // classifier.dst_ip, the group address
        uint32_t nni = 0;
    };
    std::map<FlowKey, McastFlow> mcast_flows;
    std::map<std::pair<uint32_t, uint32_t>, pai_object_id_t> mcast_gems;  // (intf, GEM ID)
    // PON intf, GEM ID, outer VID, inner VID, priority
    using McastRule = std::tuple<uint32_t, uint32_t, uint16_t, uint16_t, uint32_t>;
    std::map<McastRule, pai_object_id_t> mcast_rules;
    bool enabled = false;  // PON ports brought up by the first EnableIndication
    bool disabled = false; // DisableOlt in force
    bool connected = false;

    std::mutex qm;  // indication queue
    std::condition_variable qcv;
    std::deque<oo::Indication> queue;
    uint64_t stream_gen = 0;

    std::atomic<bool> stopping{false};
    std::thread pump;

    ~Impl() {
        stop();
        if (h) pai_close(h);
    }

    void stop() {
        if (stopping.exchange(true)) return;
        qcv.notify_all();
        if (pump.joinable()) pump.join();
        if (sai_backend) sai_backend->stop();
    }

    void push(oo::Indication ind) {
        {
            std::lock_guard lk(qm);
            if (queue.size() >= kIndicationQueue) queue.pop_front();
            queue.push_back(std::move(ind));
        }
        qcv.notify_all();
    }

    pai_status_t set_admin_all(bool up) {
        for (auto pon : pons) {
            auto a = attr_bool(PAI_PON_PORT_ATTR_ADMIN_STATE, up);
            if (auto rc = pai_set(h, pon, &a); rc != PAI_STATUS_SUCCESS) return rc;
        }
        return PAI_STATUS_SUCCESS;
    }

    uint32_t pon_attr_u32(pai_object_id_t pon, pai_attr_id_t id) {
        pai_attribute_t a{};
        a.id = id;
        return pai_get(h, pon, 1, &a) == PAI_STATUS_SUCCESS ? a.value.u32 : 0;
    }

    uint16_t pon_attr_u16(pai_object_id_t pon, pai_attr_id_t id) {
        pai_attribute_t a{};
        a.id = id;
        return pai_get(h, pon, 1, &a) == PAI_STATUS_SUCCESS ? a.value.u16 : 0;
    }

    // Counters one by one: a driver may lack some (NOT_SUPPORTED), which
    // OpenOLT reports as 0.
    pai_status_t stats(pai_object_id_t oid, std::size_t n, const pai_stat_id_t* ids, uint64_t* out) {
        for (std::size_t i = 0; i < n; ++i) {
            out[i] = 0;
            auto rc = pai_stats(h, oid, 1, &ids[i], &out[i]);
            if (rc != PAI_STATUS_SUCCESS && rc != PAI_STATUS_NOT_SUPPORTED) return rc;
        }
        return PAI_STATUS_SUCCESS;
    }

    pai_object_id_t pon(uint32_t intf) const { return intf < pons.size() ? pons[intf] : PAI_NULL_OBJECT_ID; }

    // A PON port's PHY and OMCI counters, with frames and bytes summed over
    // the GEM ports on it.
    pai_status_t pon_port_stats(uint32_t intf, ::common::PortStatistics* out) {
        static const pai_stat_id_t ids[] = {PAI_PON_PORT_STAT_US_BIP_ERRORS, PAI_PON_PORT_STAT_US_BITS,
                                            PAI_PON_PORT_STAT_OMCI_RX, PAI_PON_PORT_STAT_OMCI_TX};
        uint64_t v[std::size(ids)]{};
        if (auto rc = stats(pon(intf), std::size(ids), ids, v); rc != PAI_STATUS_SUCCESS) return rc;
        static const pai_stat_id_t gem_ids[] = {PAI_GEM_PORT_STAT_US_FRAMES, PAI_GEM_PORT_STAT_US_BYTES,
                                                PAI_GEM_PORT_STAT_DS_FRAMES, PAI_GEM_PORT_STAT_DS_BYTES};
        uint64_t sum[std::size(gem_ids)]{};
        auto add = [&](pai_object_id_t gem) {
            uint64_t g[std::size(gem_ids)]{};
            auto rc = stats(gem, std::size(gem_ids), gem_ids, g);
            for (std::size_t i = 0; i < std::size(g); ++i) sum[i] += g[i];
            return rc;
        };
        for (const auto& [k, gem] : gems)
            if (k.first == intf && gem.oid)
                if (auto rc = add(gem.oid); rc != PAI_STATUS_SUCCESS) return rc;
        for (const auto& [k, oid] : mcast_gems)
            if (k.first == intf)
                if (auto rc = add(oid); rc != PAI_STATUS_SUCCESS) return rc;
        out->set_intf_id(pon_port_no(intf));
        out->set_rx_frames(sum[0]);
        out->set_rxgem(sum[0]);
        out->set_rx_bytes(sum[1]);
        out->set_tx_frames(sum[2]);
        out->set_txgem(sum[2]);
        out->set_tx_bytes(sum[3]);
        out->set_bip_errors(v[0]);
        out->set_bip_units(v[1]);
        out->set_rxomci(v[2]);
        out->set_txomci(v[3]);
        out->set_timestamp(now_s());
        return PAI_STATUS_SUCCESS;
    }

    // An NNI's counters from its switch port; false without one.
    bool nni_port_stats(uint32_t intf, ::common::PortStatistics* out) {
#ifdef PAI_HOSTPATH_HAS_SAI
        auto it = nni_ports.find(intf);
        hostpath::PortCounters c;
        if (!sai_switch || it == nni_ports.end() || !sai_switch->port_counters(it->second, c)) return false;
        out->set_intf_id(nni_port_no(intf));
        out->set_rx_bytes(c.in_octets);
        out->set_rx_ucast_frames(c.in_ucast);
        out->set_rx_mcast_frames(c.in_mcast);
        out->set_rx_bcast_frames(c.in_bcast);
        out->set_rx_frames(c.in_ucast + c.in_mcast + c.in_bcast);
        out->set_rx_error_frames(c.in_errors);
        out->set_rx_discarded_frames(c.in_discards);
        out->set_rx_crc_errors(c.crc_align_errors);
        out->set_rxundersizepackets(c.undersize);
        out->set_rxoversizepackets(c.oversize);
        out->set_tx_bytes(c.out_octets);
        out->set_tx_ucast_frames(c.out_ucast);
        out->set_tx_mcast_frames(c.out_mcast);
        out->set_tx_bcast_frames(c.out_bcast);
        out->set_tx_frames(c.out_ucast + c.out_mcast + c.out_bcast);
        out->set_tx_error_frames(c.out_errors);
        out->set_txdroppedtotal(c.out_discards);
        out->set_rx_frames_64(c.in_sizes[0]);
        out->set_rx_frames_65_127(c.in_sizes[1]);
        out->set_rx_frames_128_255(c.in_sizes[2]);
        out->set_rx_frames_256_511(c.in_sizes[3]);
        out->set_rx_frames_512_1023(c.in_sizes[4]);
        out->set_rx_frames_1024_1518(c.in_sizes[5]);
        out->set_rx_frames_1519_2047(c.in_sizes[6]);
        out->set_rx_frames_2048_4095(c.in_sizes[7]);
        out->set_rx_frames_4096_9216(c.in_sizes[8]);
        out->set_rx_frames_9217_16383(c.in_sizes[9]);
        out->set_tx_frames_64(c.out_sizes[0]);
        out->set_tx_frames_65_127(c.out_sizes[1]);
        out->set_tx_frames_128_255(c.out_sizes[2]);
        out->set_tx_frames_256_511(c.out_sizes[3]);
        out->set_tx_frames_512_1023(c.out_sizes[4]);
        out->set_tx_frames_1024_1518(c.out_sizes[5]);
        out->set_tx_frames_1519_2047(c.out_sizes[6]);
        out->set_tx_frames_2048_4095(c.out_sizes[7]);
        out->set_tx_frames_4096_9216(c.out_sizes[8]);
        out->set_tx_frames_9217_16383(c.out_sizes[9]);
        out->set_timestamp(now_s());
        return true;
#else
        (void)intf;
        (void)out;
        return false;
#endif
    }

    OnuRec* onu(uint32_t intf, uint32_t id) {
        auto it = onus.find({intf, id});
        return it == onus.end() ? nullptr : &it->second;
    }

    // The ONU-ID of the ONU with serial number `sn` on `intf`; nullopt if none.
    std::optional<uint32_t> onu_by_sn(uint32_t intf, const oo::SerialNumber& sn) const {
        for (const auto& [key, rec] : onus)
            if (key.first == intf &&
                sn.vendor_id() == std::string_view(reinterpret_cast<const char*>(rec.sn.vendor_id), 4) &&
                sn.vendor_specific() == std::string_view(reinterpret_cast<const char*>(rec.sn.vssn), 4))
                return key.second;
        return std::nullopt;
    }

    Status set_disabled(uint32_t intf, uint32_t id, bool disabled) {
        auto* rec = onu(intf, id);
        if (!rec) return not_found("ONU " + std::to_string(id));
        auto a = attr_bool(PAI_ONU_ATTR_DISABLED, disabled);
        if (auto rc = pai_set(h, rec->oid, &a); rc != PAI_STATUS_SUCCESS)
            return to_status(rc, disabled ? "disable ONU" : "enable ONU");
        rec->disabled = disabled;
        oo::Indication ind;
        auto fill = [&](auto* m) {
            m->set_intf_id(intf);
            m->set_onu_id(id);
            set_sn(m->mutable_serial_number(), rec->sn);
        };
        if (disabled)
            fill(ind.mutable_onu_disabled_ind());
        else
            fill(ind.mutable_onu_enabled_ind());
        push(std::move(ind));
        return Status::OK;
    }

    pai_status_t create_gem(uint32_t gem_id, GemRec& gem, pai_object_id_t tcont) {
        std::vector<pai_attribute_t> g = {attr_u16(PAI_GEM_PORT_ATTR_GEM_ID, static_cast<uint16_t>(gem_id)),
                                          attr_u32(PAI_GEM_PORT_ATTR_DIRECTION, PAI_GEM_DIRECTION_BIDIRECTIONAL),
                                          attr_bool(PAI_GEM_PORT_ATTR_ENCRYPTED, gem.encrypted)};
        if (subscriber_switch) {
            auto& used = internal_tags[gem.tp.intf];
            uint16_t tag = 1;
            while (tag <= 4094 && used.contains(tag)) ++tag;
            if (tag > 4094) return PAI_STATUS_TABLE_FULL;
            gem.internal_tag = tag;
            g.push_back(attr_u16(PAI_GEM_PORT_ATTR_INTERNAL_TAG, tag));
        }
        auto rc = pai_create(h, PAI_OBJECT_TYPE_GEM_PORT, tcont, static_cast<uint32_t>(g.size()), g.data(), &gem.oid);
        if (rc != PAI_STATUS_SUCCESS) {
            gem.internal_tag = 0;
            return rc;
        }
        if (gem.internal_tag) internal_tags[gem.tp.intf].insert(gem.internal_tag);
        if (host) {
            const auto* rec = onu(gem.tp.intf, gem.tp.onu);
            host->bind_uni({.pon_port = pon(gem.tp.intf),
                            .onu = rec ? rec->oid : PAI_NULL_OBJECT_ID,
                            .gem_port = gem.oid,
                            .gem_id = static_cast<uint16_t>(gem_id),
                            .uni = gem.tp.uni,
                            .internal_tag = gem.internal_tag});
        }
        return rc;
    }

    pai_status_t remove_gem(GemRec& gem) {
        if (!gem.oid) return PAI_STATUS_SUCCESS;
        if (auto rc = pai_remove(h, gem.oid); rc != PAI_STATUS_SUCCESS) return rc;
        if (host) host->unbind_gem_port(gem.oid);
        if (gem.internal_tag) internal_tags[gem.tp.intf].erase(gem.internal_tag);
        gem.internal_tag = 0;
        gem.oid = PAI_NULL_OBJECT_ID;
        return PAI_STATUS_SUCCESS;
    }

    // With subscriber traps in the switch: an upstream flow that pushes or
    // translates the subscriber VID tells the host path how that VID
    // crosses the switch.
    void bind_line(const FlowKey& key, uint16_t gem_id, const GemRec& gem, const std::vector<pai_attribute_t>& a) {
        if (!host || !subscriber_switch) return;
        uint32_t dir = 0, action = PAI_FLOW_VLAN_ACTION_NONE;
        uint16_t vid = PAI_VLAN_ANY, line = PAI_VLAN_ANY;
        for (const auto& x : a) {
            if (x.id == PAI_FLOW_ATTR_DIRECTION) dir = x.value.u32;
            if (x.id == PAI_FLOW_ATTR_MATCH_OUTER_VID) vid = x.value.u16;
            if (x.id == PAI_FLOW_ATTR_VLAN_ACTION) action = x.value.u32;
            if (x.id == PAI_FLOW_ATTR_ACTION_VID) line = x.value.u16;
        }
        if (dir != PAI_FLOW_DIRECTION_UPSTREAM || vid == PAI_VLAN_ANY || line > 4094 ||
            (action != PAI_FLOW_VLAN_ACTION_PUSH && action != PAI_FLOW_VLAN_ACTION_TRANSLATE))
            return;
        const auto* rec = onu(gem.tp.intf, gem.tp.onu);
        if (host->bind_uni({.pon_port = pon(gem.tp.intf),
                            .onu = rec ? rec->oid : PAI_NULL_OBJECT_ID,
                            .gem_port = gem.oid,
                            .gem_id = gem_id,
                            .uni = gem.tp.uni,
                            .vid = vid,
                            .line_vid = line,
                            .line_push = action == PAI_FLOW_VLAN_ACTION_PUSH,
                            .internal_tag = gem.internal_tag}) == PAI_STATUS_SUCCESS)
            line_bindings[key].emplace_back(gem.oid, vid);
    }

    void unbind_lines(const FlowKey& key) {
        auto it = line_bindings.find(key);
        if (it == line_bindings.end()) return;
        for (const auto& [gem, vid] : it->second) host->unbind_uni(gem, vid);
        line_bindings.erase(it);
    }

    pai_status_t install_trap(const FlowKey& key, const hostpath::Rule& rule) {
        hostpath::RuleId id = 0;
        if (auto rc = host->add(rule, &id); rc != PAI_STATUS_SUCCESS) return rc;
        traps[key].rules.push_back(id);
        rule_flow[id] = key;
        return PAI_STATUS_SUCCESS;
    }

    pai_status_t remove_trap(const FlowKey& key) {
        auto t = traps.find(key);
        if (t == traps.end()) return PAI_STATUS_SUCCESS;
        auto& rules = t->second.rules;
        while (!rules.empty()) {
            if (auto rc = host->remove(rules.back()); rc != PAI_STATUS_SUCCESS && rc != PAI_STATUS_ITEM_NOT_FOUND)
                return rc;
            rule_flow.erase(rules.back());
            rules.pop_back();
        }
        for (auto& [id, gem] : gems) std::erase_if(gem.pending_traps, [&](const auto& p) { return p.first == key; });
        traps.erase(t);
        return PAI_STATUS_SUCCESS;
    }

    Status add_trap(const oo::Flow& f, const FlowKey& key);

    void packet_in(const hostpath::Packet& p) {
        std::unique_lock lk(m);
        auto rf = rule_flow.find(p.rule);
        if (rf == rule_flow.end()) return;
        const auto& t = traps.at(rf->second);
        oo::Indication ind;
        auto* pi = ind.mutable_pkt_ind();
        if (p.side == hostpath::Side::Uplink) {
            pi->set_intf_type("nni");
            pi->set_intf_id(p.uplink_port);
        } else {
            auto pit = pon_index.find(p.subscriber.pon_port);
            auto kit = onu_key.find(p.subscriber.onu);
            if (pit == pon_index.end() || kit == onu_key.end()) return;
            pi->set_intf_type("pon");
            pi->set_intf_id(pit->second);
            pi->set_onu_id(kit->second.second);
            pi->set_uni_id(p.subscriber.uni.value_or(t.uni));
            pi->set_gemport_id(p.subscriber.gem_id);
        }
        pi->set_flow_id(static_cast<uint32_t>(t.flow_id));
        pi->set_port_no(t.port_no);
        pi->set_cookie(t.cookie);
        pi->set_pkt(std::string(p.frame.begin(), p.frame.end()));
        lk.unlock();
        push(std::move(ind));
    }

    // Creates the GEM ports and flows waiting for the T-CONT of `key`.
    pai_status_t create_waiting(const TpKey& key, pai_object_id_t tcont) {
        for (auto& [id, gem] : gems) {
            if (gem.oid || gem.tp != key) continue;
            if (auto rc = create_gem(id.second, gem, tcont); rc != PAI_STATUS_SUCCESS) return rc;
            for (auto& [fk, attrs] : gem.pending_flows) {
                pai_object_id_t oid{};
                if (auto rc = pai_create(h, PAI_OBJECT_TYPE_FLOW, gem.oid, static_cast<uint32_t>(attrs.size()),
                                         attrs.data(), &oid);
                    rc != PAI_STATUS_SUCCESS)
                    return rc;
                flows[fk].push_back(oid);
                bind_line(fk, static_cast<uint16_t>(id.second), gem, attrs);
            }
            gem.pending_flows.clear();
            for (auto& [fk, rule] : gem.pending_traps) {
                rule.scope = gem.oid;
                if (auto rc = install_trap(fk, rule); rc != PAI_STATUS_SUCCESS) return rc;
            }
            gem.pending_traps.clear();
        }
        return PAI_STATUS_SUCCESS;
    }

    // Brings the multicast GEM ports and their flows in line with groups and
    // mcast_flows: stale flows and GEM ports go first, then new ones come.
    pai_status_t sync_multicast() {
        if (!multicast) return PAI_STATUS_SUCCESS;
        std::set<std::pair<uint32_t, uint32_t>> want_gems;
        std::set<McastRule> want_rules;
        for (const auto& [_, members] : groups)
            for (const auto& [intf, gem] : members) want_gems.insert({intf, gem});
        for (const auto& [_, f] : mcast_flows)
            if (auto g = groups.find(f.group); g != groups.end())
                for (const auto& [intf, gem] : g->second)
                    want_rules.insert({intf, gem, f.outer, f.inner, f.priority});
        for (auto it = mcast_rules.begin(); it != mcast_rules.end();) {
            if (want_rules.contains(it->first)) {
                ++it;
                continue;
            }
            if (auto rc = pai_remove(h, it->second); rc != PAI_STATUS_SUCCESS) return rc;
            it = mcast_rules.erase(it);
        }
        for (auto it = mcast_gems.begin(); it != mcast_gems.end();) {
            if (want_gems.contains(it->first)) {
                ++it;
                continue;
            }
            if (auto rc = pai_remove(h, it->second); rc != PAI_STATUS_SUCCESS) return rc;
            it = mcast_gems.erase(it);
        }
        for (const auto& key : want_gems) {
            if (mcast_gems.contains(key)) continue;
            const auto port = pon(key.first);
            if (!port) return PAI_STATUS_INVALID_OBJECT_ID;
            pai_attribute_t g[2] = {attr_u16(PAI_GEM_PORT_ATTR_GEM_ID, static_cast<uint16_t>(key.second)),
                                    attr_u32(PAI_GEM_PORT_ATTR_DIRECTION, PAI_GEM_DIRECTION_DOWNSTREAM)};
            pai_object_id_t oid{};
            if (auto rc = pai_create(h, PAI_OBJECT_TYPE_GEM_PORT, port, 2, g, &oid); rc != PAI_STATUS_SUCCESS)
                return rc;
            mcast_gems[key] = oid;
        }
        for (const auto& rule : want_rules) {
            if (mcast_rules.contains(rule)) continue;
            const auto [intf, gem, outer, inner, priority] = rule;
            // The group pops the multicast VLAN (OpenOLT Group.action).
            pai_attribute_t a[5] = {
                attr_u32(PAI_FLOW_ATTR_DIRECTION, PAI_FLOW_DIRECTION_DOWNSTREAM),
                attr_u16(PAI_FLOW_ATTR_MATCH_OUTER_VID, outer),
                attr_u16(PAI_FLOW_ATTR_MATCH_INNER_VID, inner),
                attr_u32(PAI_FLOW_ATTR_VLAN_ACTION,
                         outer == PAI_VLAN_UNTAGGED ? PAI_FLOW_VLAN_ACTION_NONE : PAI_FLOW_VLAN_ACTION_POP),
                attr_u32(PAI_FLOW_ATTR_PRIORITY, priority)};
            pai_object_id_t oid{};
            if (auto rc = pai_create(h, PAI_OBJECT_TYPE_FLOW, mcast_gems.at({intf, gem}), 5, a, &oid);
                rc != PAI_STATUS_SUCCESS)
                return rc;
            mcast_rules[rule] = oid;
        }
        return sync_switch_multicast();
    }

    // The switch's L2MC groups for the multicast flows: one per VLAN and
    // group address, from the flows' NNIs to the ports facing member PONs.
    pai_status_t sync_switch_multicast() {
#ifdef PAI_HOSTPATH_HAS_SAI
        if (!switch_mc) return PAI_STATUS_SUCCESS;
        std::map<std::pair<uint16_t, uint32_t>, hostpath::SaiMulticast::Group> want;
        for (const auto& [_, f] : mcast_flows) {
            auto g = groups.find(f.group);
            if (g == groups.end() || !f.address || f.outer == PAI_VLAN_ANY || f.outer == PAI_VLAN_UNTAGGED) continue;
            auto& w = want[{f.outer, f.address}];
            w.vid = f.outer;
            w.address = f.address;
            if (auto n = nni_ports.find(f.nni); n != nni_ports.end()) w.uplinks.insert(n->second);
            for (const auto& [intf, _] : g->second)
                if (auto p = pon_switch_ports.find(intf); p != pon_switch_ports.end()) w.outputs.insert(p->second);
        }
        std::vector<hostpath::SaiMulticast::Group> v;
        for (auto& [_, g] : want) v.push_back(std::move(g));
        if (v == switch_mc->groups()) return PAI_STATUS_SUCCESS;
        if (auto rc = switch_mc->sync(v); rc != PAI_STATUS_SUCCESS) return rc;
        std::string line = "pai-openolt-agent: switch multicast:";
        if (v.empty()) line += " none";
        for (const auto& g : v) {
            char buf[64];
            std::snprintf(buf, sizeof buf, " VLAN %u %u.%u.%u.%u to", g.vid, g.address >> 24, (g.address >> 16) & 0xff,
                          (g.address >> 8) & 0xff, g.address & 0xff);
            line += buf;
            std::string pons;
            for (const auto& [intf, port] : pon_switch_ports)
                if (g.outputs.contains(port)) pons += (pons.empty() ? " PON " : ",") + std::to_string(intf);
            line += pons.empty() ? " no PON" : pons;
            line += ";";
        }
        std::fprintf(stderr, "%s\n", line.c_str());
#endif
        return PAI_STATUS_SUCCESS;
    }

    void drop_pending(const FlowKey& key) {
        for (auto& [id, gem] : gems) std::erase_if(gem.pending_flows, [&](const auto& p) { return p.first == key; });
    }

    // Removes flows, GEM ports, T-CONTs and DBA profiles of one ONU.
    pai_status_t remove_children(uint32_t intf, uint32_t onu_id) {
        if (auto of = onu_flows.find({intf, onu_id}); of != onu_flows.end()) {
            for (const auto& key : of->second) {
                if (auto rc = remove_trap(key); rc != PAI_STATUS_SUCCESS) return rc;
                unbind_lines(key);
                auto f = flows.find(key);
                if (f == flows.end()) continue;
                while (!f->second.empty()) {
                    if (auto rc = pai_remove(h, f->second.back()); rc != PAI_STATUS_SUCCESS) return rc;
                    f->second.pop_back();
                }
                flows.erase(f);
            }
            onu_flows.erase(of);
        }
        for (auto it = gems.begin(); it != gems.end();) {
            if (it->first.first != intf || it->second.tp.onu != onu_id) {
                ++it;
                continue;
            }
            if (auto rc = remove_gem(it->second); rc != PAI_STATUS_SUCCESS) return rc;
            it = gems.erase(it);
        }
        for (auto it = tconts.begin(); it != tconts.end();) {
            if (it->first.intf != intf || it->first.onu != onu_id) {
                ++it;
                continue;
            }
            if (auto rc = pai_remove(h, it->second.oid); rc != PAI_STATUS_SUCCESS) return rc;
            pai_remove(h, it->second.profile);
            it = tconts.erase(it);
        }
        return PAI_STATUS_SUCCESS;
    }

    void run_pump() {
        std::vector<uint8_t> buf(2048);
        while (!stopping) {
            pai_notification_t ev{};
            auto len = static_cast<uint32_t>(buf.size());
            pai_status_t rc = pai_next_event(h, 200, &ev, buf.data(), &len);
            if (rc == PAI_STATUS_BUFFER_OVERFLOW) {
                buf.resize(len);
                continue;
            }
            if (rc != PAI_STATUS_SUCCESS) continue;
            if (pon_backend && pon_backend->handle(ev)) continue;
            translate(ev);
        }
    }

    void translate(const pai_notification_t& ev) {
        std::unique_lock lk(m);
        auto pit = pon_index.find(ev.pon_port);
        if (pit == pon_index.end()) return;
        uint32_t intf = pit->second;
        auto kit = onu_key.find(ev.object);
        OnuRec* rec = kit == onu_key.end() ? nullptr : onu(kit->second.first, kit->second.second);
        uint32_t onu_id = rec ? kit->second.second : 0;

        oo::Indication ind;
        switch (ev.type) {
        case PAI_NOTIFICATION_ONU_DISCOVERED: {
            auto* d = ind.mutable_onu_disc_ind();
            d->set_intf_id(intf);
            set_sn(d->mutable_serial_number(), ev.data.onu_discovered.sn);
            break;
        }
        case PAI_NOTIFICATION_ONU_STATE_CHANGE: {
            if (!rec) return;
            bool up = ev.data.onu_state.to == PAI_ONU_STATE_O5;
            if (up == rec->up) return;
            rec->up = up;
            auto* o = ind.mutable_onu_ind();
            o->set_intf_id(intf);
            o->set_onu_id(onu_id);
            o->set_oper_state(up ? "up" : "down");
            o->set_admin_state(rec->admin ? "up" : "down");
            set_sn(o->mutable_serial_number(), rec->sn);
            break;
        }
        case PAI_NOTIFICATION_ONU_ACTIVATION_FAILED: {
            if (!rec) return;
            auto reason = oo::OnuIndication::ONU_ACTIVATION_FAIL_REASON_NONE;
            if (ev.data.activation_failed.reason == PAI_ACTIVATION_FAIL_TIMEOUT)
                reason = oo::OnuIndication::ONU_ACTIVATION_FAIL_REASON_RANGING;
            else if (ev.data.activation_failed.reason == PAI_ACTIVATION_FAIL_AUTH)
                reason = oo::OnuIndication::ONU_ACTIVATION_FAIL_REASON_PASSWORD_AUTHENTICATION;
            rec->up = false;
            auto* o = ind.mutable_onu_ind();
            o->set_intf_id(intf);
            o->set_onu_id(onu_id);
            o->set_oper_state("down");
            o->set_admin_state(rec->admin ? "up" : "down");
            set_sn(o->mutable_serial_number(), rec->sn);
            o->set_fail_reason(reason);
            oo::Indication alarm;
            auto* f = alarm.mutable_alarm_ind()->mutable_onu_activation_fail_ind();
            f->set_intf_id(intf);
            f->set_onu_id(onu_id);
            f->set_fail_reason(reason);
            lk.unlock();
            push(std::move(ind));
            push(std::move(alarm));
            return;
        }
        case PAI_NOTIFICATION_ONU_ALARM: {
            if (!rec) return;
            const char* st = on_off(ev.data.onu_alarm.raised);
            auto* a = ind.mutable_alarm_ind();
            switch (ev.data.onu_alarm.alarm) {
            case PAI_ONU_ALARM_LOS: {
                auto* x = a->mutable_onu_alarm_ind();
                x->set_intf_id(intf);
                x->set_onu_id(onu_id);
                x->set_los_status(st);
                break;
            }
            case PAI_ONU_ALARM_DYING_GASP: {
                auto* x = a->mutable_dying_gasp_ind();
                x->set_intf_id(intf);
                x->set_onu_id(onu_id);
                x->set_status(st);
                break;
            }
            case PAI_ONU_ALARM_ROGUE: {
                auto* x = a->mutable_onu_tiwi_ind();
                x->set_intf_id(intf);
                x->set_onu_id(onu_id);
                x->set_status(st);
                break;
            }
            case PAI_ONU_ALARM_SUF: {
                auto* x = a->mutable_onu_startup_fail_ind();
                x->set_intf_id(intf);
                x->set_onu_id(onu_id);
                x->set_status(st);
                break;
            }
            case PAI_ONU_ALARM_DF: {
                auto* x = a->mutable_onu_deactivation_failure_ind();
                x->set_intf_id(intf);
                x->set_onu_id(onu_id);
                x->set_status(st);
                break;
            }
            case PAI_ONU_ALARM_AUTH_FAIL: {
                auto* x = a->mutable_onu_activation_fail_ind();
                x->set_intf_id(intf);
                x->set_onu_id(onu_id);
                x->set_fail_reason(oo::OnuIndication::ONU_ACTIVATION_FAIL_REASON_PASSWORD_AUTHENTICATION);
                break;
            }
            case PAI_ONU_ALARM_SD: {
                auto* x = a->mutable_onu_signal_degrade_ind();
                x->set_intf_id(intf);
                x->set_onu_id(onu_id);
                x->set_status(st);
                x->set_inverse_bit_error_rate(pon_attr_u32(ev.pon_port, PAI_PON_PORT_ATTR_SD_THRESHOLD));
                break;
            }
            case PAI_ONU_ALARM_SF: {
                auto* x = a->mutable_onu_signals_fail_ind();
                x->set_intf_id(intf);
                x->set_onu_id(onu_id);
                x->set_status(st);
                x->set_inverse_bit_error_rate(pon_attr_u32(ev.pon_port, PAI_PON_PORT_ATTR_SF_THRESHOLD));
                break;
            }
            default: return;
            }
            break;
        }
        case PAI_NOTIFICATION_OMCI_RX: {
            if (!rec) return;
            auto* o = ind.mutable_omci_ind();
            o->set_intf_id(intf);
            o->set_onu_id(onu_id);
            o->set_pkt(std::string(reinterpret_cast<const char*>(ev.data.omci_rx.data), ev.data.omci_rx.length));
            break;
        }
        case PAI_NOTIFICATION_PON_STATE_CHANGE: {
            auto* i = ind.mutable_intf_oper_ind();
            i->set_type("pon");
            i->set_intf_id(intf);
            i->set_oper_state(ev.data.pon_state.status == PAI_OPER_STATUS_UP ? "up" : "down");
            i->set_speed(tech_speed_mbps(opt.tech));
            i->set_technology(tech_name(opt.tech));
            break;
        }
        default: return;
        }
        lk.unlock();
        push(std::move(ind));
    }
};

Agent::Agent(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Agent::~Agent() = default;
void Agent::stop() { impl_->stop(); }
pai_handle_t* Agent::handle() const { return impl_->h; }

std::unique_ptr<Agent> Agent::create(const Options& options, std::string* error) {
    auto s = std::make_unique<Impl>();
    s->opt = options;
    if (s->opt.device_id.empty()) s->opt.device_id = derive_mac(s->opt);
    if (!is_mac(s->opt.device_id)) {
        if (error) *error = "device ID must be a MAC address (aa:bb:cc:dd:ee:ff): " + s->opt.device_id;
        return nullptr;
    }
    std::vector<pai_kv_t> kv;
    for (const auto& [k, v] : s->opt.config) kv.push_back({k.c_str(), v.c_str()});
    if (pai_open(s->opt.driver.c_str(), static_cast<uint32_t>(kv.size()), kv.data(), &s->h) != PAI_STATUS_SUCCESS) {
        if (error) *error = std::string("pai_open: ") + pai_last_error();
        return nullptr;
    }
    s->olt = pai_olt(s->h);
    pai_attribute_t a[2]{};
    a[0].id = PAI_OLT_ATTR_MAX_PON_PORTS;
    a[1].id = PAI_OLT_ATTR_OMCI_FORMAT;
    if (pai_get(s->h, s->olt, 2, a) != PAI_STATUS_SUCCESS) {
        if (error) *error = std::string("OLT attributes: ") + pai_last_error();
        return nullptr;
    }
    if (a[1].value.u32 != PAI_OMCI_FORMAT_G988_BINARY) {
        if (error) *error = "the driver must carry G.988 binary OMCI (OpenOLT passes OMCI through as is)";
        return nullptr;
    }
    if (s->opt.pon_ports == 0) s->opt.pon_ports = a[0].value.u32;
    for (uint32_t i = 0; i < s->opt.pon_ports; ++i) {
        pai_attribute_t p[3] = {attr_u32(PAI_PON_PORT_ATTR_INDEX, i), attr_u32(PAI_PON_PORT_ATTR_TECH, s->opt.tech),
                                attr_bool(PAI_PON_PORT_ATTR_ADMIN_STATE, false)};
        pai_object_id_t oid{};
        if (pai_create(s->h, PAI_OBJECT_TYPE_PON_PORT, s->olt, 3, p, &oid) != PAI_STATUS_SUCCESS) {
            if (error) *error = "PON port " + std::to_string(i) + ": " + pai_last_error();
            return nullptr;
        }
        s->pons.push_back(oid);
        s->pon_index[oid] = i;
    }
    s->heartbeat = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    auto* raw = s.get();
    std::vector<hostpath::Backend*> backends;
    using Where = Options::SubscriberTraps;
    s->multicast = pai_supports_multicast_gem(s->h);
    const bool pon_traps = pai_supports_host_path(s->h);
    s->subscriber_switch = s->opt.subscriber_traps == Where::Switch ||
                           (s->opt.subscriber_traps == Where::Auto && !pon_traps && !s->opt.sai.pon.empty());
    if (s->subscriber_switch && (s->opt.sai.library.empty() || s->opt.sai.pon.empty())) {
        if (error) *error = "subscriber traps in the switch need --sai-library and --sai-pon";
        return nullptr;
    }
    if (s->opt.subscriber_traps == Where::Pon && !pon_traps) {
        if (error) *error = "the driver has no traps for subscriber traps on the PON";
        return nullptr;
    }
    if (pon_traps && !s->subscriber_switch) {
        s->pon_backend = std::make_unique<hostpath::PonBackend>(s->h);
        backends.push_back(s->pon_backend.get());
    }
    if (!s->opt.sai.library.empty()) {
#ifdef PAI_HOSTPATH_HAS_SAI
        hostpath::SaiSwitch::Options so{.library = s->opt.sai.library, .profile = {}};
        for (const auto& [k, v] : s->opt.sai.profile) so.profile[k] = v;
        std::string why;
        s->sai_switch = hostpath::SaiSwitch::open(so, &why);
        if (!s->sai_switch) {
            if (error) *error = "SAI: " + why;
            return nullptr;
        }
        hostpath::SaiBackend::Config cfg;
        for (const auto& n : s->opt.sai.nni) {
            const auto port = s->sai_switch->port_by_lane(n.lane);
            if (!port) {
                if (error) *error = "SAI: no port with lane " + std::to_string(n.lane);
                return nullptr;
            }
            cfg.uplinks[n.intf] = {port, n.netdev.empty() ? "nni" + std::to_string(n.intf) : n.netdev};
            s->nni_ports[n.intf] = port;
        }
        if (s->subscriber_switch) {
            for (const auto& p : s->opt.sai.pon) {
                const auto port = s->sai_switch->port_by_lane(p.lane);
                if (!port || p.intf >= s->pons.size()) {
                    if (error) *error = "SAI: no port with lane " + std::to_string(p.lane) + " or no PON port " +
                                        std::to_string(p.intf);
                    return nullptr;
                }
                cfg.pon_ports[s->pons[p.intf]] = {port, p.netdev.empty() ? "pon" + std::to_string(p.intf) : p.netdev};
            }
        }
        s->sai_backend = std::make_unique<hostpath::SaiBackend>(*s->sai_switch, std::move(cfg));
        if (auto rc = s->sai_backend->start(); rc != PAI_STATUS_SUCCESS) {
            if (error) *error = std::string("SAI host path: ") + pai_status_name(rc);
            return nullptr;
        }
        backends.push_back(s->sai_backend.get());
        if (s->opt.switch_multicast) {
            if (s->opt.sai.nni.empty() || s->opt.sai.pon.empty()) {
                if (error) *error = "switch multicast needs the SAI ports of the NNIs and the PON ports";
                return nullptr;
            }
            for (const auto& p : s->opt.sai.pon) {
                const auto port = s->sai_switch->port_by_lane(p.lane);
                if (!port) {
                    if (error) *error = "SAI: no port with lane " + std::to_string(p.lane);
                    return nullptr;
                }
                s->pon_switch_ports[p.intf] = port;
            }
            s->switch_mc = std::make_unique<hostpath::SaiMulticast>(*s->sai_switch);
        }
#else
        if (error) *error = "built without the SAI host path backend";
        return nullptr;
#endif
    }
    if (s->opt.switch_multicast && s->opt.sai.library.empty()) {
        if (error) *error = "switch multicast needs a SAI library";
        return nullptr;
    }
    if (!backends.empty()) {
        s->host = std::make_unique<hostpath::HostPath>(std::move(backends));
        s->host->on_packet([raw](const hostpath::Packet& p) { raw->packet_in(p); });
    }
    s->pump = std::thread([raw] { raw->run_pump(); });
    return std::unique_ptr<Agent>(new Agent(std::move(s)));
}

// --- OLT -----------------------------------------------------------------

Status Agent::EnableIndication(Ctx* ctx, const Empty*, grpc::ServerWriter<oo::Indication>* writer) {
    auto& s = *impl_;
    uint64_t gen;
    {
        std::lock_guard lk(s.qm);
        gen = ++s.stream_gen;
    }
    {
        std::lock_guard lk(s.m);
        if (!s.enabled && !s.disabled) {
            if (auto rc = s.set_admin_all(true); rc != PAI_STATUS_SUCCESS) return to_status(rc, "enable PON ports");
            s.enabled = true;
        }
        s.connected = true;
        oo::Indication olt;
        olt.mutable_olt_ind()->set_oper_state(s.disabled ? "down" : "up");
        if (!writer->Write(olt)) return Status::OK;
        for (uint32_t i = 0; i < s.opt.nni_ports; ++i) {
            oo::Indication nni;
            auto* n = nni.mutable_intf_oper_ind();
            n->set_type("nni");
            n->set_intf_id(i);
            n->set_oper_state("up");
            if (!writer->Write(nni)) return Status::OK;
        }
        for (uint32_t i = 0; i < s.pons.size(); ++i) {
            oo::Indication pon;
            auto* p = pon.mutable_intf_oper_ind();
            p->set_type("pon");
            p->set_intf_id(i);
            bool up = s.pon_attr_u32(s.pons[i], PAI_PON_PORT_ATTR_OPER_STATUS) == PAI_OPER_STATUS_UP;
            p->set_oper_state(up ? "up" : "down");
            p->set_speed(tech_speed_mbps(s.opt.tech));
            p->set_technology(tech_name(s.opt.tech));
            if (!writer->Write(pon)) return Status::OK;
        }
    }
    // One stream at a time: a newer EnableIndication takes over.
    for (;;) {
        oo::Indication ind;
        {
            std::unique_lock lk(s.qm);
            s.qcv.wait_for(lk, std::chrono::milliseconds(200),
                           [&] { return s.stopping || gen != s.stream_gen || !s.queue.empty(); });
            if (s.stopping || gen != s.stream_gen || ctx->IsCancelled()) return Status::OK;
            if (s.queue.empty()) continue;
            ind = std::move(s.queue.front());
            s.queue.pop_front();
        }
        if (!writer->Write(ind)) {
            std::lock_guard lk(s.qm);
            s.queue.push_front(std::move(ind));
            return Status::OK;
        }
    }
}

Status Agent::DisableOlt(Ctx*, const Empty*, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    if (auto rc = s.set_admin_all(false); rc != PAI_STATUS_SUCCESS) return to_status(rc, "disable PON ports");
    s.disabled = true;
    oo::Indication ind;
    ind.mutable_olt_ind()->set_oper_state("down");
    s.push(std::move(ind));
    return Status::OK;
}

Status Agent::ReenableOlt(Ctx*, const Empty*, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    if (auto rc = s.set_admin_all(true); rc != PAI_STATUS_SUCCESS) return to_status(rc, "enable PON ports");
    s.disabled = false;
    s.enabled = true;
    oo::Indication ind;
    ind.mutable_olt_ind()->set_oper_state("up");
    s.push(std::move(ind));
    return Status::OK;
}

Status Agent::Reboot(Ctx*, const Empty*, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    std::vector<std::pair<uint32_t, uint32_t>> keys;
    keys.reserve(s.onus.size());
    for (const auto& [key, rec] : s.onus) keys.push_back(key);
    for (const auto& [intf, onu_id] : keys) {
        if (auto rc = s.remove_children(intf, onu_id); rc != PAI_STATUS_SUCCESS)
            return to_status(rc, "remove ONU resources");
        auto& rec = s.onus.at({intf, onu_id});
        if (auto rc = pai_remove(s.h, rec.oid); rc != PAI_STATUS_SUCCESS) return to_status(rc, "remove ONU");
        s.onu_key.erase(rec.oid);
        s.onus.erase({intf, onu_id});
    }
    while (!s.traps.empty()) {
        const auto key = s.traps.begin()->first;
        if (auto rc = s.remove_trap(key); rc != PAI_STATUS_SUCCESS) return to_status(rc, "remove trap");
        s.flows.erase(key);
    }
    if (auto rc = s.set_admin_all(false); rc != PAI_STATUS_SUCCESS) return to_status(rc, "disable PON ports");
    s.enabled = s.disabled = s.connected = false;
    s.heartbeat = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    // A rebooted OLT drops its indication stream and has nothing queued.
    {
        std::lock_guard qlk(s.qm);
        ++s.stream_gen;
        s.queue.clear();
    }
    s.qcv.notify_all();
    return Status::OK;
}

Status Agent::HeartbeatCheck(Ctx*, const Empty*, oo::Heartbeat* out) {
    out->set_heartbeat_signature(impl_->heartbeat);
    return Status::OK;
}

Status Agent::GetDeviceInfo(Ctx*, const Empty*, oo::DeviceInfo* out) {
    auto& s = *impl_;
    pai_attribute_t a[3]{};
    a[0].id = PAI_OLT_ATTR_VENDOR;
    a[1].id = PAI_OLT_ATTR_MODEL;
    a[2].id = PAI_OLT_ATTR_DRIVER_VERSION;
    if (auto rc = pai_get(s.h, s.olt, 3, a); rc != PAI_STATUS_SUCCESS) return to_status(rc, "OLT attributes");
    out->set_vendor(a[0].value.chardata);
    out->set_model(a[1].value.chardata);
    out->set_hardware_version(a[1].value.chardata);
    out->set_firmware_version(a[2].value.chardata);
    out->set_device_id(s.opt.device_id);
    out->set_device_serial_number(s.opt.serial_number.empty() ? s.opt.device_id : s.opt.serial_number);
    std::lock_guard lk(s.m);
    out->set_previously_connected(s.connected);
    out->set_pon_ports(static_cast<uint32_t>(s.pons.size()));
    out->set_nni_ports(s.opt.nni_ports);
    if (s.pons.empty()) return Status::OK;

    using Pool = oo::DeviceInfo_DeviceResourceRanges_Pool;
    auto* r = out->add_ranges();
    for (uint32_t i = 0; i < s.pons.size(); ++i) r->add_intf_ids(i);
    r->set_technology(tech_name(s.opt.tech));
    auto pool = [&](Pool::PoolType type, Pool::SharingType sharing, uint32_t lo, uint32_t hi) {
        auto* p = r->add_pools();
        p->set_type(type);
        p->set_sharing(sharing);
        // OpenOLT reads a range start of 0 as unset (VOLTHA's resource
        // manager then fails), and ONU-ID 0 is never handed out there.
        p->set_start(std::max<uint32_t>(lo, 1));
        p->set_end(hi);
    };
    auto pon = s.pons.front();
    pool(Pool::ONU_ID, Pool::DEDICATED_PER_INTF, s.pon_attr_u16(pon, PAI_PON_PORT_ATTR_MIN_ONU_ID),
         s.pon_attr_u16(pon, PAI_PON_PORT_ATTR_MAX_ONU_ID));
    pool(Pool::ALLOC_ID, Pool::DEDICATED_PER_INTF, s.pon_attr_u16(pon, PAI_PON_PORT_ATTR_MIN_ALLOC_ID),
         s.pon_attr_u16(pon, PAI_PON_PORT_ATTR_MAX_ALLOC_ID));
    pool(Pool::GEMPORT_ID, Pool::DEDICATED_PER_INTF, s.pon_attr_u16(pon, PAI_PON_PORT_ATTR_MIN_GEM_ID),
         s.pon_attr_u16(pon, PAI_PON_PORT_ATTR_MAX_GEM_ID));
    // Flow IDs are the adapter's; the agent keeps them only as map keys.
    pool(Pool::FLOW_ID, Pool::SHARED_BY_ALL_INTF_ALL_TECH, 1, 16383);
    return Status::OK;
}

Status Agent::EnablePonIf(Ctx*, const oo::Interface* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto pon = s.pon(in->intf_id());
    if (!pon) return not_found("PON interface " + std::to_string(in->intf_id()));
    auto a = attr_bool(PAI_PON_PORT_ATTR_ADMIN_STATE, true);
    return to_status(pai_set(s.h, pon, &a), "enable PON interface");
}

Status Agent::DisablePonIf(Ctx*, const oo::Interface* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto pon = s.pon(in->intf_id());
    if (!pon) return not_found("PON interface " + std::to_string(in->intf_id()));
    auto a = attr_bool(PAI_PON_PORT_ATTR_ADMIN_STATE, false);
    return to_status(pai_set(s.h, pon, &a), "disable PON interface");
}

Status Agent::GetPonInterfaceInfo(Ctx*, const oo::Interface* in, oo::PonIntfInfo* out) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto pon = s.pon(in->intf_id());
    if (!pon) return not_found("PON interface " + std::to_string(in->intf_id()));
    pai_attribute_t a[2]{};
    a[0].id = PAI_PON_PORT_ATTR_ADMIN_STATE;
    a[1].id = PAI_PON_PORT_ATTR_OPER_STATUS;
    if (auto rc = pai_get(s.h, pon, 2, a); rc != PAI_STATUS_SUCCESS) return to_status(rc, "PON attributes");
    out->set_intf_id(in->intf_id());
    if (!a[0].value.booldata)
        out->set_state(oo::PonIntfInfo::DISABLED);
    else if (a[1].value.u32 == PAI_OPER_STATUS_UP)
        out->set_state(oo::PonIntfInfo::ACTIVE_WORKING);
    else
        out->set_state(oo::PonIntfInfo::INACTIVE);
    out->set_los(a[0].value.booldata && a[1].value.u32 != PAI_OPER_STATUS_UP ? oo::ON : oo::OFF);
    return Status::OK;
}

// --- Statistics ----------------------------------------------------------

Status Agent::CollectStatistics(Ctx*, const Empty*, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    for (uint32_t i = 0; i < s.pons.size(); ++i) {
        oo::Indication ind;
        if (auto rc = s.pon_port_stats(i, ind.mutable_port_stats()); rc != PAI_STATUS_SUCCESS)
            return to_status(rc, "PON " + std::to_string(i) + " statistics");
        s.push(std::move(ind));
    }
    for (const auto& [intf, port] : s.nni_ports) {
        oo::Indication ind;
        if (s.nni_port_stats(intf, ind.mutable_port_stats())) s.push(std::move(ind));
    }
    return Status::OK;
}

Status Agent::GetPonPortStatistics(Ctx*, const oo::Interface* in, ::common::PortStatistics* out) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    if (!s.pon(in->intf_id())) return not_found("PON interface " + std::to_string(in->intf_id()));
    return to_status(s.pon_port_stats(in->intf_id(), out), "PON statistics");
}

Status Agent::GetNniPortStatistics(Ctx*, const oo::Interface* in, ::common::PortStatistics* out) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    if (s.nni_ports.empty())
        return Status(StatusCode::UNIMPLEMENTED, "NNI statistics are the switch's; no switch port configured");
    if (!s.nni_port_stats(in->intf_id(), out)) return not_found("NNI interface " + std::to_string(in->intf_id()));
    return Status::OK;
}

// --- ONU -----------------------------------------------------------------

Status Agent::ActivateOnu(Ctx*, const oo::Onu* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto pon = s.pon(in->intf_id());
    if (!pon) return not_found("PON interface " + std::to_string(in->intf_id()));
    if (auto* rec = s.onu(in->intf_id(), in->onu_id())) {
        auto a = attr_bool(PAI_ONU_ATTR_ADMIN_STATE, true);
        rec->admin = true;
        return to_status(pai_set(s.h, rec->oid, &a), "activate ONU");
    }
    const auto& sn = in->serial_number();
    if (sn.vendor_id().size() != 4 || sn.vendor_specific().size() != 4)
        return Status(StatusCode::INVALID_ARGUMENT, "serial number must be 4 + 4 octets");
    OnuRec rec;
    std::memcpy(rec.sn.vendor_id, sn.vendor_id().data(), 4);
    std::memcpy(rec.sn.vssn, sn.vendor_specific().data(), 4);
    pai_attribute_t a[3]{};
    a[0].id = PAI_ONU_ATTR_SERIAL_NUMBER;
    a[0].value.sn = rec.sn;
    a[1] = attr_u16(PAI_ONU_ATTR_ONU_ID, static_cast<uint16_t>(in->onu_id()));
    a[2] = attr_bool(PAI_ONU_ATTR_ADMIN_STATE, true);
    if (in->onu_id() > UINT16_MAX) return Status(StatusCode::INVALID_ARGUMENT, "ONU-ID out of range");
    if (auto rc = pai_create(s.h, PAI_OBJECT_TYPE_ONU, pon, 3, a, &rec.oid); rc != PAI_STATUS_SUCCESS)
        return to_status(rc, "create ONU");
    s.onu_key[rec.oid] = {in->intf_id(), in->onu_id()};
    s.onus[{in->intf_id(), in->onu_id()}] = rec;
    return Status::OK;
}

Status Agent::DeactivateOnu(Ctx*, const oo::Onu* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto* rec = s.onu(in->intf_id(), in->onu_id());
    if (!rec) return not_found("ONU " + std::to_string(in->onu_id()));
    auto a = attr_bool(PAI_ONU_ATTR_ADMIN_STATE, false);
    rec->admin = false;
    return to_status(pai_set(s.h, rec->oid, &a), "deactivate ONU");
}

Status Agent::DeleteOnu(Ctx*, const oo::Onu* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto* rec = s.onu(in->intf_id(), in->onu_id());
    if (!rec) return not_found("ONU " + std::to_string(in->onu_id()));
    if (auto rc = s.remove_children(in->intf_id(), in->onu_id()); rc != PAI_STATUS_SUCCESS)
        return to_status(rc, "remove ONU resources");
    if (auto rc = pai_remove(s.h, rec->oid); rc != PAI_STATUS_SUCCESS) return to_status(rc, "remove ONU");
    s.onu_key.erase(rec->oid);
    s.onus.erase({in->intf_id(), in->onu_id()});
    return Status::OK;
}

Status Agent::GetOnuInfo(Ctx*, const oo::Onu* in, oo::OnuInfo* out) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    out->set_onu_id(in->onu_id());
    auto* rec = s.onu(in->intf_id(), in->onu_id());
    if (!rec) {
        out->set_state(oo::OnuInfo::NOT_CONFIGURED);
        return Status::OK;
    }
    pai_attribute_t a{};
    a.id = PAI_ONU_ATTR_STATE;
    if (auto rc = pai_get(s.h, rec->oid, 1, &a); rc != PAI_STATUS_SUCCESS) return to_status(rc, "ONU state");
    const bool enabled = rec->admin && !rec->disabled;
    if (!enabled)
        out->set_state(oo::OnuInfo::DISABLED);
    else if (a.value.u32 == PAI_ONU_STATE_O5)
        out->set_state(oo::OnuInfo::ACTIVE);
    else
        out->set_state(oo::OnuInfo::INACTIVE);
    out->set_losi(enabled && a.value.u32 != PAI_ONU_STATE_O5 ? oo::ON : oo::OFF);
    return Status::OK;
}

Status Agent::GetOnuStatistics(Ctx*, const oo::Onu* in, oo::OnuStatistics* out) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto* rec = s.onu(in->intf_id(), in->onu_id());
    if (!rec) return not_found("ONU " + std::to_string(in->onu_id()));
    static const pai_stat_id_t ids[] = {
        PAI_ONU_STAT_US_BITS,          PAI_ONU_STAT_BIP_ERRORS,
        PAI_ONU_STAT_FEC_CODEWORDS,    PAI_ONU_STAT_FEC_CORRECTED_CODEWORDS,
        PAI_ONU_STAT_FEC_UNCORRECTABLE_CODEWORDS, PAI_ONU_STAT_FEC_CORRECTED_SYMBOLS,
        PAI_ONU_STAT_OMCI_RX,          PAI_ONU_STAT_PLOAM_RX,
    };
    uint64_t v[std::size(ids)]{};
    if (auto rc = s.stats(rec->oid, std::size(ids), ids, v); rc != PAI_STATUS_SUCCESS)
        return to_status(rc, "ONU statistics");
    out->set_intf_id(in->intf_id());
    out->set_onu_id(in->onu_id());
    out->set_bip_units(v[0]);
    out->set_bip_errors(v[1]);
    out->set_fec_codewords(v[2]);
    out->set_fec_codewords_corrected(v[3]);
    out->set_fec_codewords_uncorrectable(v[4]);
    out->set_fec_corrected_symbols(v[5]);
    out->set_rx_omci(v[6]);
    out->set_rx_ploams_non_idle(v[7]);
    out->set_timestamp(static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()));
    return Status::OK;
}

Status Agent::DisableOnu(Ctx*, const oo::InterfaceOnuSerialNumberOnuId* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    return s.set_disabled(in->intf_id_serial_num().intf_id(), in->onu_id(), true);
}

Status Agent::EnableOnu(Ctx*, const oo::InterfaceOnuSerialNumberOnuId* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    return s.set_disabled(in->intf_id_serial_num().intf_id(), in->onu_id(), false);
}

Status Agent::DisableOnuSerialNumber(Ctx*, const oo::InterfaceOnuSerialNumber* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto id = s.onu_by_sn(in->intf_id(), in->onu_serial_number());
    if (!id) return not_found("no ONU with that serial number on PON " + std::to_string(in->intf_id()));
    return s.set_disabled(in->intf_id(), *id, true);
}

Status Agent::EnableOnuSerialNumber(Ctx*, const oo::InterfaceOnuSerialNumber* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto id = s.onu_by_sn(in->intf_id(), in->onu_serial_number());
    if (!id) return not_found("no ONU with that serial number on PON " + std::to_string(in->intf_id()));
    return s.set_disabled(in->intf_id(), *id, false);
}

Status Agent::OmciMsgOut(Ctx*, const oo::OmciMsg* in, Empty*) {
    auto& s = *impl_;
    pai_object_id_t oid;
    {
        std::lock_guard lk(s.m);
        auto* rec = s.onu(in->intf_id(), in->onu_id());
        if (!rec) return not_found("ONU " + std::to_string(in->onu_id()));
        oid = rec->oid;
    }
    auto msg = omci_payload(in->pkt());
    return to_status(pai_omci_send(s.h, oid, msg.data(), static_cast<uint32_t>(msg.size())), "send OMCI");
}

// --- Tech profile: T-CONTs and GEM ports ----------------------------------

Status Agent::CreateTrafficSchedulers(Ctx*, const tp::TrafficSchedulers* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto* rec = s.onu(in->intf_id(), in->onu_id());
    if (!rec) return not_found("ONU " + std::to_string(in->onu_id()));
    for (const auto& ts : in->traffic_scheds()) {
        // Downstream scheduling is the Ethernet side's (SAI egress queues).
        if (ts.direction() == tp::DOWNSTREAM) continue;
        TpKey key{in->intf_id(), in->onu_id(), in->uni_id(), ts.tech_profile_id()};
        if (s.tconts.contains(key)) continue;
        const auto& sh = ts.traffic_shaping_info();
        uint32_t extra = PAI_DBA_ADDITIONAL_NONE;
        switch (ts.scheduler().additional_bw()) {
        case tp::AdditionalBW_NA: extra = PAI_DBA_ADDITIONAL_NON_ASSURED; break;
        case tp::AdditionalBW_BestEffort:
        case tp::AdditionalBW_Auto: extra = PAI_DBA_ADDITIONAL_BEST_EFFORT; break;
        default: break;
        }
        // Tech profile rates are kbit/s; GIR is the fixed share, CIR the assured.
        pai_attribute_t p[4] = {attr_u64(PAI_DBA_PROFILE_ATTR_FIXED_BPS, uint64_t{sh.gir()} * 1000),
                                attr_u64(PAI_DBA_PROFILE_ATTR_ASSURED_BPS, uint64_t{sh.cir()} * 1000),
                                attr_u64(PAI_DBA_PROFILE_ATTR_MAX_BPS, uint64_t{sh.pir()} * 1000),
                                attr_u32(PAI_DBA_PROFILE_ATTR_ADDITIONAL, extra)};
        TcontRec t;
        t.alloc_id = ts.alloc_id();
        if (auto rc = pai_create(s.h, PAI_OBJECT_TYPE_DBA_PROFILE, s.olt, 4, p, &t.profile); rc != PAI_STATUS_SUCCESS)
            return to_status(rc, "create DBA profile for alloc " + std::to_string(t.alloc_id));
        pai_attribute_t c[2] = {attr_u16(PAI_TCONT_ATTR_ALLOC_ID, static_cast<uint16_t>(t.alloc_id)),
                                attr_oid(PAI_TCONT_ATTR_DBA_PROFILE, t.profile)};
        if (auto rc = pai_create(s.h, PAI_OBJECT_TYPE_TCONT, rec->oid, 2, c, &t.oid); rc != PAI_STATUS_SUCCESS) {
            auto st = to_status(rc, "create T-CONT " + std::to_string(t.alloc_id));
            pai_remove(s.h, t.profile);
            return st;
        }
        s.tconts[key] = t;
        if (auto rc = s.create_waiting(key, t.oid); rc != PAI_STATUS_SUCCESS)
            return to_status(rc, "create GEM ports waiting for T-CONT " + std::to_string(t.alloc_id));
    }
    return Status::OK;
}

Status Agent::RemoveTrafficSchedulers(Ctx*, const tp::TrafficSchedulers* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    for (const auto& ts : in->traffic_scheds()) {
        if (ts.direction() == tp::DOWNSTREAM) continue;
        auto it = s.tconts.find(TpKey{in->intf_id(), in->onu_id(), in->uni_id(), ts.tech_profile_id()});
        if (it == s.tconts.end()) continue;
        if (auto rc = pai_remove(s.h, it->second.oid); rc != PAI_STATUS_SUCCESS)
            return to_status(rc, "remove T-CONT " + std::to_string(it->second.alloc_id));
        pai_remove(s.h, it->second.profile);
        s.tconts.erase(it);
    }
    return Status::OK;
}

Status Agent::CreateTrafficQueues(Ctx*, const tp::TrafficQueues* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    TpKey key{in->intf_id(), in->onu_id(), in->uni_id(), in->tech_profile_id()};
    auto t = s.tconts.find(key);
    for (const auto& q : in->traffic_queues()) {
        auto [it, added] = s.gems.try_emplace({in->intf_id(), q.gemport_id()});
        auto& gem = it->second;
        if (added) {
            gem.tp = key;
            gem.encrypted = q.aes_encryption();
        }
        if (!gem.oid && t != s.tconts.end()) {
            if (auto rc = s.create_gem(q.gemport_id(), gem, t->second.oid); rc != PAI_STATUS_SUCCESS) {
                s.gems.erase(it);
                return to_status(rc, "create GEM port " + std::to_string(q.gemport_id()));
            }
        }
        (q.direction() == tp::DOWNSTREAM ? gem.downstream : gem.upstream) = true;
        if (q.direction() == tp::BIDIRECTIONAL) gem.downstream = true;
    }
    return Status::OK;
}

Status Agent::RemoveTrafficQueues(Ctx*, const tp::TrafficQueues* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    for (const auto& q : in->traffic_queues()) {
        auto it = s.gems.find({in->intf_id(), q.gemport_id()});
        if (it == s.gems.end()) continue;
        auto& gem = it->second;
        if (q.direction() != tp::DOWNSTREAM) gem.upstream = false;
        if (q.direction() != tp::UPSTREAM) gem.downstream = false;
        if (gem.upstream || gem.downstream) continue;
        if (!gem.pending_flows.empty() || !gem.pending_traps.empty())
            return Status(StatusCode::FAILED_PRECONDITION, "GEM port " + std::to_string(q.gemport_id()) + " has flows");
        if (auto rc = s.remove_gem(gem); rc != PAI_STATUS_SUCCESS)
            return to_status(rc, "remove GEM port " + std::to_string(q.gemport_id()));
        s.gems.erase(it);
    }
    return Status::OK;
}

Status Agent::GetGemPortStatistics(Ctx*, const oo::OnuPacket* in, oo::GemPortStatistics* out) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto it = s.gems.find({in->intf_id(), in->gemport_id()});
    if (it == s.gems.end() || !it->second.oid) return not_found("GEM port " + std::to_string(in->gemport_id()));
    static const pai_stat_id_t ids[] = {PAI_GEM_PORT_STAT_US_FRAMES, PAI_GEM_PORT_STAT_US_BYTES,
                                        PAI_GEM_PORT_STAT_DS_FRAMES, PAI_GEM_PORT_STAT_DS_BYTES};
    uint64_t v[4]{};
    if (auto rc = s.stats(it->second.oid, 4, ids, v); rc != PAI_STATUS_SUCCESS)
        return to_status(rc, "GEM port statistics");
    out->set_intf_id(in->intf_id());
    out->set_onu_id(it->second.tp.onu);
    out->set_gemport_id(in->gemport_id());
    out->set_rx_packets(v[0]);
    out->set_rx_bytes(v[1]);
    out->set_tx_packets(v[2]);
    out->set_tx_bytes(v[3]);
    out->set_timestamp(static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()));
    return Status::OK;
}

Status Agent::GetAllocIdStatistics(Ctx*, const oo::OnuPacket* in, oo::OnuAllocIdStatistics* out) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    auto t = std::find_if(s.tconts.begin(), s.tconts.end(), [&](const auto& kv) {
        return kv.first.intf == in->intf_id() && kv.second.alloc_id == in->alloc_id();
    });
    if (t == s.tconts.end()) return not_found("alloc ID " + std::to_string(in->alloc_id()));
    static const pai_stat_id_t id = PAI_GEM_PORT_STAT_US_BYTES;
    uint64_t bytes = 0;
    for (const auto& [k, gem] : s.gems) {
        if (gem.tp != t->first || !gem.oid) continue;
        uint64_t v = 0;
        if (auto rc = s.stats(gem.oid, 1, &id, &v); rc != PAI_STATUS_SUCCESS)
            return to_status(rc, "GEM port " + std::to_string(k.second) + " statistics");
        bytes += v;
    }
    out->set_intfid(in->intf_id());
    out->set_allocid(in->alloc_id());
    out->set_rxbytes(bytes);
    return Status::OK;
}

// --- Flows ---------------------------------------------------------------

Status Agent::FlowAdd(Ctx*, const oo::Flow* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    std::pair<uint64_t, std::string> key{in->flow_id(), in->flow_type()};
    if (s.flows.contains(key) || s.mcast_flows.contains(key)) return Status::OK;
    if (in->flow_type() == "multicast") {
        const auto [outer, inner] = vlan_match(in->classifier());
        s.mcast_flows[key] = {.group = in->group_id(),
                              .outer = outer,
                              .inner = inner,
                              .priority = in->priority() > 0 ? static_cast<uint32_t>(in->priority()) : 0,
                              .address = in->classifier().dst_ip(),
                              .nni = in->network_intf_id() >= 0 ? static_cast<uint32_t>(in->network_intf_id()) : 0};
        return to_status(s.sync_multicast(), "multicast flow " + std::to_string(in->flow_id()));
    }

    uint32_t dir;
    if (in->flow_type() == "upstream")
        dir = PAI_FLOW_DIRECTION_UPSTREAM;
    else if (in->flow_type() == "downstream")
        dir = PAI_FLOW_DIRECTION_DOWNSTREAM;
    else
        return Status(StatusCode::UNIMPLEMENTED, in->flow_type() + " flows are not supported");

    const auto& c = in->classifier();
    const auto& cmd = in->action().cmd();
    if (cmd.trap_to_host()) return s.add_trap(*in, key);
    // NNI-only flows are switch functions (SAI); nothing on the PON side.
    if (in->gemport_id() <= 0 && !in->replicate_flow()) {
        s.flows[key] = {};
        return Status::OK;
    }
    if (cmd.add_inner_tag() || cmd.remove_inner_tag() || cmd.translate_inner_tag())
        return Status(StatusCode::UNIMPLEMENTED, "inner tag operations belong to the switch (SAI)");

    const auto [outer, inner] = vlan_match(c);

    uint32_t action = PAI_FLOW_VLAN_ACTION_NONE;
    if (cmd.translate_outer_tag() || (cmd.add_outer_tag() && cmd.remove_outer_tag()))
        action = PAI_FLOW_VLAN_ACTION_TRANSLATE;
    else if (cmd.add_outer_tag())
        action = PAI_FLOW_VLAN_ACTION_PUSH;
    else if (cmd.remove_outer_tag())
        action = PAI_FLOW_VLAN_ACTION_POP;

    std::vector<std::pair<uint32_t, uint8_t>> targets;  // (GEM ID, PCP match)
    if (in->replicate_flow()) {
        for (const auto& [pbit, gem] : in->pbit_to_gemport()) targets.emplace_back(gem, static_cast<uint8_t>(pbit));
    } else {
        uint8_t pcp = c.o_pbits() && c.o_pbits() <= 7 ? static_cast<uint8_t>(c.o_pbits()) : PAI_PCP_ANY;
        targets.emplace_back(static_cast<uint32_t>(in->gemport_id()), pcp);
    }

    std::vector<pai_object_id_t> created;
    auto undo = [&] {
        for (auto oid : created) pai_remove(s.h, oid);
        s.drop_pending(key);
    };
    for (const auto& [gem_id, pcp] : targets) {
        auto g = s.gems.find({static_cast<uint32_t>(in->access_intf_id()), gem_id});
        if (g == s.gems.end()) {
            undo();
            return not_found("GEM port " + std::to_string(gem_id));
        }
        // MAC forwarding is the switch's; it has picked the GEM port when it
        // tags the frame with the GEM port's internal tag.
        if (!c.dst_mac().empty() && !(dir == PAI_FLOW_DIRECTION_DOWNSTREAM && s.subscriber_switch)) {
            undo();
            return Status(StatusCode::UNIMPLEMENTED, "MAC matches belong to the switch (SAI)");
        }
        std::vector<pai_attribute_t> a = {
            attr_u32(PAI_FLOW_ATTR_DIRECTION, dir),
            attr_u16(PAI_FLOW_ATTR_MATCH_OUTER_VID, outer),
            attr_u16(PAI_FLOW_ATTR_MATCH_INNER_VID, inner),
            attr_u8(PAI_FLOW_ATTR_MATCH_OUTER_PCP, pcp),
            attr_u16(PAI_FLOW_ATTR_MATCH_ETHERTYPE, static_cast<uint16_t>(c.eth_type())),
            attr_u32(PAI_FLOW_ATTR_VLAN_ACTION, action),
            attr_u32(PAI_FLOW_ATTR_PRIORITY, in->priority() > 0 ? static_cast<uint32_t>(in->priority()) : 0),
        };
        if (action == PAI_FLOW_VLAN_ACTION_PUSH || action == PAI_FLOW_VLAN_ACTION_TRANSLATE) {
            a.push_back(attr_u16(PAI_FLOW_ATTR_ACTION_VID, static_cast<uint16_t>(in->action().o_vid())));
            if (cmd.remark_outer_pbits() || cmd.add_outer_tag())
                a.push_back(attr_u8(PAI_FLOW_ATTR_ACTION_PCP, static_cast<uint8_t>(in->action().o_pbits())));
        }
        if (!g->second.oid) {
            g->second.pending_flows.emplace_back(key, std::move(a));
            continue;
        }
        pai_object_id_t oid{};
        if (auto rc = pai_create(s.h, PAI_OBJECT_TYPE_FLOW, g->second.oid, static_cast<uint32_t>(a.size()), a.data(),
                                 &oid);
            rc != PAI_STATUS_SUCCESS) {
            auto st = to_status(rc, "create flow " + std::to_string(in->flow_id()));
            undo();
            return st;
        }
        created.push_back(oid);
        s.bind_line(key, static_cast<uint16_t>(gem_id), g->second, a);
    }
    s.flows[key] = std::move(created);
    s.onu_flows[{static_cast<uint32_t>(in->access_intf_id()), static_cast<uint32_t>(in->onu_id())}].insert(key);
    return Status::OK;
}

Status Agent::FlowRemove(Ctx*, const oo::Flow* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    if (auto rc = s.remove_trap({in->flow_id(), in->flow_type()}); rc != PAI_STATUS_SUCCESS)
        return to_status(rc, "remove trap");
    if (s.mcast_flows.erase({in->flow_id(), in->flow_type()}))
        return to_status(s.sync_multicast(), "remove multicast flow " + std::to_string(in->flow_id()));
    auto it = s.flows.find({in->flow_id(), in->flow_type()});
    if (it == s.flows.end()) return Status::OK;
    if (s.host) s.unbind_lines(it->first);
    auto& oids = it->second;
    while (!oids.empty()) {
        if (auto rc = pai_remove(s.h, oids.back()); rc != PAI_STATUS_SUCCESS) return to_status(rc, "remove flow");
        oids.pop_back();
    }
    s.drop_pending(it->first);
    s.flows.erase(it);
    if (auto of = s.onu_flows.find({static_cast<uint32_t>(in->access_intf_id()), static_cast<uint32_t>(in->onu_id())});
        of != s.onu_flows.end())
        of->second.erase({in->flow_id(), in->flow_type()});
    return Status::OK;
}

// --- Multicast groups ----------------------------------------------------

Status Agent::PerformGroupOperation(Ctx*, const oo::Group* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    for (const auto& m : in->members())
        if (m.interface_type() != oo::GroupMember::PON)
            return Status(StatusCode::UNIMPLEMENTED, "group members on EPON paths");
    auto& members = s.groups[in->group_id()];
    if (in->command() == oo::Group::SET_MEMBERS) members.clear();
    for (const auto& m : in->members()) {
        if (in->command() == oo::Group::REMOVE_MEMBERS)
            members.erase(m.interface_id());
        else
            members[m.interface_id()] = m.gem_port_id();
    }
    return to_status(s.sync_multicast(), "multicast group " + std::to_string(in->group_id()));
}

Status Agent::DeleteGroup(Ctx*, const oo::Group* in, Empty*) {
    auto& s = *impl_;
    std::lock_guard lk(s.m);
    s.groups.erase(in->group_id());
    return to_status(s.sync_multicast(), "delete multicast group " + std::to_string(in->group_id()));
}

// --- Host path -----------------------------------------------------------

// A trap_to_host flow. From a subscriber (upstream with an access
// interface) it becomes a trap on its GEM port, else its ONU, else its PON
// port; from the NNI a trap in the switch. Without a backend for its side it
// is accepted with nothing programmed.
Status Agent::Impl::add_trap(const oo::Flow& f, const FlowKey& key) {
    if (!host) {
        flows[key] = {};
        return Status::OK;
    }
    auto match = trap_match(f.classifier());
    if (!match) return Status(StatusCode::UNIMPLEMENTED, "trap without a protocol to match");
    TrapRec rec;
    rec.flow_id = f.flow_id();
    rec.cookie = f.cookie();
    rec.port_no = f.port_no();
    hostpath::Rule rule;
    rule.match = *match;
    const bool subscriber = f.flow_type() == "upstream" && f.access_intf_id() >= 0;
    if (!subscriber) {
        // VOLTHA's adapter calls an NNI trap with no VLAN criterion (IGMP's)
        // untagged; the router's frames on the NNI carry its VLAN.
        if (rule.match.outer_vid == PAI_VLAN_UNTAGGED && !f.classifier().o_vid())
            rule.match.outer_vid = PAI_VLAN_ANY;
        rule.side = hostpath::Side::Uplink;
        rule.uplink_port = f.network_intf_id() >= 0 ? static_cast<uint32_t>(f.network_intf_id()) : hostpath::kAllUplinks;
        traps[key] = rec;
        if (auto rc = install_trap(key, rule); rc != PAI_STATUS_SUCCESS) {
            traps.erase(key);
            if (rc != PAI_STATUS_NOT_SUPPORTED) return to_status(rc, "trap flow " + std::to_string(f.flow_id()));
        }
        flows[key] = {};
        return Status::OK;
    }
    if (!pon_backend && !subscriber_switch) {
        flows[key] = {};
        return Status::OK;
    }
    rec.intf = static_cast<uint32_t>(f.access_intf_id());
    rec.onu = f.onu_id() >= 0 ? static_cast<uint32_t>(f.onu_id()) : 0;
    rec.uni = f.uni_id() >= 0 ? static_cast<uint32_t>(f.uni_id()) : 0;
    std::set<uint32_t> gem_ids;
    if (f.replicate_flow())
        for (const auto& [pbit, gem] : f.pbit_to_gemport()) gem_ids.insert(gem);
    else if (f.gemport_id() > 0)
        gem_ids.insert(static_cast<uint32_t>(f.gemport_id()));
    std::vector<GemRec*> targets;
    for (auto id : gem_ids) {
        auto g = gems.find({rec.intf, id});
        if (g == gems.end()) return not_found("GEM port " + std::to_string(id));
        targets.push_back(&g->second);
    }
    if (targets.empty()) {
        if (f.onu_id() >= 0) {
            auto* o = onu(rec.intf, rec.onu);
            if (!o) return not_found("ONU " + std::to_string(f.onu_id()));
            rule.scope = o->oid;
        } else {
            rule.scope = pon(rec.intf);
            if (!rule.scope) return not_found("PON interface " + std::to_string(rec.intf));
        }
    }
    traps[key] = rec;
    auto install = [&](const hostpath::Rule& r) {
        if (auto rc = install_trap(key, r); rc != PAI_STATUS_SUCCESS) {
            remove_trap(key);
            return to_status(rc, "trap flow " + std::to_string(f.flow_id()));
        }
        return Status::OK;
    };
    if (targets.empty()) {
        if (auto st = install(rule); !st.ok()) return st;
    }
    for (auto* g : targets) {
        if (!g->oid) {
            g->pending_traps.emplace_back(key, rule);
            continue;
        }
        rule.scope = g->oid;
        if (auto st = install(rule); !st.ok()) return st;
    }
    flows[key] = {};
    if (f.onu_id() >= 0) onu_flows[{rec.intf, rec.onu}].insert(key);
    return Status::OK;
}

Status Agent::OnuPacketOut(Ctx*, const oo::OnuPacket* in, Empty*) {
    auto& s = *impl_;
    if (!s.host) return Status(StatusCode::UNIMPLEMENTED, "the driver has no host path");
    pai_object_id_t gem;
    {
        std::lock_guard lk(s.m);
        auto g = s.gems.find({in->intf_id(), in->gemport_id()});
        if (g == s.gems.end() || !g->second.oid) return not_found("GEM port " + std::to_string(in->gemport_id()));
        if (g->second.tp.onu != in->onu_id())
            return Status(StatusCode::INVALID_ARGUMENT, "GEM port " + std::to_string(in->gemport_id()) +
                                                            " is not on ONU " + std::to_string(in->onu_id()));
        gem = g->second.oid;
    }
    const auto& pkt = in->pkt();
    return to_status(s.host->send_to_subscriber(
                         gem, std::span(reinterpret_cast<const uint8_t*>(pkt.data()), pkt.size())),
                     "packet out to GEM port " + std::to_string(in->gemport_id()));
}

Status Agent::UplinkPacketOut(Ctx*, const oo::UplinkPacket* in, Empty*) {
    auto& s = *impl_;
    if (!s.host) return Status(StatusCode::UNIMPLEMENTED, "the driver has no host path");
    const auto& pkt = in->pkt();
    return to_status(
        s.host->send_to_uplink(in->intf_id(), std::span(reinterpret_cast<const uint8_t*>(pkt.data()), pkt.size())),
        "packet out to NNI " + std::to_string(in->intf_id()));
}

}  // namespace pai::openolt
