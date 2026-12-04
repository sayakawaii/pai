// SPDX-License-Identifier: Apache-2.0
#include <pai/hostpath/hostpath.h>

#include <vector>

namespace pai::hostpath {

namespace {

pai_attribute_t attr(pai_attr_id_t id) {
    pai_attribute_t a{};
    a.id = id;
    return a;
}

}  // namespace

bool PonBackend::lifts(Side side) const { return side == Side::Subscriber && pai_supports_host_path(h_); }

pai_status_t PonBackend::add(const Rule& rule, uint64_t* handle) {
    if (rule.side != Side::Subscriber) return PAI_STATUS_NOT_SUPPORTED;
    std::vector<pai_attribute_t> a;
    a.push_back(attr(PAI_TRAP_ATTR_PROTOCOL));
    a.back().value.u32 = static_cast<uint32_t>(rule.match.protocol);
    if (rule.match.outer_vid != PAI_VLAN_ANY) {
        a.push_back(attr(PAI_TRAP_ATTR_MATCH_OUTER_VID));
        a.back().value.u16 = rule.match.outer_vid;
    }
    if (rule.match.ethertype) {
        a.push_back(attr(PAI_TRAP_ATTR_MATCH_ETHERTYPE));
        a.back().value.u16 = *rule.match.ethertype;
    }
    if (rule.match.ip_protocol) {
        a.push_back(attr(PAI_TRAP_ATTR_MATCH_IP_PROTOCOL));
        a.back().value.u8 = *rule.match.ip_protocol;
    }
    if (rule.match.l4_port) {
        a.push_back(attr(PAI_TRAP_ATTR_MATCH_L4_PORT));
        a.back().value.u16 = *rule.match.l4_port;
    }
    a.push_back(attr(PAI_TRAP_ATTR_ACTION));
    a.back().value.u32 = static_cast<uint32_t>(rule.action);
    if (rule.rate_pps) {
        a.push_back(attr(PAI_TRAP_ATTR_RATE_PPS));
        a.back().value.u32 = *rule.rate_pps;
    }
    const pai_object_id_t scope = rule.scope ? rule.scope : pai_olt(h_);
    pai_object_id_t trap = PAI_NULL_OBJECT_ID;
    const auto rc =
        pai_create(h_, PAI_OBJECT_TYPE_TRAP, scope, static_cast<uint32_t>(a.size()), a.data(), &trap);
    if (rc == PAI_STATUS_SUCCESS) *handle = trap;
    return rc;
}

pai_status_t PonBackend::remove(uint64_t handle) { return pai_remove(h_, handle); }

pai_status_t PonBackend::send_to_subscriber(pai_object_id_t gem_port, std::span<const uint8_t> frame) {
    if (!pai_supports_host_path(h_)) return PAI_STATUS_NOT_SUPPORTED;
    return pai_packet_send(h_, gem_port, frame.data(), static_cast<uint32_t>(frame.size()));
}

uint16_t PonBackend::gem_id(pai_object_id_t gem_port) {
    {
        std::lock_guard lk(m_);
        if (auto it = gem_ids_.find(gem_port); it != gem_ids_.end()) return it->second;
    }
    auto a = attr(PAI_GEM_PORT_ATTR_GEM_ID);
    if (pai_get(h_, gem_port, 1, &a) != PAI_STATUS_SUCCESS) return 0;
    std::lock_guard lk(m_);
    gem_ids_[gem_port] = a.value.u16;
    return a.value.u16;
}

bool PonBackend::handle(const pai_notification_t& ev) {
    if (ev.type != PAI_NOTIFICATION_PACKET_RX) return false;
    const auto& rx = ev.data.packet_rx;
    Lifted l;
    l.handle = rx.trap;
    l.side = Side::Subscriber;
    l.frame.assign(rx.data, rx.data + rx.length);
    l.pon_port = ev.pon_port;
    l.onu = rx.onu;
    l.gem_port = ev.object;
    l.gem_id = gem_id(ev.object);
    lifted(std::move(l));
    return true;
}

}  // namespace pai::hostpath
