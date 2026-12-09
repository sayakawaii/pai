// SPDX-License-Identifier: Apache-2.0
// Warm restart: saving and restoring the object table, and reconciling it
// against the application's replayed configuration.
#include <algorithm>
#include <cstdio>
#include <fstream>

#include "driver.h"
#include "util.h"

namespace vpai {
namespace {

constexpr int kStateVersion = 2;

template <typename T>
T as(const json& j, const char* key) {
    return static_cast<T>(j.at(key).get<std::uint64_t>());
}

json pm_json(const phy::Pm& pm) {
    return {pm.bits, pm.codewords, pm.corrected_codewords, pm.uncorrectable_codewords,
            pm.corrected_symbols, pm.residual_bits, pm.hec_errors};
}

phy::Pm pm_from(const json& j) {
    phy::Pm pm;
    const auto v = j.value("pm", std::vector<double>{});
    if (v.size() != 7) return pm;
    pm.bits = v[0];
    pm.codewords = v[1];
    pm.corrected_codewords = v[2];
    pm.uncorrectable_codewords = v[3];
    pm.corrected_symbols = v[4];
    pm.residual_bits = v[5];
    pm.hec_errors = v[6];
    return pm;
}

}  // namespace

bool Driver::save_state(std::string& error) const {
    json st;
    st["version"] = kStateVersion;
    st["olt_id"] = cfg_.olt_id;
    st["next_oid"] = next_oid_;
    st["olt_oid"] = olt_oid_;
    auto& pons = st["pons"] = json::array();
    for (const auto& [_, p] : pons_)
        pons.push_back({{"oid", p.oid}, {"index", p.index}, {"tech", p.tech}, {"admin", p.admin},
                        {"oper", p.oper}, {"auth", p.auth}, {"encryption", p.encryption},
                        {"key_rotate_sec", p.key_rotate_sec}, {"keepalive_ms", p.keepalive_ms},
                        {"los_threshold", p.los_threshold}, {"seq", p.seq}, {"dba_cycle", p.dba_cycle},
                        {"stats", p.stats}, {"pm", pm_json(p.pm)}, {"sf_threshold", p.sf_threshold},
                        {"sd_threshold", p.sd_threshold}, {"channel_group", p.channel_group},
                        {"channel_id", p.channel_id}});
    auto& onus = st["onus"] = json::array();
    for (const auto& [_, o] : onus_)
        onus.push_back({{"oid", o.oid}, {"pon", o.pon}, {"parent", o.parent}, {"sn", o.sn}, {"id", o.id}, {"password", o.password},
                        {"admin", o.admin}, {"active", o.step == Step::Active}, {"eqd", o.eqd},
                        {"power_mw", o.power_mw}, {"alarms", o.alarms}, {"key_index", o.key_index},
                        {"key_seq", o.key_seq}, {"auth_blocked", o.auth_blocked}, {"last_fail", o.last_fail},
                        {"stats", o.stats}, {"pm", pm_json(o.pm)}, {"preferred_ct", o.preferred_ct},
                        {"disabled", o.disabled}});
    auto& tconts = st["tconts"] = json::array();
    for (const auto& [_, t] : tconts_)
        tconts.push_back({{"oid", t.oid}, {"onu", t.onu}, {"alloc", t.alloc}, {"profile", t.profile},
                          {"assigned", t.state == PAI_TCONT_STATE_ASSIGNED}, {"pending_bytes", t.pending_bytes},
                          {"granted_total", t.granted_total}, {"reported_total", t.reported_total}});
    auto& gems = st["gems"] = json::array();
    for (const auto& [_, g] : gems_)
        gems.push_back({{"oid", g.oid}, {"tcont", g.tcont}, {"pon", g.pon}, {"gem_id", g.gem_id}, {"direction", g.direction},
                        {"encrypted", g.encrypted}, {"sai_bridge_port", g.sai_bridge_port},
                        {"internal_tag", g.internal_tag}, {"us_bytes", g.us_bytes}, {"us_frames", g.us_frames},
                        {"ds_frames", g.ds_frames}, {"ds_bytes", g.ds_bytes}});
    auto& flows = st["flows"] = json::array();
    for (const auto& [_, f] : flows_)
        flows.push_back({{"oid", f.oid}, {"gem", f.gem}, {"direction", f.direction}, {"outer_vid", f.outer_vid},
                         {"inner_vid", f.inner_vid}, {"outer_pcp", f.outer_pcp}, {"ethertype", f.ethertype},
                         {"action", f.action}, {"action_vid", f.action_vid}, {"action_pcp", f.action_pcp},
                         {"priority", f.priority}, {"admin", f.admin}});
    auto& traps = st["traps"] = json::array();
    for (const auto& [_, t] : traps_)
        traps.push_back({{"oid", t.oid}, {"scope", t.scope}, {"protocol", t.protocol}, {"outer_vid", t.outer_vid},
                         {"ethertype", t.ethertype}, {"ip_protocol", t.ip_protocol}, {"l4_port", t.l4_port},
                         {"action", t.action}, {"rate_pps", t.rate_pps}, {"admin", t.admin}, {"stats", t.stats}});
    auto& profiles = st["profiles"] = json::array();
    for (const auto& [_, p] : profiles_)
        profiles.push_back({{"oid", p.oid}, {"fixed", p.fixed}, {"assured", p.assured}, {"max", p.max},
                            {"additional", p.additional}});
    auto& trxs = st["transceivers"] = json::array();
    for (const auto& [_, t] : trxs_) trxs.push_back({{"oid", t.oid}, {"pon", t.pon}});
    auto& groups = st["protection_groups"] = json::array();
    for (const auto& [_, g] : groups_)
        groups.push_back({{"oid", g.oid}, {"working", g.working}, {"protect", g.protect}, {"active", g.active},
                          {"revertive", g.revertive}, {"wtr_sec", g.wtr_sec}, {"hold_off_ms", g.hold_off_ms},
                          {"command", g.command}, {"switches", g.switches}});
    auto& cgroups = st["channel_groups"] = json::array();
    for (const auto& [_, g] : cgroups_) cgroups.push_back({{"oid", g.oid}, {"wire", g.wire}, {"cts", g.cts}});

    const std::string tmp = cfg_.state_path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        f << st.dump();
        if (!f.flush()) {
            error = "cannot write " + tmp;
            return false;
        }
    }
    if (std::rename(tmp.c_str(), cfg_.state_path.c_str()) != 0) {
        error = "cannot rename " + tmp;
        return false;
    }
    return true;
}

bool Driver::load_state(std::string& error) {
    std::ifstream f(cfg_.state_path);
    if (!f) {
        error = "no saved state at " + cfg_.state_path;
        return false;
    }
    json st;
    try {
        st = json::parse(f);
        if (st.at("version").get<int>() != kStateVersion) {
            error = "unsupported state version";
            return false;
        }
        if (st.at("olt_id").get<std::string>() != cfg_.olt_id) {
            error = "state belongs to OLT " + st.at("olt_id").get<std::string>();
            return false;
        }
        const auto now = Clock::now();
        for (const auto& j : st.at("pons")) {
            PonObj p;
            p.oid = as<pai_object_id_t>(j, "oid");
            p.index = as<std::uint32_t>(j, "index");
            p.tech = as<pai_pon_tech_t>(j, "tech");
            p.admin = j.at("admin").get<bool>();
            p.oper = as<pai_oper_status_t>(j, "oper");
            p.auth = as<pai_auth_mode_t>(j, "auth");
            p.encryption = j.at("encryption").get<bool>();
            p.key_rotate_sec = as<std::uint32_t>(j, "key_rotate_sec");
            p.keepalive_ms = as<std::uint32_t>(j, "keepalive_ms");
            p.los_threshold = as<std::uint32_t>(j, "los_threshold");
            p.seq = as<std::uint8_t>(j, "seq");
            p.dba_cycle = as<std::uint64_t>(j, "dba_cycle");
            p.stats = j.at("stats").get<decltype(p.stats)>();
            p.pm = pm_from(j);
            p.sf_threshold = j.value("sf_threshold", p.sf_threshold);
            p.sd_threshold = j.value("sd_threshold", p.sd_threshold);
            p.channel_group = j.value("channel_group", pai_object_id_t{0});
            p.channel_id = j.value("channel_id", 0u);
            p.next_beacon = now;
            p.next_dba = now + std::chrono::milliseconds(cfg_.dba_cycle_ms);
            if (p.key_rotate_sec) p.next_key_rotate = now + std::chrono::seconds(p.key_rotate_sec);
            pons_[p.oid] = p;
        }
        for (const auto& j : st.at("onus")) {
            OnuObj o;
            o.oid = as<pai_object_id_t>(j, "oid");
            o.pon = as<pai_object_id_t>(j, "pon");
            o.parent = as<pai_object_id_t>(j, "parent");
            o.sn = j.at("sn").get<Sn>();
            o.id = as<std::uint16_t>(j, "id");
            o.password = j.at("password").get<std::string>();
            o.admin = j.at("admin").get<bool>();
            o.eqd = as<std::uint32_t>(j, "eqd");
            o.power_mw = as<std::uint32_t>(j, "power_mw");
            o.alarms = as<std::uint32_t>(j, "alarms");
            o.key_index = as<std::uint8_t>(j, "key_index");
            o.key_seq = as<std::uint8_t>(j, "key_seq");
            o.auth_blocked = j.at("auth_blocked").get<bool>();
            o.last_fail = as<pai_activation_fail_t>(j, "last_fail");
            o.stats = j.at("stats").get<decltype(o.stats)>();
            o.pm = pm_from(j);
            o.preferred_ct = j.value("preferred_ct", pai_object_id_t{0});
            o.disabled = j.value("disabled", false);
            if (o.disabled) o.state = PAI_ONU_STATE_O7;
            o.sd.raised = o.alarms & (1u << PAI_ONU_ALARM_SD);
            o.sf.raised = o.alarms & (1u << PAI_ONU_ALARM_SF);
            if (j.at("active").get<bool>()) {
                // The ONU kept running; resume keepalive as if it had just answered.
                o.step = Step::Active;
                o.state = PAI_ONU_STATE_O5;
                o.last_rx = o.last_probe = now;
                o.next_probe = now;
            }
            auto& pon = pons_.at(o.pon);
            pon.by_sn[o.sn] = o.oid;
            pon.by_id[o.id] = o.oid;
            onus_[o.oid] = o;
        }
        for (const auto& j : st.at("tconts")) {
            TcontObj t;
            t.oid = as<pai_object_id_t>(j, "oid");
            t.onu = as<pai_object_id_t>(j, "onu");
            t.alloc = as<std::uint16_t>(j, "alloc");
            t.profile = as<pai_object_id_t>(j, "profile");
            t.pending_bytes = as<std::uint64_t>(j, "pending_bytes");
            t.granted_total = as<std::uint64_t>(j, "granted_total");
            t.reported_total = as<std::uint64_t>(j, "reported_total");
            auto& onu = onus_.at(t.onu);
            const bool assigned = j.at("assigned").get<bool>() && onu.step == Step::Active;
            if (assigned) t.state = PAI_TCONT_STATE_ASSIGNED;
            onu.tconts.push_back(t.oid);
            pons_.at(onu.pon).alloc_ids[t.alloc] = t.oid;
            auto& stored = tconts_[t.oid] = t;
            if (!assigned && onu.step == Step::Active) assign_alloc(pons_.at(onu.pon), onu, stored, now);
        }
        for (const auto& j : st.at("gems")) {
            GemObj g;
            g.oid = as<pai_object_id_t>(j, "oid");
            g.tcont = as<pai_object_id_t>(j, "tcont");
            g.pon = j.value("pon", pai_object_id_t{0});
            g.gem_id = as<std::uint16_t>(j, "gem_id");
            g.direction = as<pai_gem_direction_t>(j, "direction");
            g.encrypted = j.at("encrypted").get<bool>();
            g.sai_bridge_port = as<std::uint64_t>(j, "sai_bridge_port");
            g.internal_tag = j.value("internal_tag", std::uint16_t{0});
            g.us_bytes = j.value("us_bytes", std::uint64_t{0});
            g.us_frames = j.value("us_frames", std::uint64_t{0});
            g.ds_frames = j.value("ds_frames", std::uint64_t{0});
            g.ds_bytes = j.value("ds_bytes", std::uint64_t{0});
            if (g.tcont) tconts_.at(g.tcont).gems.push_back(g.oid);
            pons_.at(gem_pon(g)).gem_ids[g.gem_id] = g.oid;
            if (g.sai_bridge_port) bridge_ports_[g.sai_bridge_port] = g.oid;
            gems_[g.oid] = g;
        }
        for (const auto& j : st.at("flows")) {
            FlowObj f;
            f.oid = as<pai_object_id_t>(j, "oid");
            f.gem = as<pai_object_id_t>(j, "gem");
            f.direction = as<pai_flow_direction_t>(j, "direction");
            f.outer_vid = as<std::uint16_t>(j, "outer_vid");
            f.inner_vid = as<std::uint16_t>(j, "inner_vid");
            f.outer_pcp = as<std::uint8_t>(j, "outer_pcp");
            f.ethertype = as<std::uint16_t>(j, "ethertype");
            f.action = as<pai_flow_vlan_action_t>(j, "action");
            f.action_vid = as<std::uint16_t>(j, "action_vid");
            f.action_pcp = as<std::uint8_t>(j, "action_pcp");
            f.priority = as<std::uint32_t>(j, "priority");
            f.admin = j.at("admin").get<bool>();
            gems_.at(f.gem).flows.push_back(f.oid);
            flows_[f.oid] = f;
        }
        for (const auto& j : st.value("traps", json::array())) {
            TrapObj t;
            t.oid = as<pai_object_id_t>(j, "oid");
            t.scope = as<pai_object_id_t>(j, "scope");
            t.protocol = as<pai_trap_protocol_t>(j, "protocol");
            t.outer_vid = as<std::uint16_t>(j, "outer_vid");
            t.ethertype = as<std::uint16_t>(j, "ethertype");
            t.ip_protocol = as<std::uint8_t>(j, "ip_protocol");
            t.l4_port = as<std::uint16_t>(j, "l4_port");
            t.action = as<pai_trap_action_t>(j, "action");
            t.rate_pps = as<std::uint32_t>(j, "rate_pps");
            t.admin = j.at("admin").get<bool>();
            t.stats = j.at("stats").get<decltype(t.stats)>();
            t.tokens = t.rate_pps;
            t.refilled = now;
            traps_[t.oid] = t;
        }
        for (const auto& j : st.at("profiles")) {
            ProfileObj p;
            p.oid = as<pai_object_id_t>(j, "oid");
            p.fixed = as<std::uint64_t>(j, "fixed");
            p.assured = as<std::uint64_t>(j, "assured");
            p.max = as<std::uint64_t>(j, "max");
            p.additional = as<pai_dba_additional_t>(j, "additional");
            profiles_[p.oid] = p;
        }
        for (const auto& [_, t] : tconts_)
            if (t.profile) ++profiles_.at(t.profile).users;
        for (const auto& j : st.at("transceivers")) {
            TrxObj t{as<pai_object_id_t>(j, "oid"), as<pai_object_id_t>(j, "pon")};
            trxs_[t.oid] = t;
        }
        for (const auto& j : st.at("protection_groups")) {
            GroupObj g;
            g.oid = as<pai_object_id_t>(j, "oid");
            g.working = as<pai_object_id_t>(j, "working");
            g.protect = as<pai_object_id_t>(j, "protect");
            g.active = as<pai_object_id_t>(j, "active");
            g.revertive = j.at("revertive").get<bool>();
            g.wtr_sec = as<std::uint32_t>(j, "wtr_sec");
            g.hold_off_ms = as<std::uint32_t>(j, "hold_off_ms");
            g.command = as<pai_protection_command_t>(j, "command");
            g.switches = as<std::uint32_t>(j, "switches");
            pons_.at(g.working).group = pons_.at(g.protect).group = g.oid;
            groups_[g.oid] = g;
        }
        for (const auto& j : st.value("channel_groups", json::array())) {
            ChannelGroupObj g;
            g.oid = as<pai_object_id_t>(j, "oid");
            g.wire = as<std::uint32_t>(j, "wire");
            g.cts = j.at("cts").get<std::vector<pai_object_id_t>>();
            cgroups_[g.oid] = g;
        }
        next_oid_ = as<std::uint64_t>(st, "next_oid");
        olt_oid_ = as<pai_object_id_t>(st, "olt_oid");
    } catch (const std::exception& e) {
        pons_.clear();
        onus_.clear();
        tconts_.clear();
        gems_.clear();
        flows_.clear();
        traps_.clear();
        bridge_ports_.clear();
        profiles_.clear();
        trxs_.clear();
        groups_.clear();
        cgroups_.clear();
        error = std::string("corrupt state: ") + e.what();
        return false;
    }
    // A saved state is good for one restart only.
    std::remove(cfg_.state_path.c_str());
    for (const auto& [oid, _] : pons_) unconfirmed_.insert(oid);
    for (const auto& [oid, _] : onus_) unconfirmed_.insert(oid);
    for (const auto& [oid, _] : tconts_) unconfirmed_.insert(oid);
    for (const auto& [oid, _] : gems_) unconfirmed_.insert(oid);
    for (const auto& [oid, _] : flows_) unconfirmed_.insert(oid);
    for (const auto& [oid, _] : traps_) unconfirmed_.insert(oid);
    for (const auto& [oid, _] : profiles_) unconfirmed_.insert(oid);
    for (const auto& [oid, _] : trxs_) unconfirmed_.insert(oid);
    for (const auto& [oid, _] : groups_) unconfirmed_.insert(oid);
    for (const auto& [oid, _] : cgroups_) unconfirmed_.insert(oid);
    return true;
}

pai_status_t Driver::reconcile_create(pai_object_type_t type, pai_object_id_t parent, std::uint32_t count,
                                      const pai_attribute_t* attrs, pai_object_id_t* oid) {
    // Applies the remaining create attributes to the matched object; identity
    // attributes are skipped since they already matched.
    const auto confirm = [&](pai_object_id_t match, std::initializer_list<pai_attr_id_t> identity,
                             auto&& apply) -> pai_status_t {
        for (std::uint32_t i = 0; i < count; ++i) {
            if (std::find(identity.begin(), identity.end(), attrs[i].id) != identity.end()) continue;
            if (auto rc = apply(attrs[i]); rc != PAI_STATUS_SUCCESS) return rc;
        }
        unconfirmed_.erase(match);
        *oid = match;
        return PAI_STATUS_SUCCESS;
    };
    const auto stale = [&](pai_object_id_t match) {
        if (!unconfirmed_.count(match)) return false;
        remove_tree(match);
        return true;
    };

    switch (type) {
    case PAI_OBJECT_TYPE_PON_PORT: {
        const auto* idx = find(count, attrs, PAI_PON_PORT_ATTR_INDEX);
        const auto* tech = find(count, attrs, PAI_PON_PORT_ATTR_TECH);
        if (parent != olt_oid_ || !idx || !tech) break;
        auto* pon = pon_by_index(idx->value.u32);
        if (!pon || !unconfirmed_.count(pon->oid)) break;
        const auto* cg = find(count, attrs, PAI_PON_PORT_ATTR_CHANNEL_GROUP);
        const auto* ch = find(count, attrs, PAI_PON_PORT_ATTR_CHANNEL_ID);
        const bool same_channel = (cg ? cg->value.oid : 0) == pon->channel_group &&
                                  (!pon->channel_group || (ch && ch->value.u32 == pon->channel_id));
        if (pon->tech != tech->value.u32 || !same_channel) {
            stale(pon->oid);
            break;
        }
        return confirm(pon->oid,
                       {PAI_PON_PORT_ATTR_INDEX, PAI_PON_PORT_ATTR_TECH, PAI_PON_PORT_ATTR_CHANNEL_GROUP,
                        PAI_PON_PORT_ATTR_CHANNEL_ID},
                       [&](const pai_attribute_t& a) { return set_pon(*pon, a); });
    }
    case PAI_OBJECT_TYPE_ONU: {
        const auto* sn = find(count, attrs, PAI_ONU_ATTR_SERIAL_NUMBER);
        const auto* id = find(count, attrs, PAI_ONU_ATTR_ONU_ID);
        auto* home = onu_home(parent);
        if (!sn || !id || !home) break;
        const Sn s = sn_of(sn->value.sn);
        // Under a channel group the ONU may be on any member port.
        const auto ports = group_ports(*home);
        OnuObj* match = nullptr;
        for (auto* p : ports) {
            auto by_id = p->by_id.find(id->value.u16);
            auto by_sn = p->by_sn.find(s);
            if (by_id != p->by_id.end() && by_sn != p->by_sn.end() && by_id->second == by_sn->second &&
                onus_.at(by_id->second).parent == parent)
                match = &onus_.at(by_id->second);
        }
        if (match) {
            if (!unconfirmed_.count(match->oid)) break;
            auto& onu = *match;
            return confirm(onu.oid, {PAI_ONU_ATTR_SERIAL_NUMBER, PAI_ONU_ATTR_ONU_ID},
                           [&](const pai_attribute_t& a) { return set_onu(onu, a); });
        }
        // The ONU-ID or serial number moved: the old objects no longer describe the fibre.
        for (auto* p : ports) {
            if (auto by_id = p->by_id.find(id->value.u16); by_id != p->by_id.end()) stale(by_id->second);
            if (auto by_sn = p->by_sn.find(s); by_sn != p->by_sn.end()) stale(by_sn->second);
        }
        break;
    }
    case PAI_OBJECT_TYPE_TCONT: {
        const auto* alloc = find(count, attrs, PAI_TCONT_ATTR_ALLOC_ID);
        auto oit = onus_.find(parent);
        if (!alloc || oit == onus_.end()) break;
        auto& pon = pons_.at(oit->second.pon);
        auto a = pon.alloc_ids.find(alloc->value.u16);
        if (a == pon.alloc_ids.end() || !unconfirmed_.count(a->second)) break;
        auto& t = tconts_.at(a->second);
        if (t.onu != parent) {
            stale(t.oid);
            break;
        }
        pai_object_id_t profile = 0;
        if (const auto* p = find(count, attrs, PAI_TCONT_ATTR_DBA_PROFILE)) profile = p->value.oid;
        if (profile && !profiles_.count(profile)) return PAI_STATUS_INVALID_ATTR_VALUE;
        if (profile != t.profile) {
            if (t.profile) --profiles_.at(t.profile).users;
            if (profile) ++profiles_.at(profile).users;
            t.profile = profile;
        }
        unconfirmed_.erase(t.oid);
        *oid = t.oid;
        return PAI_STATUS_SUCCESS;
    }
    case PAI_OBJECT_TYPE_GEM_PORT: {
        const auto* gid = find(count, attrs, PAI_GEM_PORT_ATTR_GEM_ID);
        auto tit = tconts_.find(parent);
        auto pit = tit == tconts_.end() ? pons_.find(parent) : pons_.find(onus_.at(tit->second.onu).pon);
        if (!gid || pit == pons_.end()) break;
        const bool multicast = tit == tconts_.end();
        auto& pon = pit->second;
        auto g = pon.gem_ids.find(gid->value.u16);
        if (g == pon.gem_ids.end() || !unconfirmed_.count(g->second)) break;
        auto& gem = gems_.at(g->second);
        auto dir = multicast ? PAI_GEM_DIRECTION_DOWNSTREAM : PAI_GEM_DIRECTION_BIDIRECTIONAL;
        if (const auto* d = find(count, attrs, PAI_GEM_PORT_ATTR_DIRECTION))
            dir = static_cast<pai_gem_direction_t>(d->value.u32);
        if ((multicast ? gem.pon : gem.tcont) != parent || gem.direction != dir) {
            stale(gem.oid);
            break;
        }
        if (const auto* bp = find(count, attrs, PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT))
            if (auto rc = set_bridge_port(gem, bp->value.u64); rc != PAI_STATUS_SUCCESS) return rc;
        if (const auto* e = find(count, attrs, PAI_GEM_PORT_ATTR_ENCRYPTED)) {
            if (multicast && e->value.booldata) return PAI_STATUS_INVALID_ATTR_VALUE;
            gem.encrypted = e->value.booldata;
        }
        if (const auto* tag = find(count, attrs, PAI_GEM_PORT_ATTR_INTERNAL_TAG))
            if (auto rc = set_internal_tag(gem, tag->value.u16); rc != PAI_STATUS_SUCCESS) return rc;
        unconfirmed_.erase(gem.oid);
        *oid = gem.oid;
        return PAI_STATUS_SUCCESS;
    }
    case PAI_OBJECT_TYPE_FLOW: {
        auto git = gems_.find(parent);
        if (git == gems_.end()) break;
        FlowObj want;
        if (auto rc = parse_flow(count, attrs, want); rc != PAI_STATUS_SUCCESS) return rc;
        const auto flows = git->second.flows;
        for (auto foid : flows) {
            if (!unconfirmed_.count(foid)) continue;
            auto& f = flows_.at(foid);
            if (f.same_rule(want)) {
                if (find(count, attrs, PAI_FLOW_ATTR_ADMIN_STATE)) f.admin = want.admin;
                unconfirmed_.erase(foid);
                *oid = foid;
                return PAI_STATUS_SUCCESS;
            }
            // Same frames, different treatment: the replayed rule replaces it.
            if (f.same_classifier(want)) stale(foid);
        }
        // The classifier moved to this GEM port from another one.
        if (const auto* c = flow_conflict(git->second, want)) stale(c->oid);
        break;
    }
    case PAI_OBJECT_TYPE_TRAP: {
        TrapObj want;
        if (auto rc = parse_trap(parent, count, attrs, want); rc != PAI_STATUS_SUCCESS) return rc;
        for (auto& [toid, t] : traps_) {
            if (!unconfirmed_.count(toid) || !t.same_match(want)) continue;
            t.action = want.action;
            t.rate_pps = want.rate_pps;
            t.tokens = std::min<double>(t.tokens, t.rate_pps);
            t.admin = want.admin;
            unconfirmed_.erase(toid);
            *oid = toid;
            return PAI_STATUS_SUCCESS;
        }
        break;
    }
    case PAI_OBJECT_TYPE_DBA_PROFILE: {
        if (parent != olt_oid_) break;
        ProfileObj want;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto& a = attrs[i];
            switch (a.id) {
            case PAI_DBA_PROFILE_ATTR_FIXED_BPS: want.fixed = a.value.u64; break;
            case PAI_DBA_PROFILE_ATTR_ASSURED_BPS: want.assured = a.value.u64; break;
            case PAI_DBA_PROFILE_ATTR_MAX_BPS: want.max = a.value.u64; break;
            case PAI_DBA_PROFILE_ATTR_ADDITIONAL:
                want.additional = static_cast<pai_dba_additional_t>(a.value.u32);
                break;
            default: return PAI_STATUS_ITEM_NOT_FOUND;
            }
        }
        for (auto& [poid, p] : profiles_) {
            if (!unconfirmed_.count(poid)) continue;
            if (p.fixed == want.fixed && p.assured == want.assured && p.max == want.max &&
                p.additional == want.additional) {
                unconfirmed_.erase(poid);
                *oid = poid;
                return PAI_STATUS_SUCCESS;
            }
        }
        break;
    }
    case PAI_OBJECT_TYPE_PROTECTION_GROUP: {
        const auto* w = find(count, attrs, PAI_PROTECTION_GROUP_ATTR_WORKING_PORT);
        const auto* p = find(count, attrs, PAI_PROTECTION_GROUP_ATTR_PROTECT_PORT);
        if (parent != olt_oid_ || !w || !p) break;
        auto wi = pons_.find(w->value.oid);
        if (wi == pons_.end() || !wi->second.group || !unconfirmed_.count(wi->second.group)) break;
        auto& g = groups_.at(wi->second.group);
        if (g.working != w->value.oid || g.protect != p->value.oid) {
            stale(g.oid);
            break;
        }
        return confirm(g.oid, {PAI_PROTECTION_GROUP_ATTR_WORKING_PORT, PAI_PROTECTION_GROUP_ATTR_PROTECT_PORT},
                       [&](const pai_attribute_t& a) { return set_group(g, a); });
    }
    case PAI_OBJECT_TYPE_CHANNEL_GROUP: {
        if (parent != olt_oid_ || count) break;
        // Groups carry no identity: replayed in creation order, they match
        // the saved ones in object ID order.
        pai_object_id_t first = 0;
        for (const auto& [goid, _] : cgroups_)
            if (unconfirmed_.count(goid) && (!first || goid < first)) first = goid;
        if (!first) break;
        unconfirmed_.erase(first);
        *oid = first;
        return PAI_STATUS_SUCCESS;
    }
    case PAI_OBJECT_TYPE_TRANSCEIVER: {
        const auto* p = find(count, attrs, PAI_TRANSCEIVER_ATTR_PON_PORT);
        if (!p) break;
        for (auto& [toid, t] : trxs_) {
            if (t.pon == p->value.oid && unconfirmed_.count(toid)) {
                unconfirmed_.erase(toid);
                *oid = toid;
                return PAI_STATUS_SUCCESS;
            }
        }
        break;
    }
    default:
        break;
    }
    return PAI_STATUS_ITEM_NOT_FOUND;
}

std::uint32_t Driver::remove_tree(pai_object_id_t oid) {
    std::uint32_t n = 0;
    std::vector<pai_object_id_t> children;
    if (auto it = pons_.find(oid); it != pons_.end()) {
        for (const auto& [_, c] : it->second.by_id) children.push_back(c);
        for (const auto& [_, g] : it->second.gem_ids)
            if (gems_.at(g).pon == oid) children.push_back(g);
        if (it->second.group) children.push_back(it->second.group);
        for (const auto& [toid, t] : trxs_)
            if (t.pon == oid) children.push_back(toid);
    } else if (groups_.count(oid)) {
        for (const auto& [ooid, o] : onus_)
            if (o.parent == oid) children.push_back(ooid);
    } else if (auto it = cgroups_.find(oid); it != cgroups_.end()) {
        // Members last-joined first: the first one addresses the ODN.
        children.assign(it->second.cts.rbegin(), it->second.cts.rend());
    } else if (auto it = onus_.find(oid); it != onus_.end()) {
        children = it->second.tconts;
    } else if (auto it = tconts_.find(oid); it != tconts_.end()) {
        children = it->second.gems;
    } else if (auto it = gems_.find(oid); it != gems_.end()) {
        children = it->second.flows;
    }
    for (const auto& [toid, t] : traps_)
        if (t.scope == oid) children.push_back(toid);
    for (auto c : children) n += remove_tree(c);
    if (remove_locked(oid) == PAI_STATUS_SUCCESS) ++n;
    return n;
}

std::uint32_t Driver::end_reconcile_locked() {
    std::uint32_t n = 0;
    // Parents first: remove_tree takes their children with them.
    const auto sweep = [&](auto& objects) {
        std::vector<pai_object_id_t> stale;
        for (const auto& [oid, _] : objects)
            if (unconfirmed_.count(oid)) stale.push_back(oid);
        for (auto oid : stale)
            if (objects.count(oid)) n += remove_tree(oid);
    };
    sweep(pons_);
    sweep(groups_);
    sweep(cgroups_);
    sweep(onus_);
    sweep(tconts_);
    sweep(gems_);
    sweep(flows_);
    sweep(traps_);
    sweep(trxs_);
    sweep(profiles_);  // a profile still referenced by a confirmed T-CONT stays
    unconfirmed_.clear();
    reconciling_ = false;
    return n;
}

pai_status_t Driver::reconcile_end(std::uint32_t* removed) {
    std::uint32_t n = 0;
    {
        std::lock_guard lk(mu_);
        if (reconciling_) n = end_reconcile_locked();
    }
    flush();
    if (removed) *removed = n;
    return PAI_STATUS_SUCCESS;
}

}  // namespace vpai
