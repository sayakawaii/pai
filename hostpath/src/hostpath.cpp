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

pai_status_t HostPath::add_locked(const Rule& rule, RuleId* id) {
    pai_status_t rc = PAI_STATUS_NOT_SUPPORTED;
    for (auto* b : backends_) {
        if (!b->lifts(rule.side)) continue;
        uint64_t handle = 0;
        rc = b->add(rule, &handle);
        if (rc == PAI_STATUS_NOT_SUPPORTED) continue;
        if (rc != PAI_STATUS_SUCCESS) return rc;
        *id = next_++;
        rules_[*id] = {b, handle};
        return PAI_STATUS_SUCCESS;
    }
    return rc;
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
                in.backend->remove(in.handle);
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
    return PAI_STATUS_SUCCESS;
}

void HostPath::unbind_gem_port(pai_object_id_t gem_port) {
    std::lock_guard lk(m_);
    std::erase_if(bindings_, [&](const UniBinding& b) { return b.gem_port == gem_port; });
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
        p.outer_vid = outer_vid(l.frame);
        if (l.side == Side::Uplink) {
            p.uplink_port = l.uplink_port;
        } else {
            auto& s = p.subscriber;
            if (l.gem_port) {
                s = {l.pon_port, l.onu, l.gem_port, l.gem_id, std::nullopt};
                if (const auto* b = by_gem(l.gem_port, p.outer_vid)) s.uni = b->uni;
            } else if (const auto* b = by_line(l.pon_port, l.line_vid)) {
                s = {b->pon_port, b->onu, b->gem_port, b->gem_id, b->uni};
            } else {
                ++counters_.unresolved;
                return;
            }
        }
        p.frame = std::move(l.frame);
        ++counters_.delivered;
        cb = callback_;
    }
    if (cb) cb(p);
}

pai_status_t HostPath::send_to_subscriber(pai_object_id_t gem_port, std::span<const uint8_t> frame) {
    if (frame.size() < 14) return PAI_STATUS_INVALID_PARAMETER;
    pai_status_t rc = PAI_STATUS_NOT_SUPPORTED;
    for (auto* b : backends_) {
        if (!b->lifts(Side::Subscriber)) continue;
        rc = b->send_to_subscriber(gem_port, frame);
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
