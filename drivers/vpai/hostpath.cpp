// SPDX-License-Identifier: Apache-2.0
// Host path: traps classifying the frames simulated ONUs send on pkt.upstream,
// and frames from the host sent downstream on pkt.downstream.
//
// Frames that no trap lifts are counted on their GEM port and go on to the
// switch when the PON port has a netdev towards it (switchport.cpp), else
// they are dropped.
#include <algorithm>
#include <cstdio>

#include "driver.h"
#include "util.h"

namespace vpai {
namespace {

constexpr std::uint16_t kMaxVid = 4094;

// The headers a trap can match on, parsed from an Ethernet frame.
struct Headers {
    std::uint16_t outer_vid = PAI_VLAN_UNTAGGED;
    std::uint16_t ethertype = 0;
    int ip_protocol = -1;  // IPv4 protocol / IPv6 next header after hop-by-hop options
    int src_port = -1;
    int dst_port = -1;
    int icmp6_type = -1;
};

bool is_tpid(std::uint16_t t) { return t == 0x8100 || t == 0x88A8 || t == 0x9100; }

std::uint16_t be16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] << 8 | p[1]); }

bool parse(const std::vector<std::uint8_t>& f, Headers& h) {
    if (f.size() < 14) return false;
    std::size_t off = 12;
    bool outer = true;
    while (off + 4 <= f.size() && is_tpid(be16(&f[off]))) {
        if (outer) h.outer_vid = be16(&f[off + 2]) & 0x0FFF;
        outer = false;
        off += 4;
    }
    if (off + 2 > f.size()) return false;
    h.ethertype = be16(&f[off]);
    off += 2;
    std::size_t l4 = 0;
    if (h.ethertype == 0x0800 && off + 20 <= f.size()) {
        const std::size_t ihl = (f[off] & 0x0F) * 4u;
        h.ip_protocol = f[off + 9];
        const bool first_fragment = (be16(&f[off + 6]) & 0x1FFF) == 0;
        if (ihl >= 20 && first_fragment) l4 = off + ihl;
    } else if (h.ethertype == 0x86DD && off + 40 <= f.size()) {
        int next = f[off + 6];
        l4 = off + 40;
        if (next == 0 && l4 + 8 <= f.size()) {  // hop-by-hop options, as on MLD reports
            next = f[l4];
            l4 += (f[l4 + 1] + 1u) * 8u;
        }
        h.ip_protocol = next;
    }
    if (l4 && (h.ip_protocol == 6 || h.ip_protocol == 17) && l4 + 4 <= f.size()) {
        h.src_port = be16(&f[l4]);
        h.dst_port = be16(&f[l4 + 2]);
    } else if (l4 && h.ethertype == 0x86DD && h.ip_protocol == 58 && l4 < f.size()) {
        h.icmp6_type = f[l4];
    }
    return true;
}

bool port_is(const Headers& h, int a, int b) {
    return h.src_port == a || h.src_port == b || h.dst_port == a || h.dst_port == b;
}

bool matches(const TrapObj& t, const Headers& h) {
    if (t.outer_vid != PAI_VLAN_ANY && t.outer_vid != h.outer_vid) return false;
    switch (t.protocol) {
    case PAI_TRAP_PROTOCOL_EAPOL: return h.ethertype == 0x888E;
    case PAI_TRAP_PROTOCOL_DHCPV4: return h.ethertype == 0x0800 && h.ip_protocol == 17 && port_is(h, 67, 68);
    case PAI_TRAP_PROTOCOL_DHCPV6: return h.ethertype == 0x86DD && h.ip_protocol == 17 && port_is(h, 546, 547);
    case PAI_TRAP_PROTOCOL_IGMP: return h.ethertype == 0x0800 && h.ip_protocol == 2;
    case PAI_TRAP_PROTOCOL_MLD:
        return h.icmp6_type == 130 || h.icmp6_type == 131 || h.icmp6_type == 132 || h.icmp6_type == 143;
    case PAI_TRAP_PROTOCOL_PPPOE_DISCOVERY: return h.ethertype == 0x8863;
    case PAI_TRAP_PROTOCOL_ARP: return h.ethertype == 0x0806;
    case PAI_TRAP_PROTOCOL_ND: return h.icmp6_type >= 133 && h.icmp6_type <= 137;
    case PAI_TRAP_PROTOCOL_CFM: return h.ethertype == 0x8902;
    case PAI_TRAP_PROTOCOL_CUSTOM:
        return h.ethertype == t.ethertype && (!t.ip_protocol || h.ip_protocol == t.ip_protocol) &&
               (!t.l4_port || h.src_port == t.l4_port || h.dst_port == t.l4_port);
    }
    return false;
}

bool known_protocol(std::uint32_t p) {
    return p <= PAI_TRAP_PROTOCOL_CFM || p == PAI_TRAP_PROTOCOL_CUSTOM;
}

std::string to_hex(const std::uint8_t* p, std::uint32_t n) {
    static const char* const digits = "0123456789abcdef";
    std::string s(n * 2, '0');
    for (std::uint32_t i = 0; i < n; ++i) {
        s[2 * i] = digits[p[i] >> 4];
        s[2 * i + 1] = digits[p[i] & 0x0F];
    }
    return s;
}

bool from_hex(const std::string& s, std::vector<std::uint8_t>& out) {
    if (s.size() % 2) return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out.resize(s.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i) {
        const int hi = nibble(s[2 * i]), lo = nibble(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<std::uint8_t>(hi << 4 | lo);
    }
    return true;
}

}  // namespace

pai_status_t Driver::parse_trap(pai_object_id_t scope, std::uint32_t count, const pai_attribute_t* attrs,
                                TrapObj& t) const {
    t.scope = scope;
    bool has_protocol = false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& a = attrs[i];
        const auto& v = a.value;
        switch (a.id) {
        case PAI_TRAP_ATTR_PROTOCOL:
            if (!known_protocol(v.u32)) return PAI_STATUS_INVALID_ATTR_VALUE;
            t.protocol = static_cast<pai_trap_protocol_t>(v.u32);
            has_protocol = true;
            break;
        case PAI_TRAP_ATTR_MATCH_OUTER_VID:
            if (v.u16 > kMaxVid && v.u16 != PAI_VLAN_ANY && v.u16 != PAI_VLAN_UNTAGGED)
                return PAI_STATUS_INVALID_ATTR_VALUE;
            t.outer_vid = v.u16;
            break;
        case PAI_TRAP_ATTR_MATCH_ETHERTYPE:
            if (v.u16 < 0x0600) return PAI_STATUS_INVALID_ATTR_VALUE;
            t.ethertype = v.u16;
            break;
        case PAI_TRAP_ATTR_MATCH_IP_PROTOCOL: t.ip_protocol = v.u8; break;
        case PAI_TRAP_ATTR_MATCH_L4_PORT: t.l4_port = v.u16; break;
        case PAI_TRAP_ATTR_ACTION:
            if (v.u32 > PAI_TRAP_ACTION_DROP) return PAI_STATUS_INVALID_ATTR_VALUE;
            t.action = static_cast<pai_trap_action_t>(v.u32);
            break;
        case PAI_TRAP_ATTR_RATE_PPS: t.rate_pps = v.u32; break;
        case PAI_TRAP_ATTR_ADMIN_STATE: t.admin = v.booldata; break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
    }
    if (!has_protocol) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    const bool custom = t.protocol == PAI_TRAP_PROTOCOL_CUSTOM;
    if (custom && !t.ethertype) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    if (!custom && (t.ethertype || t.ip_protocol || t.l4_port)) return PAI_STATUS_INVALID_ATTR_VALUE;
    if (t.l4_port && t.ip_protocol != 6 && t.ip_protocol != 17) return PAI_STATUS_INVALID_ATTR_VALUE;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::create_trap(pai_object_id_t scope, std::uint32_t count, const pai_attribute_t* attrs,
                                 pai_object_id_t* oid) {
    if (scope != olt_oid_ && !pons_.count(scope) && !onus_.count(scope) && !gems_.count(scope))
        return PAI_STATUS_INVALID_OBJECT_ID;
    TrapObj t;
    if (auto rc = parse_trap(scope, count, attrs, t); rc != PAI_STATUS_SUCCESS) return rc;
    for (const auto& [_, other] : traps_)
        if (other.same_match(t)) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    t.oid = make_oid(PAI_OBJECT_TYPE_TRAP);
    t.tokens = t.rate_pps;
    t.refilled = Clock::now();
    traps_[t.oid] = t;
    *oid = t.oid;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::set_trap(TrapObj& t, const pai_attribute_t& a) {
    switch (a.id) {
    case PAI_TRAP_ATTR_ACTION:
        if (a.value.u32 > PAI_TRAP_ACTION_DROP) return PAI_STATUS_INVALID_ATTR_VALUE;
        t.action = static_cast<pai_trap_action_t>(a.value.u32);
        return PAI_STATUS_SUCCESS;
    case PAI_TRAP_ATTR_RATE_PPS:
        t.rate_pps = a.value.u32;
        t.tokens = std::min<double>(t.tokens, t.rate_pps);
        return PAI_STATUS_SUCCESS;
    case PAI_TRAP_ATTR_ADMIN_STATE: t.admin = a.value.booldata; return PAI_STATUS_SUCCESS;
    default:
        return a.id < PAI_ATTR_CUSTOM_RANGE_START ? PAI_STATUS_ATTR_NOT_SETTABLE : PAI_STATUS_INVALID_ATTRIBUTE;
    }
}

pai_status_t Driver::get_trap(const TrapObj& t, pai_attribute_t& a) const {
    auto& v = a.value;
    switch (a.id) {
    case PAI_TRAP_ATTR_SCOPE: v.oid = t.scope; break;
    case PAI_TRAP_ATTR_PROTOCOL: v.u32 = t.protocol; break;
    case PAI_TRAP_ATTR_MATCH_OUTER_VID: v.u16 = t.outer_vid; break;
    case PAI_TRAP_ATTR_MATCH_ETHERTYPE: v.u16 = t.ethertype; break;
    case PAI_TRAP_ATTR_MATCH_IP_PROTOCOL: v.u8 = t.ip_protocol; break;
    case PAI_TRAP_ATTR_MATCH_L4_PORT: v.u16 = t.l4_port; break;
    case PAI_TRAP_ATTR_ACTION: v.u32 = t.action; break;
    case PAI_TRAP_ATTR_RATE_PPS: v.u32 = t.rate_pps; break;
    case PAI_TRAP_ATTR_ADMIN_STATE: v.booldata = t.admin; break;
    default: return PAI_STATUS_INVALID_ATTRIBUTE;
    }
    return PAI_STATUS_SUCCESS;
}

bool Driver::trap_scoped(pai_object_id_t scope) const {
    return std::any_of(traps_.begin(), traps_.end(), [&](const auto& kv) { return kv.second.scope == scope; });
}

pai_status_t Driver::set_internal_tag(GemObj& g, std::uint16_t tag) {
    if (tag > kMaxVid) return PAI_STATUS_INVALID_ATTR_VALUE;
    const auto& pon = pons_.at(gem_pon(g));
    if (tag) {
        for (const auto& [_, oid] : pon.gem_ids)
            if (oid != g.oid && gems_.at(oid).internal_tag == tag) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    } else if (g.internal_tag) {
        // Without the tag its downstream flows compete on the PON port again (S-8.14).
        for (auto mine : g.flows) {
            const auto& f = flows_.at(mine);
            if (f.direction != PAI_FLOW_DIRECTION_DOWNSTREAM) continue;
            for (const auto& [_, oid] : pon.gem_ids) {
                const auto& other = gems_.at(oid);
                if (oid == g.oid || other.internal_tag) continue;
                for (auto theirs : other.flows)
                    if (flows_.at(theirs).same_classifier(f)) return PAI_STATUS_ITEM_ALREADY_EXISTS;
            }
        }
    }
    g.internal_tag = tag;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::packet_send(pai_object_id_t gem, const std::uint8_t* data, std::uint32_t len) {
    if (!data || len < 14) return PAI_STATUS_INVALID_PARAMETER;
    std::lock_guard lk(mu_);
    auto it = gems_.find(gem);
    if (it == gems_.end()) return PAI_STATUS_INVALID_OBJECT_ID;
    return send_down(it->second, data, len);
}

pai_status_t Driver::send_down(GemObj& g, const std::uint8_t* data, std::uint32_t len) {
    if (g.pon) {
        // Once onto the PON; every ONU sees it (S-8.29).
        auto& pon = pons_.at(g.pon);
        if (!pon.admin) return PAI_STATUS_UNINITIALIZED;
        const auto wire = wire_index(pon);
        json msg = {{"olt", cfg_.olt_id}, {"pon", wire},          {"onu", 0},
                    {"gem", g.gem_id},    {"multicast", true},     {"frame", to_hex(data, len)},
                    {"ts", now_rfc3339()}};
        tr_->send(topic::kPacketDs, cfg_.olt_id + "/" + std::to_string(wire), msg.dump());
    } else {
        auto& onu = onus_.at(tconts_.at(g.tcont).onu);
        if (onu.step != Step::Active) return PAI_STATUS_UNINITIALIZED;
        const auto wire = wire_index(pons_.at(onu.pon));
        json msg = {{"olt", cfg_.olt_id}, {"pon", wire},           {"onu", onu.id},
                    {"gem", g.gem_id},    {"frame", to_hex(data, len)}, {"ts", now_rfc3339()}};
        tr_->send(topic::kPacketDs, cfg_.olt_id + "/" + std::to_string(wire) + "/" + std::to_string(onu.id),
                  msg.dump());
    }
    ++g.ds_frames;
    g.ds_bytes += len;
    return PAI_STATUS_SUCCESS;
}

void Driver::on_packet(const std::string& text, Clock::time_point now) {
    json msg = json::parse(text, nullptr, false);
    auto r = routing_of(msg);
    if (!r || (!r->olt.empty() && r->olt != cfg_.olt_id)) return;
    auto* rx = rx_port(r->pon);
    if (!rx) return;
    PonObj* pon = rx;
    auto* onu = onu_rx(*rx, r->onu, pon);
    if (upstream_blocked(*pon) || !onu || onu->step != Step::Active) return;
    const auto gem_it = pon->gem_ids.find(msg.value<std::uint16_t>("gem", 0));
    if (gem_it == pon->gem_ids.end()) return;
    auto& gem = gems_.at(gem_it->second);
    if (gem.direction != PAI_GEM_DIRECTION_BIDIRECTIONAL || tconts_.at(gem.tcont).onu != onu->oid) return;
    std::vector<std::uint8_t> frame;
    Headers h;
    if (!from_hex(msg.value("frame", ""), frame) || !parse(frame, h)) return;
    onu->last_rx = now;
    ++gem.us_frames;

    // The most specific scope wins; within one, a trap on a VID beats one on any.
    auto rank = [&](const TrapObj& t) {
        const int scope = t.scope == gem.oid ? 3 : t.scope == onu->oid ? 2 : t.scope == pon->oid ? 1 : 0;
        return scope * 2 + (t.outer_vid != PAI_VLAN_ANY);
    };
    TrapObj* best = nullptr;
    for (auto& [_, t] : traps_) {
        if (!t.admin) continue;
        if (t.scope != gem.oid && t.scope != onu->oid && t.scope != pon->oid && t.scope != olt_oid_) continue;
        if (!matches(t, h)) continue;
        if (!best || rank(t) > rank(*best) || (rank(t) == rank(*best) && t.oid < best->oid)) best = &t;
    }
    if (!best) return to_switch(r->pon, gem, std::move(frame));
    if (best->action == PAI_TRAP_ACTION_DROP) {
        ++best->stats[PAI_TRAP_STAT_DROPS];
        return;
    }
    if (best->action == PAI_TRAP_ACTION_COPY) to_switch(r->pon, gem, frame);
    if (best->rate_pps) {
        const double elapsed = std::chrono::duration<double>(now - best->refilled).count();
        best->tokens = std::min<double>(best->rate_pps, best->tokens + elapsed * best->rate_pps);
        best->refilled = now;
        if (best->tokens < 1) {
            ++best->stats[PAI_TRAP_STAT_RATE_DROPS];
            return;
        }
        best->tokens -= 1;
    }
    ++best->stats[PAI_TRAP_STAT_PACKETS];
    pai_notification_t n{};
    n.type = PAI_NOTIFICATION_PACKET_RX;
    n.pon_port = pon->oid;
    n.object = gem.oid;
    n.data.packet_rx.onu = onu->oid;
    n.data.packet_rx.trap = best->oid;
    notify(n, std::string(frame.begin(), frame.end()));
}

}  // namespace vpai
