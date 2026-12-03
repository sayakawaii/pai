// SPDX-License-Identifier: Apache-2.0
// NG-PON2 TWDM channel groups (G.989.1) and ONU tuning (G.989.3
// Tuning_Control).
//
// Tuning moves an operational ONU to another channel termination of its
// group. The source sends Tuning_Control (Request) naming the target
// channel; once the ONU acknowledges it leaves the source (O8 downstream
// tuning, O9 upstream tuning), the target ranges it with Ranging_Time and
// sends Tuning_Control (Complete_d). The ONU keeps its ONU-ID, Alloc-IDs and
// GEM ports, which is why those are unique across the group. If the target
// never ranges the ONU, the source takes it back (rollback).
#include <algorithm>

#include "driver.h"
#include "util.h"

namespace vpai {
namespace {

constexpr std::uint32_t kMaxChannelId = 15;

}  // namespace

pai_status_t Driver::create_channel_group(pai_object_id_t* oid) {
    ChannelGroupObj g;
    g.oid = make_oid(PAI_OBJECT_TYPE_CHANNEL_GROUP);
    cgroups_[g.oid] = g;
    *oid = g.oid;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::remove_channel_group(pai_object_id_t oid) {
    if (!cgroups_.at(oid).cts.empty()) return PAI_STATUS_OBJECT_IN_USE;
    cgroups_.erase(oid);
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::get_channel_group(const ChannelGroupObj& g, pai_attribute_t& a) const {
    switch (a.id) {
    case PAI_CHANNEL_GROUP_ATTR_PORT_COUNT: a.value.u32 = static_cast<std::uint32_t>(g.cts.size()); break;
    case PAI_CHANNEL_GROUP_ATTR_ONU_COUNT: {
        std::uint32_t n = 0;
        for (auto ct : g.cts) n += static_cast<std::uint32_t>(pons_.at(ct).by_id.size());
        a.value.u32 = n;
        break;
    }
    default: return PAI_STATUS_INVALID_ATTRIBUTE;
    }
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::join_channel_group(PonObj& pon, std::uint32_t count, const pai_attribute_t* attrs) {
    const auto* g = find(count, attrs, PAI_PON_PORT_ATTR_CHANNEL_GROUP);
    const auto* ch = find(count, attrs, PAI_PON_PORT_ATTR_CHANNEL_ID);
    if (!g || !g->value.oid) return ch ? PAI_STATUS_INVALID_ATTR_VALUE : PAI_STATUS_SUCCESS;
    auto it = cgroups_.find(g->value.oid);
    if (it == cgroups_.end() || pon.tech != PAI_PON_TECH_NGPON2) return PAI_STATUS_INVALID_ATTR_VALUE;
    if (!ch) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    if (ch->value.u32 > kMaxChannelId) return PAI_STATUS_INVALID_ATTR_VALUE;
    for (auto ct : it->second.cts)
        if (pons_.at(ct).channel_id == ch->value.u32) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    pon.channel_group = it->first;
    pon.channel_id = ch->value.u32;
    if (it->second.cts.empty()) it->second.wire = pon.index;
    it->second.cts.push_back(pon.oid);
    return PAI_STATUS_SUCCESS;
}

void Driver::leave_channel_group(PonObj& pon) {
    if (!pon.channel_group) return;
    auto& cts = cgroups_.at(pon.channel_group).cts;
    cts.erase(std::remove(cts.begin(), cts.end(), pon.oid), cts.end());
    pon.channel_group = 0;
}

std::uint32_t Driver::wire_index(const PonObj& pon) const {
    return pon.channel_group ? cgroups_.at(pon.channel_group).wire : pon.index;
}

std::vector<PonObj*> Driver::group_ports(PonObj& pon) {
    if (!pon.channel_group) return {&pon};
    std::vector<PonObj*> out;
    for (auto ct : cgroups_.at(pon.channel_group).cts) out.push_back(&pons_.at(ct));
    return out;
}

PonObj* Driver::default_ct(const ChannelGroupObj& g) {
    PonObj* best = nullptr;
    for (auto ct : g.cts) {
        auto& p = pons_.at(ct);
        if (p.admin && (!best || p.channel_id < best->channel_id)) best = &p;
    }
    return best;
}

PonObj* Driver::rx_port(std::uint32_t index) {
    auto* p = pon_by_index(index);
    if (!p || !p->channel_group) return p;
    return cgroups_.at(p->channel_group).wire == index ? p : nullptr;
}

OnuObj* Driver::onu_rx(PonObj& rx, std::uint16_t id, PonObj*& on) {
    for (auto* p : group_ports(rx)) {
        if (auto* onu = onu_on(*p, id)) {
            on = p;
            return onu;
        }
    }
    on = &rx;
    return nullptr;
}

PonObj* Driver::sn_port(PonObj& rx, const Sn& sn) {
    if (!rx.channel_group) return &rx;
    auto* home = default_ct(cgroups_.at(rx.channel_group));
    for (auto* p : group_ports(rx)) {
        auto it = p->by_sn.find(sn);
        if (it == p->by_sn.end()) continue;
        auto& onu = onus_.at(it->second);
        // With its channel down the ONU looks for another one.
        if (!p->admin && home && onu.step == Step::Idle) {
            move_onu(onu, *p, *home);
            return home;
        }
        return p;
    }
    return home;
}

void Driver::move_onu(OnuObj& onu, PonObj& from, PonObj& to) {
    from.by_sn.erase(onu.sn);
    from.by_id.erase(onu.id);
    to.by_sn[onu.sn] = onu.oid;
    to.by_id[onu.id] = onu.oid;
    for (auto toid : onu.tconts) {
        auto& t = tconts_.at(toid);
        from.alloc_ids.erase(t.alloc);
        to.alloc_ids[t.alloc] = toid;
        for (auto g : t.gems) {
            from.gem_ids.erase(gems_.at(g).gem_id);
            to.gem_ids[gems_.at(g).gem_id] = g;
        }
    }
    onu.pon = to.oid;
}

pai_status_t Driver::set_channel_termination(OnuObj& onu, pai_object_id_t ct) {
    auto git = cgroups_.find(onu.parent);
    if (git == cgroups_.end()) return ct ? PAI_STATUS_INVALID_ATTR_VALUE : PAI_STATUS_SUCCESS;
    const auto& cts = git->second.cts;
    if (ct && std::find(cts.begin(), cts.end(), ct) == cts.end()) return PAI_STATUS_INVALID_ATTR_VALUE;
    if (onu.step == Step::Tuning || onu.step == Step::TuneRanging) return PAI_STATUS_OBJECT_IN_USE;
    onu.preferred_ct = ct;
    if (!ct || ct == onu.pon || onu.step != Step::Active) return PAI_STATUS_SUCCESS;
    auto& to = pons_.at(ct);
    if (!to.admin || to.trunk_fail) {
        notify_tuned(onu, onu.pon, false);
        return PAI_STATUS_SUCCESS;
    }
    start_tuning(pons_.at(onu.pon), onu, to, Clock::now());
    return PAI_STATUS_SUCCESS;
}

void Driver::start_tuning(PonObj& from, OnuObj& onu, PonObj& to, Clock::time_point now) {
    onu.tune_from = from.oid;
    onu.tune_to = to.oid;
    onu.step = Step::Tuning;
    onu.retries = 0;
    send_step(from, onu, now);
}

void Driver::tuning_acked(PonObj& from, OnuObj& onu, Clock::time_point now) {
    auto& to = pons_.at(onu.tune_to);
    set_state(onu, PAI_ONU_STATE_O8);
    move_onu(onu, from, to);
    set_state(onu, PAI_ONU_STATE_O9);
    onu.step = Step::TuneRanging;
    onu.retries = 0;
    send_step(to, onu, now);
}

void Driver::tuning_done(PonObj& to, OnuObj& onu, Clock::time_point now) {
    const auto from = onu.tune_from;
    onu.tune_from = onu.tune_to = 0;
    finish_rerange(to, onu, now);
    // Same Alloc-IDs on the new channel: the T-CONTs stay assigned.
    for (auto toid : onu.tconts) assign_alloc(to, onu, tconts_.at(toid), now);
    send_ploam(to, onu.id, ds::kTuningControl, "tuning_control",
               json{{"operation_code", tuning::kCompleteD}, {"target_channel_id", to.channel_id}});
    if (to.encryption) rotate_key(to, onu);
    notify_tuned(onu, from, true);
}

void Driver::tuning_failed(PonObj& pon, OnuObj& onu, Clock::time_point now) {
    const auto from = onu.tune_from;
    const bool left = onu.step == Step::TuneRanging;
    onu.tune_from = onu.tune_to = 0;
    if (!left) {
        // The ONU never acknowledged: it is still working on the source.
        onu.step = Step::Active;
        onu.missed = 0;
        onu.last_probe = onu.last_rx = now;
        onu.next_probe = now;
    } else {
        auto& src = pons_.at(from);
        move_onu(onu, pon, src);
        onu.step = Step::Reranging;
        onu.retries = 0;
        send_step(src, onu, now);
    }
    notify_tuned(onu, from, false);
}

void Driver::notify_tuned(const OnuObj& onu, pai_object_id_t from, bool success) {
    pai_notification_t n{};
    n.type = PAI_NOTIFICATION_ONU_TUNED;
    n.pon_port = onu.pon;
    n.object = onu.oid;
    n.data.onu_tuned.from = from;
    n.data.onu_tuned.success = success;
    notify(n);
}

}  // namespace vpai
