// SPDX-License-Identifier: Apache-2.0
#include <pai/hostpath/sai.h>

#include "sai_util.h"

#include <arpa/inet.h>

namespace pai::hostpath {

using detail::attr;
using detail::query;
using detail::to_pai;

SaiMulticast::SaiMulticast(SaiSwitch& sw) : sw_(sw) {}

SaiMulticast::~SaiMulticast() {
    std::lock_guard lk(m_);
    clear();
}

pai_status_t SaiMulticast::bridge_port(uint64_t port, uint64_t* out) {
    if (auto it = bridge_ports_.find(port); it != bridge_ports_.end()) {
        *out = it->second;
        return PAI_STATUS_SUCCESS;
    }
    auto* sw = query<sai_switch_api_t>(sw_, SAI_API_SWITCH);
    auto* br = query<sai_bridge_api_t>(sw_, SAI_API_BRIDGE);
    if (!sw || !br) return PAI_STATUS_NOT_SUPPORTED;
    // The port's bridge port in the default .1Q bridge, or a new one there.
    auto b = attr(SAI_SWITCH_ATTR_DEFAULT_1Q_BRIDGE_ID);
    if (auto rc = sw->get_switch_attribute(sw_.id(), 1, &b); rc != SAI_STATUS_SUCCESS) return to_pai(rc);
    std::vector<sai_object_id_t> list(1024);
    auto l = attr(SAI_BRIDGE_ATTR_PORT_LIST);
    l.value.objlist = {static_cast<uint32_t>(list.size()), list.data()};
    if (br->get_bridge_attribute(b.value.oid, 1, &l) == SAI_STATUS_SUCCESS) {
        list.resize(l.value.objlist.count);
        for (auto bp : list) {
            sai_attribute_t a[2] = {attr(SAI_BRIDGE_PORT_ATTR_TYPE), attr(SAI_BRIDGE_PORT_ATTR_PORT_ID)};
            if (br->get_bridge_port_attribute(bp, 2, a) != SAI_STATUS_SUCCESS) continue;
            if (a[0].value.s32 == SAI_BRIDGE_PORT_TYPE_PORT && a[1].value.oid == port) {
                bridge_ports_[port] = *out = bp;
                return PAI_STATUS_SUCCESS;
            }
        }
    }
    sai_attribute_t a[3] = {attr(SAI_BRIDGE_PORT_ATTR_TYPE), attr(SAI_BRIDGE_PORT_ATTR_PORT_ID),
                            attr(SAI_BRIDGE_PORT_ATTR_ADMIN_STATE)};
    a[0].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
    a[1].value.oid = port;
    a[2].value.booldata = true;
    sai_object_id_t bp = SAI_NULL_OBJECT_ID;
    if (auto rc = br->create_bridge_port(&bp, sw_.id(), 3, a); rc != SAI_STATUS_SUCCESS) return to_pai(rc);
    bridge_ports_[port] = *out = bp;
    own_bridge_ports_.insert(bp);
    return PAI_STATUS_SUCCESS;
}

pai_status_t SaiMulticast::entry(const Installed& in, bool create) {
    auto* api = query<sai_l2mc_api_t>(sw_, SAI_API_L2MC);
    if (!api) return PAI_STATUS_NOT_SUPPORTED;
    sai_l2mc_entry_t e{};
    e.switch_id = sw_.id();
    e.bv_id = vlans_.at(in.group.vid).oid;
    e.type = SAI_L2MC_ENTRY_TYPE_XG;
    e.destination.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
    e.destination.addr.ip4 = htonl(in.group.address);
    e.source.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
    if (!create) return to_pai(api->remove_l2mc_entry(&e));
    sai_attribute_t a[2] = {attr(SAI_L2MC_ENTRY_ATTR_PACKET_ACTION), attr(SAI_L2MC_ENTRY_ATTR_OUTPUT_GROUP_ID)};
    a[0].value.s32 = SAI_PACKET_ACTION_FORWARD;
    a[1].value.oid = in.oid;
    return to_pai(api->create_l2mc_entry(&e, 2, a));
}

void SaiMulticast::flush(uint64_t vlan, uint64_t bridge_port) {
    auto* api = query<sai_fdb_api_t>(sw_, SAI_API_FDB);
    if (!api || !api->flush_fdb_entries) return;
    sai_attribute_t a[3] = {attr(SAI_FDB_FLUSH_ATTR_BV_ID), attr(SAI_FDB_FLUSH_ATTR_ENTRY_TYPE),
                            attr(SAI_FDB_FLUSH_ATTR_BRIDGE_PORT_ID)};
    a[0].value.oid = vlan;
    a[1].value.s32 = SAI_FDB_FLUSH_ENTRY_TYPE_DYNAMIC;
    a[2].value.oid = bridge_port;
    api->flush_fdb_entries(sw_.id(), bridge_port ? 3 : 2, a);
}

pai_status_t SaiMulticast::remove_vlan_member(uint64_t vlan, uint64_t port, uint64_t member) {
    auto* api = query<sai_vlan_api_t>(sw_, SAI_API_VLAN);
    if (!api) return PAI_STATUS_NOT_SUPPORTED;
    if (auto bp = bridge_ports_.find(port); bp != bridge_ports_.end()) flush(vlan, bp->second);
    return to_pai(api->remove_vlan_member(member));
}

pai_status_t SaiMulticast::remove_group(Installed& in) {
    auto* api = query<sai_l2mc_group_api_t>(sw_, SAI_API_L2MC_GROUP);
    if (!api) return PAI_STATUS_NOT_SUPPORTED;
    if (in.entry) {
        if (auto rc = entry(in, false); rc != PAI_STATUS_SUCCESS) return rc;
        in.entry = false;
    }
    for (auto it = in.members.begin(); it != in.members.end(); it = in.members.erase(it))
        if (auto rc = api->remove_l2mc_group_member(it->second); rc != SAI_STATUS_SUCCESS) return to_pai(rc);
    if (in.oid) {
        if (auto rc = api->remove_l2mc_group(in.oid); rc != SAI_STATUS_SUCCESS) return to_pai(rc);
        in.oid = 0;
    }
    return PAI_STATUS_SUCCESS;
}

pai_status_t SaiMulticast::sync(const std::vector<Group>& want) {
    std::lock_guard lk(m_);
    auto* vlan_api = query<sai_vlan_api_t>(sw_, SAI_API_VLAN);
    auto* group_api = query<sai_l2mc_group_api_t>(sw_, SAI_API_L2MC_GROUP);
    if (!vlan_api || !group_api || !query<sai_l2mc_api_t>(sw_, SAI_API_L2MC)) return PAI_STATUS_NOT_SUPPORTED;

    std::map<Key, Group> w;
    std::map<uint16_t, std::set<uint64_t>> vlan_ports;
    for (const auto& g : want) {
        if (g.vid == 0 || g.vid > 4094 || (g.address >> 28) != 0xE) return PAI_STATUS_INVALID_PARAMETER;
        if (!w.emplace(Key{g.vid, g.address}, g).second) return PAI_STATUS_INVALID_PARAMETER;
        auto& ports = vlan_ports[g.vid];
        ports.insert(g.uplinks.begin(), g.uplinks.end());
        ports.insert(g.outputs.begin(), g.outputs.end());
    }

    // Groups and outputs no longer wanted.
    for (auto it = groups_.begin(); it != groups_.end();) {
        auto& in = it->second;
        auto wi = w.find(it->first);
        if (wi == w.end()) {
            if (auto rc = remove_group(in); rc != PAI_STATUS_SUCCESS) return rc;
            it = groups_.erase(it);
            continue;
        }
        for (auto m = in.members.begin(); m != in.members.end();) {
            if (wi->second.outputs.contains(m->first)) {
                ++m;
                continue;
            }
            if (auto rc = group_api->remove_l2mc_group_member(m->second); rc != SAI_STATUS_SUCCESS) return to_pai(rc);
            in.group.outputs.erase(m->first);
            m = in.members.erase(m);
        }
        ++it;
    }
    // VLAN members and VLANs no longer wanted.
    for (auto it = vlans_.begin(); it != vlans_.end();) {
        auto& v = it->second;
        const auto vp = vlan_ports.find(it->first);
        for (auto m = v.members.begin(); m != v.members.end();) {
            if (vp != vlan_ports.end() && vp->second.contains(m->first)) {
                ++m;
                continue;
            }
            if (auto rc = remove_vlan_member(v.oid, m->first, m->second); rc != PAI_STATUS_SUCCESS) return rc;
            m = v.members.erase(m);
        }
        if (vp != vlan_ports.end()) {
            ++it;
            continue;
        }
        flush(v.oid, 0);
        if (auto rc = vlan_api->remove_vlan(v.oid); rc != SAI_STATUS_SUCCESS) return to_pai(rc);
        it = vlans_.erase(it);
    }

    // New VLANs and members: tagged, (*,G) lookup, unknown groups dropped.
    for (const auto& [vid, ports] : vlan_ports) {
        auto& v = vlans_[vid];
        if (!v.oid) {
            sai_attribute_t a[3] = {attr(SAI_VLAN_ATTR_VLAN_ID), attr(SAI_VLAN_ATTR_IPV4_MCAST_LOOKUP_KEY_TYPE),
                                    attr(SAI_VLAN_ATTR_UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE)};
            a[0].value.u16 = vid;
            a[1].value.s32 = SAI_VLAN_MCAST_LOOKUP_KEY_TYPE_XG;
            a[2].value.s32 = SAI_VLAN_FLOOD_CONTROL_TYPE_NONE;
            sai_object_id_t oid = SAI_NULL_OBJECT_ID;
            if (auto rc = vlan_api->create_vlan(&oid, sw_.id(), 3, a); rc != SAI_STATUS_SUCCESS) {
                vlans_.erase(vid);
                return to_pai(rc);
            }
            v.oid = oid;
        }
        for (auto port : ports) {
            if (v.members.contains(port)) continue;
            uint64_t bp = 0;
            if (auto rc = bridge_port(port, &bp); rc != PAI_STATUS_SUCCESS) return rc;
            sai_attribute_t a[3] = {attr(SAI_VLAN_MEMBER_ATTR_VLAN_ID), attr(SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID),
                                    attr(SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE)};
            a[0].value.oid = v.oid;
            a[1].value.oid = bp;
            a[2].value.s32 = SAI_VLAN_TAGGING_MODE_TAGGED;
            sai_object_id_t oid = SAI_NULL_OBJECT_ID;
            if (auto rc = vlan_api->create_vlan_member(&oid, sw_.id(), 3, a); rc != SAI_STATUS_SUCCESS)
                return to_pai(rc);
            v.members[port] = oid;
        }
    }

    // New groups, outputs and entries.
    for (const auto& [key, g] : w) {
        auto& in = groups_[key];
        in.group.vid = g.vid;
        in.group.address = g.address;
        in.group.uplinks = g.uplinks;
        if (!in.oid) {
            sai_object_id_t oid = SAI_NULL_OBJECT_ID;
            if (auto rc = group_api->create_l2mc_group(&oid, sw_.id(), 0, nullptr); rc != SAI_STATUS_SUCCESS) {
                groups_.erase(key);
                return to_pai(rc);
            }
            in.oid = oid;
        }
        for (auto port : g.outputs) {
            if (in.members.contains(port)) continue;
            uint64_t bp = 0;
            if (auto rc = bridge_port(port, &bp); rc != PAI_STATUS_SUCCESS) return rc;
            sai_attribute_t a[2] = {attr(SAI_L2MC_GROUP_MEMBER_ATTR_L2MC_GROUP_ID),
                                    attr(SAI_L2MC_GROUP_MEMBER_ATTR_L2MC_OUTPUT_ID)};
            a[0].value.oid = in.oid;
            a[1].value.oid = bp;
            sai_object_id_t oid = SAI_NULL_OBJECT_ID;
            if (auto rc = group_api->create_l2mc_group_member(&oid, sw_.id(), 2, a); rc != SAI_STATUS_SUCCESS)
                return to_pai(rc);
            in.members[port] = oid;
            in.group.outputs.insert(port);
        }
        if (!in.entry) {
            if (auto rc = entry(in, true); rc != PAI_STATUS_SUCCESS) return rc;
            in.entry = true;
        }
    }
    return PAI_STATUS_SUCCESS;
}

std::vector<SaiMulticast::Group> SaiMulticast::groups() const {
    std::lock_guard lk(m_);
    std::vector<Group> out;
    for (const auto& [_, in] : groups_) out.push_back(in.group);
    return out;
}

uint64_t SaiMulticast::vlan(uint16_t vid) const {
    std::lock_guard lk(m_);
    auto it = vlans_.find(vid);
    return it == vlans_.end() ? 0 : it->second.oid;
}

uint64_t SaiMulticast::l2mc_group(uint16_t vid, uint32_t address) const {
    std::lock_guard lk(m_);
    auto it = groups_.find({vid, address});
    return it == groups_.end() ? 0 : it->second.oid;
}

std::vector<uint64_t> SaiMulticast::l2mc_members(uint16_t vid, uint32_t address) const {
    std::lock_guard lk(m_);
    std::vector<uint64_t> out;
    if (auto it = groups_.find({vid, address}); it != groups_.end())
        for (const auto& [_, m] : it->second.members) out.push_back(m);
    return out;
}

void SaiMulticast::clear() {
    for (auto& [_, in] : groups_) remove_group(in);
    groups_.clear();
    if (auto* api = query<sai_vlan_api_t>(sw_, SAI_API_VLAN)) {
        for (auto& [_, v] : vlans_) {
            for (const auto& [port, m] : v.members) remove_vlan_member(v.oid, port, m);
            flush(v.oid, 0);
            api->remove_vlan(v.oid);
        }
    }
    vlans_.clear();
    if (auto* api = query<sai_bridge_api_t>(sw_, SAI_API_BRIDGE))
        for (auto bp : own_bridge_ports_) api->remove_bridge_port(bp);
    own_bridge_ports_.clear();
    bridge_ports_.clear();
}

}  // namespace pai::hostpath
