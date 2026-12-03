// SPDX-License-Identifier: Apache-2.0
// Type-B PON protection: a working and a protect port sharing one ODN.
//
// vpai addresses the ODN by the working port's index whichever port is
// active, since the simulated ONUs have a single PON index. A switchover is
// what an OLT does after losing all upstream on the active port: the ONUs
// see a downstream interruption (O6), the newly active port re-ranges each
// of them with Ranging_Time, and they return to O5 keeping their ONU-ID,
// Alloc-IDs and GEM ports.
#include "driver.h"
#include "util.h"

namespace vpai {
namespace {

using std::chrono::milliseconds;

bool failed(const PonObj& p) { return p.trunk_fail || !p.admin; }

}  // namespace

PonObj* Driver::onu_home(pai_object_id_t parent) {
    if (auto it = pons_.find(parent); it != pons_.end())
        return it->second.group || it->second.channel_group ? nullptr : &it->second;
    if (auto it = groups_.find(parent); it != groups_.end()) return &pons_.at(it->second.working);
    if (auto it = cgroups_.find(parent); it != cgroups_.end() && !it->second.cts.empty()) {
        // New ONUs start where an unknown ONU is found.
        auto* home = default_ct(it->second);
        return home ? home : &pons_.at(it->second.cts.front());
    }
    return nullptr;
}

bool Driver::upstream_blocked(const PonObj& wire) const {
    if (!wire.group) return wire.trunk_fail;
    const auto& g = groups_.at(wire.group);
    if (wire.oid != g.working) return true;  // the protect port's own index is not this ODN
    return pons_.at(g.active).trunk_fail;
}

bool Driver::switch_pending(const PonObj& wire) const {
    return wire.group && groups_.at(wire.group).holding;
}

bool Driver::standby(const PonObj& pon) const {
    return pon.group && groups_.at(pon.group).protect == pon.oid;
}

std::uint32_t Driver::eqd_for(const OnuObj& onu) const {
    // Synthetic equalization delay in bit periods at 2.48832 Gbit/s; the
    // protect feeder is modelled as 300 m longer.
    std::uint32_t eqd = 24000 + (onu.id * 37u) % 5000;
    if (const auto& wire = pons_.at(onu.pon); wire.group && groups_.at(wire.group).active != wire.oid) eqd += 3700;
    return eqd;
}

void Driver::update_oper(PonObj& pon) {
    if (pon.admin) set_oper(pon, pon.trunk_fail ? PAI_OPER_STATUS_DOWN : PAI_OPER_STATUS_UP);
}

pai_status_t Driver::create_group(std::uint32_t count, const pai_attribute_t* attrs, pai_object_id_t* oid) {
    const auto* w = find(count, attrs, PAI_PROTECTION_GROUP_ATTR_WORKING_PORT);
    const auto* p = find(count, attrs, PAI_PROTECTION_GROUP_ATTR_PROTECT_PORT);
    if (!w || !p) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    auto wi = pons_.find(w->value.oid);
    auto pi = pons_.find(p->value.oid);
    if (wi == pons_.end() || pi == pons_.end() || wi == pi || wi->second.tech != pi->second.tech)
        return PAI_STATUS_INVALID_ATTR_VALUE;
    if (wi->second.group || pi->second.group || wi->second.channel_group || pi->second.channel_group ||
        !wi->second.by_id.empty() || !pi->second.by_id.empty())
        return PAI_STATUS_OBJECT_IN_USE;
    GroupObj g;
    g.working = g.active = wi->first;
    g.protect = pi->first;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& a = attrs[i];
        if (a.id == PAI_PROTECTION_GROUP_ATTR_WORKING_PORT || a.id == PAI_PROTECTION_GROUP_ATTR_PROTECT_PORT) continue;
        if (auto rc = set_group(g, a); rc != PAI_STATUS_SUCCESS) return rc;
    }
    g.oid = make_oid(PAI_OBJECT_TYPE_PROTECTION_GROUP);
    wi->second.group = pi->second.group = g.oid;
    pi->second.discovered_at.clear();
    groups_[g.oid] = g;
    *oid = g.oid;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::remove_group(pai_object_id_t oid) {
    auto& g = groups_.at(oid);
    for (const auto& [_, onu] : onus_)
        if (onu.parent == oid) return PAI_STATUS_OBJECT_IN_USE;
    pons_.at(g.working).group = 0;
    pons_.at(g.protect).group = 0;
    groups_.erase(oid);
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::set_group(GroupObj& g, const pai_attribute_t& a) {
    switch (a.id) {
    case PAI_PROTECTION_GROUP_ATTR_REVERTIVE: g.revertive = a.value.booldata; return PAI_STATUS_SUCCESS;
    case PAI_PROTECTION_GROUP_ATTR_WTR_SEC: g.wtr_sec = a.value.u32; return PAI_STATUS_SUCCESS;
    case PAI_PROTECTION_GROUP_ATTR_HOLD_OFF_MS: g.hold_off_ms = a.value.u32; return PAI_STATUS_SUCCESS;
    case PAI_PROTECTION_GROUP_ATTR_COMMAND:
        if (a.value.u32 > PAI_PROTECTION_COMMAND_MANUAL_SWITCH) return PAI_STATUS_INVALID_ATTR_VALUE;
        g.command = static_cast<pai_protection_command_t>(a.value.u32);
        // Commands act at once rather than on the next timer tick.
        if (g.oid) group_timers(g, Clock::now());
        return PAI_STATUS_SUCCESS;
    case PAI_PROTECTION_GROUP_ATTR_WORKING_PORT:
    case PAI_PROTECTION_GROUP_ATTR_PROTECT_PORT:
    case PAI_PROTECTION_GROUP_ATTR_ACTIVE_PORT:
    case PAI_PROTECTION_GROUP_ATTR_SWITCH_COUNT:
        return PAI_STATUS_ATTR_NOT_SETTABLE;
    default:
        return a.id < PAI_ATTR_CUSTOM_RANGE_START ? PAI_STATUS_ATTR_NOT_SETTABLE : PAI_STATUS_INVALID_ATTRIBUTE;
    }
}

pai_status_t Driver::get_group(const GroupObj& g, pai_attribute_t& a) const {
    auto& v = a.value;
    switch (a.id) {
    case PAI_PROTECTION_GROUP_ATTR_WORKING_PORT: v.oid = g.working; break;
    case PAI_PROTECTION_GROUP_ATTR_PROTECT_PORT: v.oid = g.protect; break;
    case PAI_PROTECTION_GROUP_ATTR_REVERTIVE: v.booldata = g.revertive; break;
    case PAI_PROTECTION_GROUP_ATTR_WTR_SEC: v.u32 = g.wtr_sec; break;
    case PAI_PROTECTION_GROUP_ATTR_HOLD_OFF_MS: v.u32 = g.hold_off_ms; break;
    case PAI_PROTECTION_GROUP_ATTR_ACTIVE_PORT: v.oid = g.active; break;
    case PAI_PROTECTION_GROUP_ATTR_COMMAND: v.u32 = g.command; break;
    case PAI_PROTECTION_GROUP_ATTR_SWITCH_COUNT: v.u32 = g.switches; break;
    default: return PAI_STATUS_INVALID_ATTRIBUTE;
    }
    return PAI_STATUS_SUCCESS;
}

// G.808.1 request priority: lockout > forced switch > signal fail > manual
// switch > wait-to-restore. Signal degrade is not modelled.
void Driver::group_timers(GroupObj& g, Clock::time_point now) {
    const bool sf_w = failed(pons_.at(g.working));
    const bool sf_p = failed(pons_.at(g.protect));
    const bool on_working = g.active == g.working;
    const pai_object_id_t other = on_working ? g.protect : g.working;
    pai_object_id_t want = g.active;
    auto why = PAI_PROTECTION_SWITCH_COMMAND;
    g.holding = false;

    if (g.command == PAI_PROTECTION_COMMAND_LOCKOUT) {
        want = g.working;
    } else if (g.command == PAI_PROTECTION_COMMAND_FORCED_SWITCH) {
        want = g.protect;
    } else if ((on_working ? sf_w : sf_p) && !(on_working ? sf_p : sf_w)) {
        if (g.hold_off_until == Clock::time_point{}) g.hold_off_until = now + milliseconds(g.hold_off_ms);
        if (now >= g.hold_off_until) {
            want = other;
            why = PAI_PROTECTION_SWITCH_SIGNAL_FAIL;
        } else {
            g.holding = true;
        }
        g.wtr_until = {};
    } else {
        g.hold_off_until = {};
        if (g.command == PAI_PROTECTION_COMMAND_MANUAL_SWITCH) {
            if (!sf_p) want = g.protect;
        } else if (g.revertive && !on_working && !sf_w) {
            if (g.wtr_until == Clock::time_point{}) g.wtr_until = now + std::chrono::seconds(g.wtr_sec);
            if (now >= g.wtr_until) {
                want = g.working;
                why = PAI_PROTECTION_SWITCH_WTR_EXPIRED;
            }
        } else {
            g.wtr_until = {};
        }
    }
    if (want != g.active) switch_group(g, want, why, now);
}

void Driver::switch_group(GroupObj& g, pai_object_id_t to, pai_protection_switch_reason_t why,
                          Clock::time_point now) {
    const auto from = g.active;
    g.active = to;
    ++g.switches;
    g.holding = false;
    g.hold_off_until = g.wtr_until = {};

    pai_notification_t n{};
    n.type = PAI_NOTIFICATION_PROTECTION_SWITCH;
    n.pon_port = to;
    n.object = g.oid;
    n.data.protection_switch.from = from;
    n.data.protection_switch.reason = why;
    notify(n);

    auto& wire = pons_.at(g.working);
    for (auto& [_, oid] : wire.by_id) {
        auto& onu = onus_.at(oid);
        if (onu.step != Step::Active && onu.step != Step::Reranging) continue;
        set_state(onu, PAI_ONU_STATE_O6);
        onu.step = Step::Reranging;
        onu.retries = 0;
        send_step(wire, onu, now);
    }
}

void Driver::finish_rerange(PonObj& pon, OnuObj& onu, Clock::time_point now) {
    onu.step = Step::Active;
    onu.last_rx = onu.last_probe = now;
    onu.missed = 0;
    onu.next_probe = now + milliseconds(pon.keepalive_ms);
    set_state(onu, PAI_ONU_STATE_O5);
}

}  // namespace vpai
