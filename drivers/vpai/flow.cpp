// SPDX-License-Identifier: Apache-2.0
// Flows: IEEE 802.1Q classifiers and outer-tag operations bound to GEM ports,
// plus the GEM port's SAI bridge port binding.
//
// Flows move frames only between GEM ports and a PON port's netdev towards
// the switch, when one is configured (switchport.cpp); otherwise they are
// validated and kept. Validation is what a real OLT's classifier tables would enforce:
// value ranges, actions that make sense for the match, the GEM port being
// able to carry the direction, and no two flows claiming the same frames.
#include <algorithm>

#include "driver.h"
#include "util.h"

namespace vpai {
namespace {

constexpr std::uint16_t kMaxVid = 4094;

bool vid_ok(std::uint16_t v, bool untagged_ok) {
    return v <= kMaxVid || v == PAI_VLAN_ANY || (untagged_ok && v == PAI_VLAN_UNTAGGED);
}

bool pcp_ok(std::uint8_t p) { return p <= 7 || p == PAI_PCP_ANY; }

}  // namespace

pai_status_t Driver::parse_flow(std::uint32_t count, const pai_attribute_t* attrs, FlowObj& f) const {
    bool has_direction = false, has_action_vid = false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& a = attrs[i];
        const auto& v = a.value;
        switch (a.id) {
        case PAI_FLOW_ATTR_DIRECTION:
            if (v.u32 > PAI_FLOW_DIRECTION_DOWNSTREAM) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.direction = static_cast<pai_flow_direction_t>(v.u32);
            has_direction = true;
            break;
        case PAI_FLOW_ATTR_MATCH_OUTER_VID:
            if (!vid_ok(v.u16, true)) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.outer_vid = v.u16;
            break;
        case PAI_FLOW_ATTR_MATCH_INNER_VID:
            if (!vid_ok(v.u16, false)) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.inner_vid = v.u16;
            break;
        case PAI_FLOW_ATTR_MATCH_OUTER_PCP:
            if (!pcp_ok(v.u8)) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.outer_pcp = v.u8;
            break;
        case PAI_FLOW_ATTR_MATCH_ETHERTYPE:
            // Values below 0x0600 are 802.3 lengths, not EtherTypes.
            if (v.u16 != 0 && v.u16 < 0x0600) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.ethertype = v.u16;
            break;
        case PAI_FLOW_ATTR_VLAN_ACTION:
            if (v.u32 > PAI_FLOW_VLAN_ACTION_TRANSLATE) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.action = static_cast<pai_flow_vlan_action_t>(v.u32);
            break;
        case PAI_FLOW_ATTR_ACTION_VID:
            if (v.u16 > kMaxVid) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.action_vid = v.u16;
            has_action_vid = true;
            break;
        case PAI_FLOW_ATTR_ACTION_PCP:
            if (!pcp_ok(v.u8)) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.action_pcp = v.u8;
            break;
        case PAI_FLOW_ATTR_PRIORITY: f.priority = v.u32; break;
        case PAI_FLOW_ATTR_ADMIN_STATE: f.admin = v.booldata; break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
    }
    if (!has_direction) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    const bool untagged = f.outer_vid == PAI_VLAN_UNTAGGED;
    if (untagged && (f.inner_vid != PAI_VLAN_ANY || f.outer_pcp != PAI_PCP_ANY)) return PAI_STATUS_INVALID_ATTR_VALUE;
    switch (f.action) {
    case PAI_FLOW_VLAN_ACTION_NONE:
    case PAI_FLOW_VLAN_ACTION_POP:
        if (has_action_vid || f.action_pcp != PAI_PCP_ANY) return PAI_STATUS_INVALID_ATTR_VALUE;
        if (f.action == PAI_FLOW_VLAN_ACTION_POP && untagged) return PAI_STATUS_INVALID_ATTR_VALUE;
        break;
    case PAI_FLOW_VLAN_ACTION_PUSH:
        if (!has_action_vid) return PAI_STATUS_MANDATORY_ATTR_MISSING;
        break;
    case PAI_FLOW_VLAN_ACTION_TRANSLATE:
        if (!has_action_vid) return PAI_STATUS_MANDATORY_ATTR_MISSING;
        if (untagged) return PAI_STATUS_INVALID_ATTR_VALUE;
        break;
    }
    return PAI_STATUS_SUCCESS;
}

const FlowObj* Driver::flow_conflict(const GemObj& gem, const FlowObj& f) const {
    const auto& onu = onus_.at(tconts_.at(gem.tcont).onu);
    const auto check = [&](const GemObj& g) -> const FlowObj* {
        for (auto oid : g.flows)
            if (const auto& other = flows_.at(oid); other.same_classifier(f)) return &other;
        return nullptr;
    };
    if (f.direction == PAI_FLOW_DIRECTION_UPSTREAM) {
        for (auto t : onu.tconts)
            for (auto g : tconts_.at(t).gems)
                if (const auto* c = check(gems_.at(g))) return c;
        return nullptr;
    }
    // The internal tag selects its GEM port before any classifier (S-8.14).
    if (gem.internal_tag) return check(gem);
    for (const auto& [_, g] : pons_.at(onu.pon).gem_ids)
        if (!gems_.at(g).internal_tag)
            if (const auto* c = check(gems_.at(g))) return c;
    return nullptr;
}

pai_status_t Driver::create_flow(GemObj& gem, std::uint32_t count, const pai_attribute_t* attrs,
                                 pai_object_id_t* oid) {
    FlowObj f;
    if (auto rc = parse_flow(count, attrs, f); rc != PAI_STATUS_SUCCESS) return rc;
    // A downstream-only (multicast) GEM port has no upstream to classify.
    if (f.direction == PAI_FLOW_DIRECTION_UPSTREAM && gem.direction == PAI_GEM_DIRECTION_DOWNSTREAM)
        return PAI_STATUS_INVALID_ATTR_VALUE;
    if (flow_conflict(gem, f)) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    f.oid = make_oid(PAI_OBJECT_TYPE_FLOW);
    f.gem = gem.oid;
    flows_[f.oid] = f;
    gem.flows.push_back(f.oid);
    *oid = f.oid;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::remove_flow(pai_object_id_t oid) {
    auto it = flows_.find(oid);
    if (it == flows_.end()) return PAI_STATUS_INVALID_OBJECT_ID;
    auto& flows = gems_.at(it->second.gem).flows;
    flows.erase(std::remove(flows.begin(), flows.end(), oid), flows.end());
    flows_.erase(it);
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::set_flow(FlowObj& f, const pai_attribute_t& a) {
    if (a.id == PAI_FLOW_ATTR_ADMIN_STATE) {
        f.admin = a.value.booldata;
        return PAI_STATUS_SUCCESS;
    }
    return a.id < PAI_ATTR_CUSTOM_RANGE_START ? PAI_STATUS_ATTR_NOT_SETTABLE : PAI_STATUS_INVALID_ATTRIBUTE;
}

pai_status_t Driver::get_flow(const FlowObj& f, pai_attribute_t& a) const {
    auto& v = a.value;
    switch (a.id) {
    case PAI_FLOW_ATTR_GEM_PORT: v.oid = f.gem; break;
    case PAI_FLOW_ATTR_DIRECTION: v.u32 = f.direction; break;
    case PAI_FLOW_ATTR_MATCH_OUTER_VID: v.u16 = f.outer_vid; break;
    case PAI_FLOW_ATTR_MATCH_INNER_VID: v.u16 = f.inner_vid; break;
    case PAI_FLOW_ATTR_MATCH_OUTER_PCP: v.u8 = f.outer_pcp; break;
    case PAI_FLOW_ATTR_MATCH_ETHERTYPE: v.u16 = f.ethertype; break;
    case PAI_FLOW_ATTR_VLAN_ACTION: v.u32 = f.action; break;
    case PAI_FLOW_ATTR_ACTION_VID: v.u16 = f.action_vid; break;
    case PAI_FLOW_ATTR_ACTION_PCP: v.u8 = f.action_pcp; break;
    case PAI_FLOW_ATTR_PRIORITY: v.u32 = f.priority; break;
    case PAI_FLOW_ATTR_ADMIN_STATE: v.booldata = f.admin; break;
    default: return PAI_STATUS_INVALID_ATTRIBUTE;
    }
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::set_bridge_port(GemObj& g, std::uint64_t port) {
    if (port == g.sai_bridge_port) return PAI_STATUS_SUCCESS;
    if (port && bridge_ports_.count(port)) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    if (g.sai_bridge_port) bridge_ports_.erase(g.sai_bridge_port);
    g.sai_bridge_port = port;
    if (port) bridge_ports_[port] = g.oid;
    return PAI_STATUS_SUCCESS;
}

}  // namespace vpai
