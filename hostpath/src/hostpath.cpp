// SPDX-License-Identifier: Apache-2.0
#include <pai/hostpath/hostpath.h>

#include <algorithm>

namespace pai::hostpath {

uint16_t outer_vid(std::span<const uint8_t> frame) {
    if (frame.size() < 18) return PAI_VLAN_UNTAGGED;
    const uint16_t tpid = static_cast<uint16_t>(frame[12] << 8 | frame[13]);
    if (tpid != 0x8100 && tpid != 0x88A8 && tpid != 0x9100) return PAI_VLAN_UNTAGGED;
    return static_cast<uint16_t>((frame[14] << 8 | frame[15]) & 0x0FFF);
}

namespace {

struct Headers {
    uint16_t outer_vid = PAI_VLAN_UNTAGGED;
    uint16_t ethertype = 0;
    int ip_protocol = -1;  // IPv4 protocol / IPv6 next header after hop-by-hop options
    int src_port = -1;
    int dst_port = -1;
    int icmp6_type = -1;
};

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }

bool is_tpid(uint16_t t) { return t == 0x8100 || t == 0x88A8 || t == 0x9100; }

bool parse(std::span<const uint8_t> f, Headers& h) {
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
        if (ihl >= 20 && (be16(&f[off + 6]) & 0x1FFF) == 0) l4 = off + ihl;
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

}  // namespace

bool matches(const Match& m, std::span<const uint8_t> frame) {
    Headers h;
    if (!parse(frame, h)) return false;
    if (m.outer_vid != PAI_VLAN_ANY && m.outer_vid != h.outer_vid) return false;
    switch (m.protocol) {
    case Protocol::Eapol: return h.ethertype == 0x888E;
    case Protocol::Dhcpv4: return h.ethertype == 0x0800 && h.ip_protocol == 17 && port_is(h, 67, 68);
    case Protocol::Dhcpv6: return h.ethertype == 0x86DD && h.ip_protocol == 17 && port_is(h, 546, 547);
    case Protocol::Igmp: return h.ethertype == 0x0800 && h.ip_protocol == 2;
    case Protocol::Mld:
        return h.icmp6_type == 130 || h.icmp6_type == 131 || h.icmp6_type == 132 || h.icmp6_type == 143;
    case Protocol::PppoeDiscovery: return h.ethertype == 0x8863;
    case Protocol::Arp: return h.ethertype == 0x0806;
    case Protocol::Nd: return h.icmp6_type >= 133 && h.icmp6_type <= 137;
    case Protocol::Cfm: return h.ethertype == 0x8902;
    case Protocol::Custom:
        return m.ethertype && h.ethertype == *m.ethertype &&
               (!m.ip_protocol || !*m.ip_protocol || h.ip_protocol == *m.ip_protocol) &&
               (!m.l4_port || h.src_port == *m.l4_port || h.dst_port == *m.l4_port);
    }
    return false;
}

HostPath::HostPath(std::vector<Backend*> backends) : backends_(std::move(backends)) {
    for (auto* b : backends_) b->set_sink([this, b](Lifted&& l) { deliver(b, std::move(l)); });
}

HostPath::~HostPath() {
    for (auto* b : backends_) b->set_sink(nullptr);
}

void HostPath::on_packet(std::function<void(const Packet&)> callback) {
    std::lock_guard lk(m_);
    callback_ = std::move(callback);
}

std::optional<InSwitch> HostPath::in_switch(const Rule& r) const {
    if (r.side != Side::Subscriber || !r.scope) return std::nullopt;
    const UniBinding* first = nullptr;
    const UniBinding* exact = nullptr;
    const UniBinding* wide = nullptr;
    for (const auto& b : bindings_) {
        if (b.gem_port != r.scope) continue;
        if (!first) first = &b;
        if (b.vid == r.match.outer_vid) exact = &b;
        if (b.vid == PAI_VLAN_ANY) wide = &b;
    }
    if (!first) return std::nullopt;
    const UniBinding* b = exact ? exact : wide;
    const uint16_t line = b && b->line_vid != PAI_VLAN_ANY ? b->line_vid : r.match.outer_vid;
    InSwitch s{.pon_port = first->pon_port};
    if (first->internal_tag) {
        s.outer_vid = first->internal_tag;
        s.inner_vid = line;
        return s;
    }
    if (line > 4094) return std::nullopt;
    const auto* owner = by_line(first->pon_port, line);
    if (!owner || owner->gem_port != r.scope) return std::nullopt;
    s.outer_vid = line;
    return s;
}

pai_status_t HostPath::place(Rule rule, Installed& in) {
    rule.in_switch = in_switch(rule);
    pai_status_t rc = PAI_STATUS_NOT_SUPPORTED;
    for (auto* b : backends_) {
        if (!b->lifts(rule.side)) continue;
        uint64_t handle = 0;
        rc = b->add(rule, &handle);
        if (rc == PAI_STATUS_NOT_SUPPORTED) continue;
        if (rc != PAI_STATUS_SUCCESS) return rc;
        in = {b, handle, std::move(rule)};
        return PAI_STATUS_SUCCESS;
    }
    return rc;
}

pai_status_t HostPath::add_locked(const Rule& rule, RuleId* id) {
    Installed in{};
    if (auto rc = place(rule, in); rc != PAI_STATUS_SUCCESS) return rc;
    *id = next_++;
    rules_[*id] = std::move(in);
    return PAI_STATUS_SUCCESS;
}

void HostPath::replace_gem_rules(pai_object_id_t gem_port) {
    for (auto& [id, in] : rules_) {
        if (in.rule.side != Side::Subscriber || in.rule.scope != gem_port) continue;
        if (in.backend && (!in.backend->lifts_in_switch() || in_switch(in.rule) == in.rule.in_switch)) continue;
        if (in.backend) in.backend->remove(in.handle);
        Installed fresh{};
        if (place(in.rule, fresh) == PAI_STATUS_SUCCESS) {
            in = std::move(fresh);
        } else {
            in.backend = nullptr;
            ++counters_.unplaced;
        }
    }
}

pai_status_t HostPath::add(const Rule& rule, RuleId* id) {
    if (!id) return PAI_STATUS_INVALID_PARAMETER;
    std::lock_guard lk(m_);
    return add_locked(rule, id);
}

pai_status_t HostPath::add(std::span<const Rule> rules, std::vector<RuleId>* ids) {
    if (!ids) return PAI_STATUS_INVALID_PARAMETER;
    std::lock_guard lk(m_);
    std::vector<RuleId> added;
    for (const auto& r : rules) {
        RuleId id = 0;
        if (auto rc = add_locked(r, &id); rc != PAI_STATUS_SUCCESS) {
            for (auto it = added.rbegin(); it != added.rend(); ++it) {
                auto& in = rules_.at(*it);
                if (in.backend) in.backend->remove(in.handle);
                rules_.erase(*it);
            }
            return rc;
        }
        added.push_back(id);
    }
    *ids = std::move(added);
    return PAI_STATUS_SUCCESS;
}

pai_status_t HostPath::remove(RuleId id) {
    std::lock_guard lk(m_);
    auto it = rules_.find(id);
    if (it == rules_.end()) return PAI_STATUS_ITEM_NOT_FOUND;
    if (it->second.backend)
        if (auto rc = it->second.backend->remove(it->second.handle); rc != PAI_STATUS_SUCCESS) return rc;
    rules_.erase(it);
    return PAI_STATUS_SUCCESS;
}

pai_status_t HostPath::bind_uni(const UniBinding& b) {
    if (!b.gem_port || !b.onu || !b.pon_port) return PAI_STATUS_INVALID_PARAMETER;
    if (b.internal_tag > 4094) return PAI_STATUS_INVALID_ATTR_VALUE;
    std::lock_guard lk(m_);
    for (auto& x : bindings_) {
        if (x.gem_port == b.gem_port && x.vid == b.vid) return PAI_STATUS_ITEM_ALREADY_EXISTS;
        if (b.internal_tag && x.pon_port == b.pon_port && x.internal_tag == b.internal_tag &&
            x.gem_port != b.gem_port)
            return PAI_STATUS_ITEM_ALREADY_EXISTS;
    }
    bindings_.push_back(b);
    replace_gem_rules(b.gem_port);
    return PAI_STATUS_SUCCESS;
}

void HostPath::unbind_uni(pai_object_id_t gem_port, uint16_t vid) {
    std::lock_guard lk(m_);
    std::erase_if(bindings_, [&](const UniBinding& b) { return b.gem_port == gem_port && b.vid == vid; });
    replace_gem_rules(gem_port);
}

void HostPath::unbind_gem_port(pai_object_id_t gem_port) {
    std::lock_guard lk(m_);
    std::erase_if(bindings_, [&](const UniBinding& b) { return b.gem_port == gem_port; });
}

namespace {

void set_vid(std::vector<uint8_t>& f, uint16_t vid) {
    f[14] = static_cast<uint8_t>((f[14] & 0xF0) | (vid >> 8));
    f[15] = static_cast<uint8_t>(vid);
}

}  // namespace

// A frame as it crossed the switch back to how it was on the PON: the line
// VID popped or translated back to the subscriber VID.
const UniBinding* HostPath::from_line(pai_object_id_t gem_port, std::vector<uint8_t>& frame) const {
    const uint16_t outer = outer_vid(frame);
    if (outer > 4094) return nullptr;
    for (const auto& b : bindings_) {
        if (b.gem_port != gem_port || b.line_vid != outer || b.vid == outer || b.vid == PAI_VLAN_ANY) continue;
        if (b.line_push)
            frame.erase(frame.begin() + 12, frame.begin() + 16);
        else if (b.vid <= 4094)
            set_vid(frame, b.vid);
        else
            continue;
        return &b;
    }
    return nullptr;
}

const UniBinding* HostPath::by_gem(pai_object_id_t gem_port, uint16_t vid) const {
    const UniBinding* any = nullptr;
    for (const auto& b : bindings_) {
        if (b.gem_port != gem_port) continue;
        if (b.vid == vid) return &b;
        if (b.vid == PAI_VLAN_ANY) any = &b;
    }
    return any;
}

// The internal tag names one GEM port; a line VID only when no other GEM
// port on the PON port shares it.
const UniBinding* HostPath::by_line(pai_object_id_t pon_port, uint16_t vid) const {
    const UniBinding* found = nullptr;
    for (const auto& b : bindings_) {
        if (b.pon_port != pon_port) continue;
        if (b.internal_tag && b.internal_tag == vid) return &b;
        if (b.line_vid == vid && b.line_vid != PAI_VLAN_ANY) {
            if (found && found->gem_port != b.gem_port) return nullptr;
            found = &b;
        }
    }
    return found;
}

void HostPath::deliver(Backend* from, Lifted&& l) {
    std::function<void(const Packet&)> cb;
    Packet p;
    {
        std::lock_guard lk(m_);
        auto it = std::find_if(rules_.begin(), rules_.end(), [&](const auto& kv) {
            return kv.second.backend == from && kv.second.handle == l.handle;
        });
        if (it == rules_.end()) {
            ++counters_.unresolved;
            return;
        }
        p.side = l.side;
        p.rule = it->first;
        if (l.side == Side::Uplink) {
            p.uplink_port = l.uplink_port;
        } else {
            auto& s = p.subscriber;
            if (l.gem_port) {
                s = {l.pon_port, l.onu, l.gem_port, l.gem_id, std::nullopt};
                if (const auto* b = by_gem(l.gem_port, outer_vid(l.frame))) s.uni = b->uni;
            } else if (const auto* b = by_line(l.pon_port, l.line_vid)) {
                s = {b->pon_port, b->onu, b->gem_port, b->gem_id, b->uni};
                // The internal tag is the PON MAC's, not part of the frame.
                if (b->internal_tag && b->internal_tag == l.line_vid && outer_vid(l.frame) == l.line_vid)
                    l.frame.erase(l.frame.begin() + 12, l.frame.begin() + 16);
                if (const auto* lb = from_line(b->gem_port, l.frame)) s.uni = lb->uni;
            } else {
                ++counters_.unresolved;
                return;
            }
        }
        p.outer_vid = outer_vid(l.frame);
        p.frame = std::move(l.frame);
        ++counters_.delivered;
        cb = callback_;
    }
    if (cb) cb(p);
}

pai_status_t HostPath::send_to_subscriber(pai_object_id_t gem_port, std::span<const uint8_t> frame) {
    if (frame.size() < 14) return PAI_STATUS_INVALID_PARAMETER;
    Downstream to;
    to.gem_port = gem_port;
    {
        std::lock_guard lk(m_);
        const uint16_t vid = outer_vid(frame);
        const UniBinding *exact = nullptr, *wide = nullptr;
        for (const auto& b : bindings_) {
            if (b.gem_port != gem_port) continue;
            to.pon_port = b.pon_port;
            to.internal_tag = b.internal_tag;
            if (b.vid == vid) exact = &b;
            if (b.vid == PAI_VLAN_ANY) wide = &b;
        }
        if (const auto* b = exact ? exact : wide) {
            to.line_vid = b->line_vid;
            to.line_push = b->line_push;
        }
    }
    pai_status_t rc = PAI_STATUS_NOT_SUPPORTED;
    for (auto* b : backends_) {
        if (!b->lifts(Side::Subscriber)) continue;
        rc = b->send_to_subscriber(to, frame);
        if (rc != PAI_STATUS_NOT_SUPPORTED) return rc;
    }
    return rc;
}

pai_status_t HostPath::send_to_subscriber(pai_object_id_t onu, uint32_t uni, uint16_t vid,
                                          std::span<const uint8_t> frame) {
    pai_object_id_t gem = PAI_NULL_OBJECT_ID;
    {
        std::lock_guard lk(m_);
        for (const auto& b : bindings_) {
            if (b.onu != onu || b.uni != uni) continue;
            if (b.vid == vid || vid == PAI_VLAN_ANY) {
                gem = b.gem_port;
                break;
            }
            if (b.vid == PAI_VLAN_ANY && !gem) gem = b.gem_port;
        }
    }
    if (!gem) return PAI_STATUS_ITEM_NOT_FOUND;
    return send_to_subscriber(gem, frame);
}

pai_status_t HostPath::send_to_uplink(uint32_t port, std::span<const uint8_t> frame) {
    if (frame.size() < 14) return PAI_STATUS_INVALID_PARAMETER;
    pai_status_t rc = PAI_STATUS_NOT_SUPPORTED;
    for (auto* b : backends_) {
        if (!b->lifts(Side::Uplink)) continue;
        rc = b->send_to_uplink(port, frame);
        if (rc != PAI_STATUS_NOT_SUPPORTED) return rc;
    }
    return rc;
}

Counters HostPath::counters() const {
    std::lock_guard lk(m_);
    return counters_;
}

}  // namespace pai::hostpath
