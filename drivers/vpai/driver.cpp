// SPDX-License-Identifier: Apache-2.0
#include "driver.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>

#include "util.h"
#include "vpai_ext.h"

namespace vpai {
namespace {

using std::chrono::milliseconds;

const char* tech_name(pai_pon_tech_t t) {
    switch (t) {
    case PAI_PON_TECH_GPON: return "GPON";
    case PAI_PON_TECH_NGPON2: return "NGPON2";
    case PAI_PON_TECH_50GPON: return "50GPON";
    default: return "XGSPON";
    }
}

double us_line_rate_bps(pai_pon_tech_t t) {
    switch (t) {
    case PAI_PON_TECH_GPON: return 1.24416e9;
    case PAI_PON_TECH_XGPON: return 2.48832e9;
    case PAI_PON_TECH_50GPON: return 24.8832e9;
    default: return 9.95328e9;
    }
}

bool supported_tech(std::uint32_t t) {
    return t == PAI_PON_TECH_GPON || t == PAI_PON_TECH_XGPON || t == PAI_PON_TECH_XGSPON ||
           t == PAI_PON_TECH_NGPON2 || t == PAI_PON_TECH_50GPON;
}

std::string trim_reg_id(const json& j) {
    std::string out;
    if (!j.is_array()) return out;
    for (const auto& b : j) out.push_back(static_cast<char>(b.get<int>()));
    while (!out.empty() && (out.back() == '\0' || out.back() == ' ')) out.pop_back();
    return out;
}

}  // namespace

Driver::~Driver() { stop(); }

pai_status_t Driver::init(const pai_drv_init_t* init, pai_object_id_t* olt) {
    if (!init || !olt) return PAI_STATUS_INVALID_PARAMETER;
    if ((init->api_version >> 16) != PAI_API_VERSION_MAJOR) return PAI_STATUS_VERSION_MISMATCH;
    for (std::uint32_t i = 0; i < init->config_count; ++i)
        if (init->config[i].key && init->config[i].value) opts_[init->config[i].key] = init->config[i].value;
    auto num = [&](const char* k, int dflt) {
        auto it = opts_.find(k);
        return it == opts_.end() ? dflt : std::stoi(it->second);
    };
    if (auto it = opts_.find("olt_id"); it != opts_.end()) cfg_.olt_id = it->second;
    opts_["olt_id"] = cfg_.olt_id;
    cfg_.max_pon_ports = static_cast<std::uint32_t>(num("max_pon_ports", 16));
    cfg_.dba_cycle_ms = num("dba_cycle_ms", 500);
    cfg_.beacon_ms = num("beacon_ms", 1000);
    cfg_.step_timeout_ms = num("step_timeout_ms", 1000);
    cfg_.step_retries = num("step_retries", 3);
    cfg_.discovery_holdoff_ms = num("discovery_holdoff_ms", 5000);
    cfg_.reconcile_window_ms = num(PAI_CONFIG_RECONCILE_WINDOW_MS, 60000);
    cfg_.trace = num("trace", 0) != 0;
    if (auto it = opts_.find("omci.format"); it != opts_.end()) {
        if (it->second != "json" && it->second != "g988") return PAI_STATUS_INVALID_PARAMETER;
        cfg_.omci_binary = it->second == "g988";
    }
    cfg_.state_path = opts_.count(PAI_CONFIG_STATE_PATH) ? opts_[PAI_CONFIG_STATE_PATH]
                                                         : "/tmp/vpai-" + cfg_.olt_id + ".state.json";
    notify_fn_ = init->notify;
    notify_user_ = init->notify_user_data;

    std::string err;
    const std::string kind = opts_.count("transport") ? opts_["transport"] : "kafka";
    if (kind == "loopback") tr_ = make_loopback_transport(opts_, err);
    else if (kind == "kafka") tr_ = make_kafka_transport(opts_, err);
    else return PAI_STATUS_INVALID_PARAMETER;
    if (!tr_) {
        std::fprintf(stderr, "vpai: transport init failed: %s\n", err.c_str());
        return PAI_STATUS_FAILURE;
    }
    if (num(PAI_CONFIG_WARM_BOOT, 0) == 1) {
        if (load_state(err)) {
            warm_boot_ = reconciling_ = true;
            reconcile_deadline_ = Clock::now() + milliseconds(cfg_.reconcile_window_ms);
        } else {
            std::fprintf(stderr, "vpai: warm boot unavailable (%s), starting cold\n", err.c_str());
        }
    }
    if (!warm_boot_) olt_oid_ = make_oid(PAI_OBJECT_TYPE_OLT);
    if (auto rc = open_switch_ports(); rc != PAI_STATUS_SUCCESS) return rc;
    *olt = olt_oid_;
    thread_ = std::thread([this] { worker(); });
    return PAI_STATUS_SUCCESS;
}

void Driver::stop() {
    if (stopping_) return;
    {
        std::lock_guard lk(mu_);
        for (auto& [_, onu] : onus_) {
            if (onu.step == Step::Idle || onu.step == Step::WaitAssignAck) continue;
            auto& pon = pons_.at(onu.pon);
            if (pon.admin) deactivate(pon, onu);
        }
    }
    halt();
}

void Driver::halt() {
    if (stopping_.exchange(true)) return;
    if (thread_.joinable()) thread_.join();
    tr_.reset();
    close_switch_ports();
}

pai_status_t Driver::stop_warm() {
    if (stopping_.exchange(true)) return PAI_STATUS_UNINITIALIZED;
    if (thread_.joinable()) thread_.join();
    std::string err;
    bool saved;
    {
        std::lock_guard lk(mu_);
        saved = save_state(err);
    }
    if (!saved) {
        std::fprintf(stderr, "vpai: cannot save state: %s\n", err.c_str());
        stopping_ = false;
        thread_ = std::thread([this] { worker(); });
        return PAI_STATUS_FAILURE;
    }
    tr_.reset();
    return PAI_STATUS_SUCCESS;
}

// ---------------------------------------------------------------------------
// Notifications
// ---------------------------------------------------------------------------

void Driver::notify(const pai_notification_t& n, std::string payload) {
    pending_.push_back(Pending{n, std::move(payload)});
}

void Driver::flush() {
    std::lock_guard nl(notify_mu_);
    std::vector<Pending> batch;
    {
        std::lock_guard lk(mu_);
        batch.swap(pending_);
    }
    if (!notify_fn_) return;
    for (auto& p : batch) {
        if (p.n.type == PAI_NOTIFICATION_OMCI_RX) {
            p.n.data.omci_rx.data = reinterpret_cast<const std::uint8_t*>(p.payload.data());
            p.n.data.omci_rx.length = static_cast<std::uint32_t>(p.payload.size());
        } else if (p.n.type == PAI_NOTIFICATION_PACKET_RX) {
            p.n.data.packet_rx.data = reinterpret_cast<const std::uint8_t*>(p.payload.data());
            p.n.data.packet_rx.length = static_cast<std::uint32_t>(p.payload.size());
        }
        notify_fn_(notify_user_, &p.n);
    }
}

void Driver::set_state(OnuObj& onu, pai_onu_state_t to) {
    if (onu.state == to) return;
    pai_notification_t n{};
    n.type = PAI_NOTIFICATION_ONU_STATE_CHANGE;
    n.pon_port = onu.pon;
    n.object = onu.oid;
    n.data.onu_state.from = onu.state;
    n.data.onu_state.to = to;
    onu.state = to;
    notify(n);
}

void Driver::set_alarm(OnuObj& onu, pai_onu_alarm_t alarm, bool raised) {
    const std::uint32_t bit = 1u << alarm;
    if (((onu.alarms & bit) != 0) == raised) return;
    onu.alarms = raised ? (onu.alarms | bit) : (onu.alarms & ~bit);
    pai_notification_t n{};
    n.type = PAI_NOTIFICATION_ONU_ALARM;
    n.pon_port = onu.pon;
    n.object = onu.oid;
    n.data.onu_alarm.alarm = alarm;
    n.data.onu_alarm.raised = raised;
    notify(n);
}

void Driver::set_tcont_state(OnuObj& onu, TcontObj& t, pai_tcont_state_t s) {
    if (t.state == s) return;
    t.state = s;
    pai_notification_t n{};
    n.type = PAI_NOTIFICATION_TCONT_STATE_CHANGE;
    n.pon_port = onu.pon;
    n.object = t.oid;
    n.data.tcont_state.state = s;
    notify(n);
}

void Driver::set_oper(PonObj& pon, pai_oper_status_t s) {
    if (pon.oper == s) return;
    pon.oper = s;
    pai_notification_t n{};
    n.type = PAI_NOTIFICATION_PON_STATE_CHANGE;
    n.pon_port = pon.oid;
    n.data.pon_state.status = s;
    notify(n);
}

// ---------------------------------------------------------------------------
// Object management
// ---------------------------------------------------------------------------

pai_object_type_t Driver::type_of(pai_object_id_t oid) const {
    std::lock_guard lk(mu_);
    bool exists = false;
    switch (static_cast<pai_object_type_t>(oid >> 48)) {
    case PAI_OBJECT_TYPE_OLT: exists = oid == olt_oid_; break;
    case PAI_OBJECT_TYPE_PON_PORT: exists = pons_.count(oid) != 0; break;
    case PAI_OBJECT_TYPE_ONU: exists = onus_.count(oid) != 0; break;
    case PAI_OBJECT_TYPE_TCONT: exists = tconts_.count(oid) != 0; break;
    case PAI_OBJECT_TYPE_GEM_PORT: exists = gems_.count(oid) != 0; break;
    case PAI_OBJECT_TYPE_DBA_PROFILE: exists = profiles_.count(oid) != 0; break;
    case PAI_OBJECT_TYPE_TRANSCEIVER: exists = trxs_.count(oid) != 0; break;
    case PAI_OBJECT_TYPE_PROTECTION_GROUP: exists = groups_.count(oid) != 0; break;
    case PAI_OBJECT_TYPE_CHANNEL_GROUP: exists = cgroups_.count(oid) != 0; break;
    case PAI_OBJECT_TYPE_FLOW: exists = flows_.count(oid) != 0; break;
    case PAI_OBJECT_TYPE_TRAP: exists = traps_.count(oid) != 0; break;
    default: break;
    }
    return exists ? static_cast<pai_object_type_t>(oid >> 48) : PAI_OBJECT_TYPE_NULL;
}

pai_status_t Driver::create(pai_object_type_t type, pai_object_id_t parent, std::uint32_t count,
                            const pai_attribute_t* attrs, pai_object_id_t* oid) {
    if (!oid || (count && !attrs)) return PAI_STATUS_INVALID_PARAMETER;
    pai_status_t rc;
    {
        std::lock_guard lk(mu_);
        rc = reconciling_ ? reconcile_create(type, parent, count, attrs, oid) : PAI_STATUS_ITEM_NOT_FOUND;
        if (rc == PAI_STATUS_ITEM_NOT_FOUND) rc = create_locked(type, parent, count, attrs, oid);
    }
    flush();
    return rc;
}

pai_status_t Driver::create_locked(pai_object_type_t type, pai_object_id_t parent, std::uint32_t count,
                                   const pai_attribute_t* attrs, pai_object_id_t* oid) {
    pai_status_t rc = PAI_STATUS_NOT_SUPPORTED;
    switch (type) {
    case PAI_OBJECT_TYPE_PON_PORT:
        rc = parent == olt_oid_ ? create_pon(count, attrs, oid) : PAI_STATUS_INVALID_OBJECT_ID;
        break;
    case PAI_OBJECT_TYPE_ONU: {
        auto* home = onu_home(parent);
        rc = home ? create_onu(*home, parent, count, attrs, oid) : PAI_STATUS_INVALID_OBJECT_ID;
        break;
    }
    case PAI_OBJECT_TYPE_PROTECTION_GROUP:
        rc = parent == olt_oid_ ? create_group(count, attrs, oid) : PAI_STATUS_INVALID_OBJECT_ID;
        break;
    case PAI_OBJECT_TYPE_CHANNEL_GROUP:
        if (parent != olt_oid_) rc = PAI_STATUS_INVALID_OBJECT_ID;
        else rc = count ? PAI_STATUS_INVALID_ATTRIBUTE : create_channel_group(oid);
        break;
    case PAI_OBJECT_TYPE_TCONT: {
        auto it = onus_.find(parent);
        rc = it == onus_.end() ? PAI_STATUS_INVALID_OBJECT_ID : create_tcont(it->second, count, attrs, oid);
        break;
    }
    case PAI_OBJECT_TYPE_GEM_PORT:
        if (auto it = tconts_.find(parent); it != tconts_.end())
            rc = create_gem(pons_.at(onus_.at(it->second.onu).pon), &it->second, count, attrs, oid);
        else if (auto p = pons_.find(parent); p != pons_.end())
            rc = create_gem(p->second, nullptr, count, attrs, oid);
        break;
    case PAI_OBJECT_TYPE_FLOW: {
        auto it = gems_.find(parent);
        rc = it == gems_.end() ? PAI_STATUS_INVALID_OBJECT_ID : create_flow(it->second, count, attrs, oid);
        break;
    }
    case PAI_OBJECT_TYPE_DBA_PROFILE:
        rc = parent == olt_oid_ ? create_profile(count, attrs, oid) : PAI_STATUS_INVALID_OBJECT_ID;
        break;
    case PAI_OBJECT_TYPE_TRAP:
        rc = create_trap(parent, count, attrs, oid);
        break;
    case PAI_OBJECT_TYPE_TRANSCEIVER: {
        const auto* p = find(count, attrs, PAI_TRANSCEIVER_ATTR_PON_PORT);
        if (!p) {
            rc = PAI_STATUS_MANDATORY_ATTR_MISSING;
        } else if (!pons_.count(p->value.oid)) {
            rc = PAI_STATUS_INVALID_ATTR_VALUE;
        } else {
            TrxObj t{make_oid(PAI_OBJECT_TYPE_TRANSCEIVER), p->value.oid};
            trxs_[t.oid] = t;
            *oid = t.oid;
            rc = PAI_STATUS_SUCCESS;
        }
        break;
    }
    default:
        break;
    }
    return rc;
}

pai_status_t Driver::create_pon(std::uint32_t count, const pai_attribute_t* attrs, pai_object_id_t* oid) {
    const auto* idx = find(count, attrs, PAI_PON_PORT_ATTR_INDEX);
    const auto* tech = find(count, attrs, PAI_PON_PORT_ATTR_TECH);
    if (!idx || !tech) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    if (idx->value.u32 >= cfg_.max_pon_ports || !supported_tech(tech->value.u32))
        return PAI_STATUS_INVALID_ATTR_VALUE;
    if (pon_by_index(idx->value.u32)) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    PonObj pon;
    pon.oid = make_oid(PAI_OBJECT_TYPE_PON_PORT);
    pon.index = idx->value.u32;
    pon.tech = static_cast<pai_pon_tech_t>(tech->value.u32);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& a = attrs[i];
        if (a.id == PAI_PON_PORT_ATTR_INDEX || a.id == PAI_PON_PORT_ATTR_TECH ||
            a.id == PAI_PON_PORT_ATTR_ADMIN_STATE || a.id == PAI_PON_PORT_ATTR_CHANNEL_GROUP ||
            a.id == PAI_PON_PORT_ATTR_CHANNEL_ID)
            continue;
        if (auto rc = set_pon(pon, a); rc != PAI_STATUS_SUCCESS) return rc;
    }
    if (auto rc = join_channel_group(pon, count, attrs); rc != PAI_STATUS_SUCCESS) return rc;
    auto& stored = pons_[pon.oid] = pon;
    *oid = pon.oid;
    if (const auto* adm = find(count, attrs, PAI_PON_PORT_ATTR_ADMIN_STATE)) set_pon(stored, *adm);
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::create_onu(PonObj& pon, pai_object_id_t parent, std::uint32_t count,
                                const pai_attribute_t* attrs, pai_object_id_t* oid) {
    const auto* sn = find(count, attrs, PAI_ONU_ATTR_SERIAL_NUMBER);
    const auto* id = find(count, attrs, PAI_ONU_ATTR_ONU_ID);
    if (!sn || !id) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    const auto r = ranges_for(pon.tech);
    if (id->value.u16 < r.onu_min || id->value.u16 > r.onu_max) return PAI_STATUS_INVALID_ATTR_VALUE;
    const Sn s = sn_of(sn->value.sn);
    for (auto* p : group_ports(pon))
        if (p->by_sn.count(s) || p->by_id.count(id->value.u16)) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    const auto* ct = find(count, attrs, PAI_ONU_ATTR_CHANNEL_TERMINATION);
    if (ct && ct->value.oid) {
        const auto g = cgroups_.find(parent);
        if (g == cgroups_.end() ||
            std::find(g->second.cts.begin(), g->second.cts.end(), ct->value.oid) == g->second.cts.end())
            return PAI_STATUS_INVALID_ATTR_VALUE;
    }
    OnuObj onu;
    onu.oid = make_oid(PAI_OBJECT_TYPE_ONU);
    onu.pon = pon.oid;
    onu.parent = parent;
    onu.sn = s;
    onu.id = id->value.u16;
    if (ct) onu.preferred_ct = ct->value.oid;
    if (const auto* pw = find(count, attrs, PAI_ONU_ATTR_PASSWORD))
        onu.password.assign(pw->value.chardata, strnlen(pw->value.chardata, PAI_CHARDATA_LEN));
    auto& stored = onus_[onu.oid] = onu;
    pon.by_sn[s] = onu.oid;
    pon.by_id[onu.id] = onu.oid;
    pon.discovered_at.erase(s);
    *oid = onu.oid;
    if (const auto* dis = find(count, attrs, PAI_ONU_ATTR_DISABLED); dis && dis->value.booldata)
        set_disabled(pon, stored, true);
    if (const auto* adm = find(count, attrs, PAI_ONU_ATTR_ADMIN_STATE)) set_onu(stored, *adm);
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::create_tcont(OnuObj& onu, std::uint32_t count, const pai_attribute_t* attrs,
                                  pai_object_id_t* oid) {
    const auto* alloc = find(count, attrs, PAI_TCONT_ATTR_ALLOC_ID);
    if (!alloc) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    auto& pon = pons_.at(onu.pon);
    const auto r = ranges_for(pon.tech);
    if (alloc->value.u16 < r.alloc_min || alloc->value.u16 > r.alloc_max) return PAI_STATUS_INVALID_ATTR_VALUE;
    for (auto* p : group_ports(pon))
        if (p->alloc_ids.count(alloc->value.u16)) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    TcontObj t;
    if (const auto* p = find(count, attrs, PAI_TCONT_ATTR_DBA_PROFILE); p && p->value.oid) {
        auto it = profiles_.find(p->value.oid);
        if (it == profiles_.end()) return PAI_STATUS_INVALID_ATTR_VALUE;
        t.profile = p->value.oid;
        ++it->second.users;
    }
    t.oid = make_oid(PAI_OBJECT_TYPE_TCONT);
    t.onu = onu.oid;
    t.alloc = alloc->value.u16;
    auto& stored = tconts_[t.oid] = t;
    onu.tconts.push_back(t.oid);
    pon.alloc_ids[t.alloc] = t.oid;
    *oid = t.oid;
    if (onu.step == Step::Active) assign_alloc(pon, onu, stored, Clock::now());
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::create_gem(PonObj& pon, TcontObj* t, std::uint32_t count, const pai_attribute_t* attrs,
                                pai_object_id_t* oid) {
    const auto* gid = find(count, attrs, PAI_GEM_PORT_ATTR_GEM_ID);
    if (!gid) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    const auto r = ranges_for(pon.tech);
    if (gid->value.u16 < r.gem_min || gid->value.u16 > r.gem_max) return PAI_STATUS_INVALID_ATTR_VALUE;
    for (auto* p : group_ports(pon))
        if (p->gem_ids.count(gid->value.u16)) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    GemObj g;
    g.oid = make_oid(PAI_OBJECT_TYPE_GEM_PORT);
    g.tcont = t ? t->oid : 0;
    g.pon = t ? 0 : pon.oid;
    g.gem_id = gid->value.u16;
    if (!t) g.direction = PAI_GEM_DIRECTION_DOWNSTREAM;
    if (const auto* d = find(count, attrs, PAI_GEM_PORT_ATTR_DIRECTION)) {
        if (d->value.u32 > PAI_GEM_DIRECTION_DOWNSTREAM) return PAI_STATUS_INVALID_ATTR_VALUE;
        if (!t && d->value.u32 != PAI_GEM_DIRECTION_DOWNSTREAM) return PAI_STATUS_INVALID_ATTR_VALUE;
        g.direction = static_cast<pai_gem_direction_t>(d->value.u32);
    }
    if (const auto* e = find(count, attrs, PAI_GEM_PORT_ATTR_ENCRYPTED)) {
        if (!t && e->value.booldata) return PAI_STATUS_INVALID_ATTR_VALUE;
        g.encrypted = e->value.booldata;
    }
    const auto* bp = find(count, attrs, PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT);
    if (bp && bp->value.u64 && bridge_ports_.count(bp->value.u64)) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    const auto* tag = find(count, attrs, PAI_GEM_PORT_ATTR_INTERNAL_TAG);
    if (tag && tag->value.u16) {
        if (tag->value.u16 > 4094) return PAI_STATUS_INVALID_ATTR_VALUE;
        for (const auto& [_, other] : pon.gem_ids)
            if (gems_.at(other).internal_tag == tag->value.u16) return PAI_STATUS_ITEM_ALREADY_EXISTS;
        g.internal_tag = tag->value.u16;
    }
    auto& stored = gems_[g.oid] = g;
    if (bp) set_bridge_port(stored, bp->value.u64);
    if (t) t->gems.push_back(g.oid);
    pon.gem_ids[g.gem_id] = g.oid;
    *oid = g.oid;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::create_profile(std::uint32_t count, const pai_attribute_t* attrs, pai_object_id_t* oid) {
    ProfileObj p;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& a = attrs[i];
        switch (a.id) {
        case PAI_DBA_PROFILE_ATTR_FIXED_BPS: p.fixed = a.value.u64; break;
        case PAI_DBA_PROFILE_ATTR_ASSURED_BPS: p.assured = a.value.u64; break;
        case PAI_DBA_PROFILE_ATTR_MAX_BPS: p.max = a.value.u64; break;
        case PAI_DBA_PROFILE_ATTR_ADDITIONAL:
            if (a.value.u32 > PAI_DBA_ADDITIONAL_BEST_EFFORT) return PAI_STATUS_INVALID_ATTR_VALUE;
            p.additional = static_cast<pai_dba_additional_t>(a.value.u32);
            break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
    }
    if (p.max == 0 || p.fixed + p.assured > p.max) return PAI_STATUS_INVALID_ATTR_VALUE;
    p.oid = make_oid(PAI_OBJECT_TYPE_DBA_PROFILE);
    profiles_[p.oid] = p;
    *oid = p.oid;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::remove(pai_object_id_t oid) {
    pai_status_t rc;
    {
        std::lock_guard lk(mu_);
        rc = remove_locked(oid);
    }
    flush();
    return rc;
}

pai_status_t Driver::remove_locked(pai_object_id_t oid) {
    pai_status_t rc = PAI_STATUS_INVALID_OBJECT_ID;
    if (auto it = pons_.find(oid); it != pons_.end()) {
        const auto& p = it->second;
        // The channel group's ODN is addressed by the first member's index.
        const bool wire = p.channel_group && cgroups_.at(p.channel_group).cts.size() > 1 &&
                          cgroups_.at(p.channel_group).cts.front() == oid;
        const bool multicast = std::any_of(p.gem_ids.begin(), p.gem_ids.end(),
                                           [&](const auto& e) { return gems_.at(e.second).pon == oid; });
        if (!p.by_id.empty() || multicast || p.group || wire || trap_scoped(oid)) {
            rc = PAI_STATUS_OBJECT_IN_USE;
        } else {
            leave_channel_group(it->second);
            for (auto t = trxs_.begin(); t != trxs_.end();)
                t = t->second.pon == oid ? trxs_.erase(t) : std::next(t);
            pons_.erase(it);
            rc = PAI_STATUS_SUCCESS;
        }
    } else if (auto it = onus_.find(oid); it != onus_.end()) {
        auto& onu = it->second;
        if (!onu.tconts.empty() || trap_scoped(oid)) {
            rc = PAI_STATUS_OBJECT_IN_USE;
        } else {
            auto& pon = pons_.at(onu.pon);
            if (onu.step != Step::Idle) deactivate(pon, onu);
            pon.by_sn.erase(onu.sn);
            pon.by_id.erase(onu.id);
            onus_.erase(it);
            rc = PAI_STATUS_SUCCESS;
        }
    } else if (auto it = tconts_.find(oid); it != tconts_.end()) {
        auto& t = it->second;
        if (!t.gems.empty()) {
            rc = PAI_STATUS_OBJECT_IN_USE;
        } else {
            auto& onu = onus_.at(t.onu);
            auto& pon = pons_.at(onu.pon);
            if (onu.step == Step::Active)
                send_ploam(pon, onu.id, ds::kAssignAllocId, "assign_alloc_id",
                           json{{"alloc_id", t.alloc}, {"alloc_type", 0xFF}});
            if (t.profile) --profiles_.at(t.profile).users;
            pon.alloc_ids.erase(t.alloc);
            onu.tconts.erase(std::remove(onu.tconts.begin(), onu.tconts.end(), oid), onu.tconts.end());
            tconts_.erase(it);
            rc = PAI_STATUS_SUCCESS;
        }
    } else if (auto it = gems_.find(oid); it != gems_.end()) {
        if (!it->second.flows.empty() || trap_scoped(oid)) {
            rc = PAI_STATUS_OBJECT_IN_USE;
        } else {
            pons_.at(gem_pon(it->second)).gem_ids.erase(it->second.gem_id);
            if (it->second.tcont) {
                auto& t = tconts_.at(it->second.tcont);
                t.gems.erase(std::remove(t.gems.begin(), t.gems.end(), oid), t.gems.end());
            }
            set_bridge_port(it->second, 0);
            gems_.erase(it);
            rc = PAI_STATUS_SUCCESS;
        }
    } else if (flows_.count(oid)) {
        rc = remove_flow(oid);
    } else if (traps_.erase(oid)) {
        rc = PAI_STATUS_SUCCESS;
    } else if (auto it = profiles_.find(oid); it != profiles_.end()) {
        rc = it->second.users ? PAI_STATUS_OBJECT_IN_USE : (profiles_.erase(it), PAI_STATUS_SUCCESS);
    } else if (trxs_.erase(oid)) {
        rc = PAI_STATUS_SUCCESS;
    } else if (groups_.count(oid)) {
        rc = remove_group(oid);
    } else if (cgroups_.count(oid)) {
        rc = remove_channel_group(oid);
    }
    if (rc == PAI_STATUS_SUCCESS) unconfirmed_.erase(oid);
    return rc;
}

pai_status_t Driver::set(pai_object_id_t oid, const pai_attribute_t* attr) {
    if (!attr) return PAI_STATUS_INVALID_PARAMETER;
    pai_status_t rc = PAI_STATUS_INVALID_OBJECT_ID;
    {
        std::lock_guard lk(mu_);
        if (oid == olt_oid_) {
            if (attr->id == VPAI_OLT_ATTR_INJECT_COMMAND) {
                json cmd = json::parse(attr->value.u8list.list, attr->value.u8list.list + attr->value.u8list.count,
                                       nullptr, false);
                if (!cmd.is_object() || !cmd.contains("kind")) {
                    rc = PAI_STATUS_INVALID_ATTR_VALUE;
                } else {
                    cmd["olt"] = cfg_.olt_id;
                    if (!cmd.contains("id")) cmd["id"] = "vpai-" + std::to_string(++command_seq_);
                    cmd["ts"] = now_rfc3339();
                    cmd["source"] = "vpai";
                    tr_->send(topic::kCommands, cfg_.olt_id, cmd.dump());
                    rc = PAI_STATUS_SUCCESS;
                }
            } else if (attr->id == VPAI_OLT_ATTR_IMPAIR) {
                rc = set_impair(attr->value.u8list);
            } else {
                rc = PAI_STATUS_ATTR_NOT_SETTABLE;
            }
        } else if (auto p = pons_.find(oid); p != pons_.end()) {
            rc = set_pon(p->second, *attr);
        } else if (auto o = onus_.find(oid); o != onus_.end()) {
            rc = set_onu(o->second, *attr);
        } else if (auto t = tconts_.find(oid); t != tconts_.end()) {
            if (attr->id != PAI_TCONT_ATTR_DBA_PROFILE) {
                rc = PAI_STATUS_ATTR_NOT_SETTABLE;
            } else if (attr->value.oid && !profiles_.count(attr->value.oid)) {
                rc = PAI_STATUS_INVALID_ATTR_VALUE;
            } else {
                if (t->second.profile) --profiles_.at(t->second.profile).users;
                t->second.profile = attr->value.oid;
                if (attr->value.oid) ++profiles_.at(attr->value.oid).users;
                rc = PAI_STATUS_SUCCESS;
            }
        } else if (auto g = gems_.find(oid); g != gems_.end()) {
            if (attr->id == PAI_GEM_PORT_ATTR_ENCRYPTED) {
                rc = g->second.pon && attr->value.booldata ? PAI_STATUS_INVALID_ATTR_VALUE : PAI_STATUS_SUCCESS;
                if (rc == PAI_STATUS_SUCCESS) g->second.encrypted = attr->value.booldata;
            } else if (attr->id == PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT) {
                rc = set_bridge_port(g->second, attr->value.u64);
            } else if (attr->id == PAI_GEM_PORT_ATTR_INTERNAL_TAG) {
                rc = set_internal_tag(g->second, attr->value.u16);
            } else {
                rc = PAI_STATUS_ATTR_NOT_SETTABLE;
            }
        } else if (auto pr = profiles_.find(oid); pr != profiles_.end()) {
            auto p2 = pr->second;
            switch (attr->id) {
            case PAI_DBA_PROFILE_ATTR_FIXED_BPS: p2.fixed = attr->value.u64; break;
            case PAI_DBA_PROFILE_ATTR_ASSURED_BPS: p2.assured = attr->value.u64; break;
            case PAI_DBA_PROFILE_ATTR_MAX_BPS: p2.max = attr->value.u64; break;
            case PAI_DBA_PROFILE_ATTR_ADDITIONAL: p2.additional = static_cast<pai_dba_additional_t>(attr->value.u32); break;
            default: rc = PAI_STATUS_ATTR_NOT_SETTABLE;
            }
            if (rc != PAI_STATUS_ATTR_NOT_SETTABLE) {
                rc = (p2.max == 0 || p2.fixed + p2.assured > p2.max) ? PAI_STATUS_INVALID_ATTR_VALUE
                                                                      : PAI_STATUS_SUCCESS;
                if (rc == PAI_STATUS_SUCCESS) pr->second = p2;
            }
        } else if (trxs_.count(oid)) {
            rc = PAI_STATUS_ATTR_NOT_SETTABLE;
        } else if (auto gr = groups_.find(oid); gr != groups_.end()) {
            rc = set_group(gr->second, *attr);
        } else if (cgroups_.count(oid)) {
            rc = attr->id < PAI_ATTR_CUSTOM_RANGE_START ? PAI_STATUS_ATTR_NOT_SETTABLE : PAI_STATUS_INVALID_ATTRIBUTE;
        } else if (auto f = flows_.find(oid); f != flows_.end()) {
            rc = set_flow(f->second, *attr);
        } else if (auto tr = traps_.find(oid); tr != traps_.end()) {
            rc = set_trap(tr->second, *attr);
        }
    }
    flush();
    return rc;
}

pai_status_t Driver::set_pon(PonObj& pon, const pai_attribute_t& a) {
    const auto now = Clock::now();
    switch (a.id) {
    case PAI_PON_PORT_ATTR_ADMIN_STATE:
        if (a.value.booldata == pon.admin) return PAI_STATUS_SUCCESS;
        pon.admin = a.value.booldata;
        if (pon.admin) {
            pon.next_beacon = now;
            pon.next_dba = now + milliseconds(cfg_.dba_cycle_ms);
            if (pon.key_rotate_sec) pon.next_key_rotate = now + std::chrono::seconds(pon.key_rotate_sec);
            update_oper(pon);
        } else {
            for (auto& [_, oid] : pon.by_id) {
                auto& onu = onus_.at(oid);
                if (onu.step != Step::Idle) lose_onu(pon, onu, true);
            }
            set_oper(pon, PAI_OPER_STATUS_DOWN);
        }
        return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_AUTH_MODE:
        if (a.value.u32 > PAI_AUTH_MODE_PASSWORD) return PAI_STATUS_INVALID_ATTR_VALUE;
        pon.auth = static_cast<pai_auth_mode_t>(a.value.u32);
        return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_ENCRYPTION: pon.encryption = a.value.booldata; return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_KEY_ROTATE_SEC:
        pon.key_rotate_sec = a.value.u32;
        pon.next_key_rotate = now + std::chrono::seconds(pon.key_rotate_sec);
        return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_KEEPALIVE_MS:
        if (a.value.u32 < 10) return PAI_STATUS_INVALID_ATTR_VALUE;
        pon.keepalive_ms = a.value.u32;
        return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_LOS_THRESHOLD:
        if (a.value.u32 == 0) return PAI_STATUS_INVALID_ATTR_VALUE;
        pon.los_threshold = a.value.u32;
        return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_SF_THRESHOLD:
        if (a.value.u32 < 3 || a.value.u32 > 8 || a.value.u32 >= pon.sd_threshold)
            return PAI_STATUS_INVALID_ATTR_VALUE;
        pon.sf_threshold = a.value.u32;
        return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_SD_THRESHOLD:
        if (a.value.u32 < 4 || a.value.u32 > 10 || a.value.u32 <= pon.sf_threshold)
            return PAI_STATUS_INVALID_ATTR_VALUE;
        pon.sd_threshold = a.value.u32;
        return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_INDEX:
    case PAI_PON_PORT_ATTR_TECH:
        return PAI_STATUS_ATTR_NOT_SETTABLE;
    case VPAI_PON_ATTR_TRUNK_FAIL:
        pon.trunk_fail = a.value.booldata;
        update_oper(pon);
        return PAI_STATUS_SUCCESS;
    default:
        return a.id < PAI_ATTR_CUSTOM_RANGE_START ? PAI_STATUS_ATTR_NOT_SETTABLE : PAI_STATUS_INVALID_ATTRIBUTE;
    }
}

pai_status_t Driver::set_onu(OnuObj& onu, const pai_attribute_t& a) {
    auto& pon = pons_.at(onu.pon);
    const auto now = Clock::now();
    switch (a.id) {
    case PAI_ONU_ATTR_ADMIN_STATE:
        if (a.value.booldata == onu.admin) return PAI_STATUS_SUCCESS;
        onu.admin = a.value.booldata;
        onu.auth_blocked = false;
        if (onu.admin) {
            onu.deact.active = false;
            // Start right away when the ONU is already announcing itself.
            auto seen = pon.last_seen.find(onu.sn);
            if (pon.admin && !onu.disabled && seen != pon.last_seen.end() &&
                now - seen->second < std::chrono::seconds(2))
                start_activation(pon, onu, now);
        } else {
            const bool mid = onu.step != Step::Idle && onu.step != Step::Active;
            if (onu.step != Step::Idle) {
                lose_onu(pon, onu, true);
                start_deact_check(pon, onu, now);
            }
            if (mid) activation_failed(pon, onu, PAI_ACTIVATION_FAIL_ADMIN_DOWN);
        }
        return PAI_STATUS_SUCCESS;
    case PAI_ONU_ATTR_PASSWORD:
        onu.password.assign(a.value.chardata, strnlen(a.value.chardata, PAI_CHARDATA_LEN));
        onu.auth_blocked = false;
        return PAI_STATUS_SUCCESS;
    case PAI_ONU_ATTR_CHANNEL_TERMINATION:
        return set_channel_termination(onu, a.value.oid);
    case PAI_ONU_ATTR_DISABLED:
        if (a.value.booldata != onu.disabled) set_disabled(pon, onu, a.value.booldata);
        return PAI_STATUS_SUCCESS;
    default:
        return a.id < PAI_ATTR_CUSTOM_RANGE_START ? PAI_STATUS_ATTR_NOT_SETTABLE : PAI_STATUS_INVALID_ATTRIBUTE;
    }
}

pai_status_t Driver::get(pai_object_id_t oid, std::uint32_t count, pai_attribute_t* attrs) {
    if (count && !attrs) return PAI_STATUS_INVALID_PARAMETER;
    std::lock_guard lk(mu_);
    for (std::uint32_t i = 0; i < count; ++i)
        if (auto rc = get_one(oid, attrs[i]); rc != PAI_STATUS_SUCCESS) return rc;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::get_one(pai_object_id_t oid, pai_attribute_t& a) {
    auto& v = a.value;
    if (oid == olt_oid_) {
        switch (a.id) {
        case PAI_OLT_ATTR_VENDOR: put_chars(a, "PAI"); return PAI_STATUS_SUCCESS;
        case PAI_OLT_ATTR_MODEL: put_chars(a, "vpai virtual OLT"); return PAI_STATUS_SUCCESS;
        case PAI_OLT_ATTR_MAX_PON_PORTS: v.u32 = cfg_.max_pon_ports; return PAI_STATUS_SUCCESS;
        case PAI_OLT_ATTR_OMCI_FORMAT:
            v.u32 = cfg_.omci_binary ? PAI_OMCI_FORMAT_G988_BINARY : PAI_OMCI_FORMAT_JSON;
            return PAI_STATUS_SUCCESS;
        case PAI_OLT_ATTR_DRIVER_VERSION: put_chars(a, PAI_PROJECT_VERSION); return PAI_STATUS_SUCCESS;
        case PAI_OLT_ATTR_WARM_BOOT: v.booldata = warm_boot_; return PAI_STATUS_SUCCESS;
        case PAI_OLT_ATTR_RECONCILING: v.booldata = reconciling_; return PAI_STATUS_SUCCESS;
        case PAI_OLT_ATTR_MULTICAST_GEM: v.booldata = true; return PAI_STATUS_SUCCESS;
        case VPAI_OLT_ATTR_TRANSPORT: put_chars(a, tr_->describe()); return PAI_STATUS_SUCCESS;
        }
        return PAI_STATUS_INVALID_ATTRIBUTE;
    }
    if (auto it = pons_.find(oid); it != pons_.end()) {
        const auto& p = it->second;
        const auto r = ranges_for(p.tech);
        switch (a.id) {
        case PAI_PON_PORT_ATTR_INDEX: v.u32 = p.index; break;
        case PAI_PON_PORT_ATTR_TECH: v.u32 = p.tech; break;
        case PAI_PON_PORT_ATTR_ADMIN_STATE: v.booldata = p.admin; break;
        case PAI_PON_PORT_ATTR_OPER_STATUS: v.u32 = p.oper; break;
        case PAI_PON_PORT_ATTR_AUTH_MODE: v.u32 = p.auth; break;
        case PAI_PON_PORT_ATTR_ENCRYPTION: v.booldata = p.encryption; break;
        case PAI_PON_PORT_ATTR_KEY_ROTATE_SEC: v.u32 = p.key_rotate_sec; break;
        case PAI_PON_PORT_ATTR_KEEPALIVE_MS: v.u32 = p.keepalive_ms; break;
        case PAI_PON_PORT_ATTR_LOS_THRESHOLD: v.u32 = p.los_threshold; break;
        case PAI_PON_PORT_ATTR_ONU_COUNT: v.u32 = static_cast<std::uint32_t>(p.by_id.size()); break;
        case PAI_PON_PORT_ATTR_MIN_ONU_ID: v.u16 = r.onu_min; break;
        case PAI_PON_PORT_ATTR_MAX_ONU_ID: v.u16 = r.onu_max; break;
        case PAI_PON_PORT_ATTR_MIN_ALLOC_ID: v.u16 = r.alloc_min; break;
        case PAI_PON_PORT_ATTR_MAX_ALLOC_ID: v.u16 = r.alloc_max; break;
        case PAI_PON_PORT_ATTR_MIN_GEM_ID: v.u16 = r.gem_min; break;
        case PAI_PON_PORT_ATTR_MAX_GEM_ID: v.u16 = r.gem_max; break;
        case PAI_PON_PORT_ATTR_SF_THRESHOLD: v.u32 = p.sf_threshold; break;
        case PAI_PON_PORT_ATTR_SD_THRESHOLD: v.u32 = p.sd_threshold; break;
        case PAI_PON_PORT_ATTR_CHANNEL_GROUP: v.oid = p.channel_group; break;
        case PAI_PON_PORT_ATTR_CHANNEL_ID: v.u32 = p.channel_id; break;
        case VPAI_PON_ATTR_TRUNK_FAIL: v.booldata = p.trunk_fail; break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
        return PAI_STATUS_SUCCESS;
    }
    if (auto it = onus_.find(oid); it != onus_.end()) {
        const auto& o = it->second;
        switch (a.id) {
        case PAI_ONU_ATTR_PON_PORT: v.oid = o.parent; break;
        case PAI_ONU_ATTR_SERIAL_NUMBER: v.sn = sn_c(o.sn); break;
        case PAI_ONU_ATTR_ONU_ID: v.u16 = o.id; break;
        case PAI_ONU_ATTR_PASSWORD: put_chars(a, o.password); break;
        case PAI_ONU_ATTR_ADMIN_STATE: v.booldata = o.admin; break;
        case PAI_ONU_ATTR_STATE: v.u32 = o.state; break;
        case PAI_ONU_ATTR_EQD: v.u32 = o.eqd; break;
        case PAI_ONU_ATTR_OMCC_GEM_ID: v.u16 = o.id; break;
        case PAI_ONU_ATTR_POWER_MW: v.u32 = o.power_mw; break;
        case PAI_ONU_ATTR_LAST_FAIL: v.u32 = o.last_fail; break;
        case PAI_ONU_ATTR_CHANNEL_TERMINATION: v.oid = o.preferred_ct; break;
        case PAI_ONU_ATTR_DISABLED: v.booldata = o.disabled; break;
        case PAI_ONU_ATTR_ACTIVE_CHANNEL_TERMINATION:
            v.oid = groups_.count(o.parent) ? groups_.at(o.parent).active : o.pon;
            break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
        return PAI_STATUS_SUCCESS;
    }
    if (auto it = tconts_.find(oid); it != tconts_.end()) {
        const auto& t = it->second;
        switch (a.id) {
        case PAI_TCONT_ATTR_ONU: v.oid = t.onu; break;
        case PAI_TCONT_ATTR_ALLOC_ID: v.u16 = t.alloc; break;
        case PAI_TCONT_ATTR_DBA_PROFILE: v.oid = t.profile; break;
        case PAI_TCONT_ATTR_STATE: v.u32 = t.state; break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
        return PAI_STATUS_SUCCESS;
    }
    if (auto it = gems_.find(oid); it != gems_.end()) {
        const auto& g = it->second;
        switch (a.id) {
        case PAI_GEM_PORT_ATTR_TCONT: v.oid = g.tcont; break;
        case PAI_GEM_PORT_ATTR_GEM_ID: v.u16 = g.gem_id; break;
        case PAI_GEM_PORT_ATTR_DIRECTION: v.u32 = g.direction; break;
        case PAI_GEM_PORT_ATTR_ENCRYPTED: v.booldata = g.encrypted; break;
        case PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT: v.u64 = g.sai_bridge_port; break;
        case PAI_GEM_PORT_ATTR_INTERNAL_TAG: v.u16 = g.internal_tag; break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
        return PAI_STATUS_SUCCESS;
    }
    if (auto it = profiles_.find(oid); it != profiles_.end()) {
        const auto& p = it->second;
        switch (a.id) {
        case PAI_DBA_PROFILE_ATTR_FIXED_BPS: v.u64 = p.fixed; break;
        case PAI_DBA_PROFILE_ATTR_ASSURED_BPS: v.u64 = p.assured; break;
        case PAI_DBA_PROFILE_ATTR_MAX_BPS: v.u64 = p.max; break;
        case PAI_DBA_PROFILE_ATTR_ADDITIONAL: v.u32 = p.additional; break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
        return PAI_STATUS_SUCCESS;
    }
    if (auto it = trxs_.find(oid); it != trxs_.end()) {
        // Synthetic but plausible SFF-8472 style DDM values.
        std::uniform_int_distribution<int> jitter(-64, 64);
        auto& rng = rng_;
        switch (a.id) {
        case PAI_TRANSCEIVER_ATTR_PON_PORT: v.oid = it->second.pon; break;
        case PAI_TRANSCEIVER_ATTR_TEMPERATURE: v.s32 = 45 * 256 + jitter(rng); break;
        case PAI_TRANSCEIVER_ATTR_VOLTAGE: v.u32 = 33000 + jitter(rng); break;
        case PAI_TRANSCEIVER_ATTR_TX_BIAS: v.u32 = 15000 + jitter(rng); break;
        case PAI_TRANSCEIVER_ATTR_TX_POWER: v.s32 = 450 + jitter(rng) / 8; break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
        return PAI_STATUS_SUCCESS;
    }
    if (auto it = groups_.find(oid); it != groups_.end()) return get_group(it->second, a);
    if (auto it = cgroups_.find(oid); it != cgroups_.end()) return get_channel_group(it->second, a);
    if (auto it = flows_.find(oid); it != flows_.end()) return get_flow(it->second, a);
    if (auto it = traps_.find(oid); it != traps_.end()) return get_trap(it->second, a);
    return PAI_STATUS_INVALID_OBJECT_ID;
}

pai_status_t Driver::stats(pai_object_id_t oid, std::uint32_t count, const pai_stat_id_t* ids, std::uint64_t* out) {
    if (count && (!ids || !out)) return PAI_STATUS_INVALID_PARAMETER;
    std::lock_guard lk(mu_);
    auto read = [&](const auto& arr) {
        for (std::uint32_t i = 0; i < count; ++i) {
            if (ids[i] >= arr.size()) return PAI_STATUS_INVALID_PARAMETER;
            out[i] = arr[ids[i]];
        }
        return PAI_STATUS_SUCCESS;
    };
    auto n = [](double v) { return static_cast<std::uint64_t>(v); };
    if (auto it = pons_.find(oid); it != pons_.end()) {
        const auto& p = it->second;
        std::array<std::uint64_t, 12> arr{};
        std::copy(p.stats.begin(), p.stats.end(), arr.begin());
        arr[PAI_PON_PORT_STAT_US_BITS] = n(p.pm.bits);
        arr[PAI_PON_PORT_STAT_US_FEC_CODEWORDS] = n(p.pm.codewords);
        arr[PAI_PON_PORT_STAT_US_FEC_CORRECTED_CODEWORDS] = n(p.pm.corrected_codewords);
        arr[PAI_PON_PORT_STAT_US_FEC_UNCORRECTABLE_CODEWORDS] = n(p.pm.uncorrectable_codewords);
        arr[PAI_PON_PORT_STAT_US_BIP_ERRORS] = n(p.pm.residual_bits);
        arr[PAI_PON_PORT_STAT_US_HEC_ERRORS] = n(p.pm.hec_errors);
        for (std::uint32_t i = 0; i < count; ++i)
            if (ids[i] == PAI_PON_PORT_STAT_US_BIP_ERRORS && p.tech != PAI_PON_TECH_GPON) return PAI_STATUS_NOT_SUPPORTED;
        return read(arr);
    }
    if (auto it = onus_.find(oid); it != onus_.end()) {
        const auto& o = it->second;
        std::array<std::uint64_t, 13> arr{};
        std::copy(o.stats.begin(), o.stats.end(), arr.begin());
        arr[PAI_ONU_STAT_US_BITS] = n(o.pm.bits);
        arr[PAI_ONU_STAT_FEC_CODEWORDS] = n(o.pm.codewords);
        arr[PAI_ONU_STAT_FEC_CORRECTED_CODEWORDS] = n(o.pm.corrected_codewords);
        arr[PAI_ONU_STAT_FEC_UNCORRECTABLE_CODEWORDS] = n(o.pm.uncorrectable_codewords);
        arr[PAI_ONU_STAT_FEC_CORRECTED_SYMBOLS] = n(o.pm.corrected_symbols);
        arr[PAI_ONU_STAT_BIP_ERRORS] = n(o.pm.residual_bits);
        arr[PAI_ONU_STAT_HEC_ERRORS] = n(o.pm.hec_errors);
        const bool gpon = pons_.at(o.pon).tech == PAI_PON_TECH_GPON;
        for (std::uint32_t i = 0; i < count; ++i)
            if (ids[i] == PAI_ONU_STAT_BIP_ERRORS && !gpon) return PAI_STATUS_NOT_SUPPORTED;
        return read(arr);
    }
    if (auto it = tconts_.find(oid); it != tconts_.end()) {
        const std::array<std::uint64_t, 2> arr{it->second.granted_total, it->second.reported_total};
        return read(arr);
    }
    if (auto it = gems_.find(oid); it != gems_.end()) {
        // No data plane: upstream bytes are the granted bytes the ONU had
        // queued; frames are those on the packet path (pkt.upstream /
        // pkt.downstream). Key errors are not modelled.
        const auto& g = it->second;
        const std::array<std::uint64_t, 4> arr{g.us_frames, g.us_bytes, g.ds_frames, g.ds_bytes};
        for (std::uint32_t i = 0; i < count; ++i)
            if (ids[i] == PAI_GEM_PORT_STAT_KEY_ERRORS) return PAI_STATUS_NOT_SUPPORTED;
        return read(arr);
    }
    if (auto it = traps_.find(oid); it != traps_.end()) return read(it->second.stats);
    return PAI_STATUS_INVALID_OBJECT_ID;
}

pai_status_t Driver::capability(pai_object_type_t type, pai_attr_id_t attr, pai_attr_capability_t* cap) {
    if (!cap) return PAI_STATUS_INVALID_PARAMETER;
    *cap = {};
    const auto x = ranges_for(PAI_PON_TECH_XGSPON);
    auto range = [&](std::uint64_t lo, std::uint64_t hi) {
        cap->has_range = true;
        cap->min_value = lo;
        cap->max_value = hi;
    };
    cap->get_implemented = true;
    switch (type) {
    case PAI_OBJECT_TYPE_OLT:
        if (attr > PAI_OLT_ATTR_MULTICAST_GEM && attr != VPAI_OLT_ATTR_TRANSPORT &&
            attr != VPAI_OLT_ATTR_INJECT_COMMAND && attr != VPAI_OLT_ATTR_IMPAIR)
            return PAI_STATUS_INVALID_ATTRIBUTE;
        cap->set_implemented = attr == VPAI_OLT_ATTR_INJECT_COMMAND || attr == VPAI_OLT_ATTR_IMPAIR;
        cap->get_implemented = !cap->set_implemented;
        return PAI_STATUS_SUCCESS;
    case PAI_OBJECT_TYPE_PON_PORT:
        if (attr == VPAI_PON_ATTR_TRUNK_FAIL) {
            cap->set_implemented = true;
            return PAI_STATUS_SUCCESS;
        }
        if (attr > PAI_PON_PORT_ATTR_CHANNEL_ID) return PAI_STATUS_INVALID_ATTRIBUTE;
        cap->create_implemented = (attr <= PAI_PON_PORT_ATTR_LOS_THRESHOLD && attr != PAI_PON_PORT_ATTR_OPER_STATUS) ||
                                  attr >= PAI_PON_PORT_ATTR_SF_THRESHOLD;
        cap->set_implemented = cap->create_implemented && attr >= PAI_PON_PORT_ATTR_ADMIN_STATE &&
                               attr < PAI_PON_PORT_ATTR_CHANNEL_GROUP;
        if (attr == PAI_PON_PORT_ATTR_CHANNEL_ID) range(0, 15);
        if (attr == PAI_PON_PORT_ATTR_INDEX) range(0, cfg_.max_pon_ports - 1);
        if (attr == PAI_PON_PORT_ATTR_SF_THRESHOLD) range(3, 8);
        if (attr == PAI_PON_PORT_ATTR_SD_THRESHOLD) range(4, 10);
        return PAI_STATUS_SUCCESS;
    case PAI_OBJECT_TYPE_ONU:
        if (attr > PAI_ONU_ATTR_DISABLED) return PAI_STATUS_INVALID_ATTRIBUTE;
        cap->create_implemented = (attr >= PAI_ONU_ATTR_SERIAL_NUMBER && attr <= PAI_ONU_ATTR_ADMIN_STATE) ||
                                  attr == PAI_ONU_ATTR_CHANNEL_TERMINATION || attr == PAI_ONU_ATTR_DISABLED;
        cap->set_implemented = attr == PAI_ONU_ATTR_PASSWORD || attr == PAI_ONU_ATTR_ADMIN_STATE ||
                               attr == PAI_ONU_ATTR_CHANNEL_TERMINATION || attr == PAI_ONU_ATTR_DISABLED;
        if (attr == PAI_ONU_ATTR_ONU_ID) range(x.onu_min, x.onu_max);
        return PAI_STATUS_SUCCESS;
    case PAI_OBJECT_TYPE_TCONT:
        if (attr > PAI_TCONT_ATTR_STATE) return PAI_STATUS_INVALID_ATTRIBUTE;
        cap->create_implemented = attr == PAI_TCONT_ATTR_ALLOC_ID || attr == PAI_TCONT_ATTR_DBA_PROFILE;
        cap->set_implemented = attr == PAI_TCONT_ATTR_DBA_PROFILE;
        if (attr == PAI_TCONT_ATTR_ALLOC_ID) range(x.alloc_min, x.alloc_max);
        return PAI_STATUS_SUCCESS;
    case PAI_OBJECT_TYPE_GEM_PORT:
        if (attr > PAI_GEM_PORT_ATTR_INTERNAL_TAG) return PAI_STATUS_INVALID_ATTRIBUTE;
        cap->create_implemented = attr != PAI_GEM_PORT_ATTR_TCONT;
        cap->set_implemented = attr == PAI_GEM_PORT_ATTR_ENCRYPTED || attr == PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT ||
                               attr == PAI_GEM_PORT_ATTR_INTERNAL_TAG;
        if (attr == PAI_GEM_PORT_ATTR_GEM_ID) range(x.gem_min, x.gem_max);
        if (attr == PAI_GEM_PORT_ATTR_INTERNAL_TAG) range(0, 4094);
        return PAI_STATUS_SUCCESS;
    case PAI_OBJECT_TYPE_DBA_PROFILE:
        if (attr > PAI_DBA_PROFILE_ATTR_ADDITIONAL) return PAI_STATUS_INVALID_ATTRIBUTE;
        cap->create_implemented = cap->set_implemented = true;
        return PAI_STATUS_SUCCESS;
    case PAI_OBJECT_TYPE_TRANSCEIVER:
        if (attr > PAI_TRANSCEIVER_ATTR_TX_POWER) return PAI_STATUS_INVALID_ATTRIBUTE;
        cap->create_implemented = attr == PAI_TRANSCEIVER_ATTR_PON_PORT;
        return PAI_STATUS_SUCCESS;
    case PAI_OBJECT_TYPE_PROTECTION_GROUP:
        if (attr > PAI_PROTECTION_GROUP_ATTR_SWITCH_COUNT) return PAI_STATUS_INVALID_ATTRIBUTE;
        cap->create_implemented = attr != PAI_PROTECTION_GROUP_ATTR_ACTIVE_PORT &&
                                  attr != PAI_PROTECTION_GROUP_ATTR_SWITCH_COUNT;
        cap->set_implemented = cap->create_implemented && attr >= PAI_PROTECTION_GROUP_ATTR_REVERTIVE;
        if (attr == PAI_PROTECTION_GROUP_ATTR_COMMAND) range(0, PAI_PROTECTION_COMMAND_MANUAL_SWITCH);
        return PAI_STATUS_SUCCESS;
    case PAI_OBJECT_TYPE_CHANNEL_GROUP:
        return attr > PAI_CHANNEL_GROUP_ATTR_ONU_COUNT ? PAI_STATUS_INVALID_ATTRIBUTE : PAI_STATUS_SUCCESS;
    case PAI_OBJECT_TYPE_FLOW:
        if (attr > PAI_FLOW_ATTR_ADMIN_STATE) return PAI_STATUS_INVALID_ATTRIBUTE;
        cap->create_implemented = attr != PAI_FLOW_ATTR_GEM_PORT;
        cap->set_implemented = attr == PAI_FLOW_ATTR_ADMIN_STATE;
        if (attr == PAI_FLOW_ATTR_DIRECTION) range(0, PAI_FLOW_DIRECTION_DOWNSTREAM);
        if (attr == PAI_FLOW_ATTR_VLAN_ACTION) range(0, PAI_FLOW_VLAN_ACTION_TRANSLATE);
        return PAI_STATUS_SUCCESS;
    case PAI_OBJECT_TYPE_TRAP:
        if (attr > PAI_TRAP_ATTR_ADMIN_STATE) return PAI_STATUS_INVALID_ATTRIBUTE;
        cap->create_implemented = attr != PAI_TRAP_ATTR_SCOPE;
        cap->set_implemented = attr >= PAI_TRAP_ATTR_ACTION;
        if (attr == PAI_TRAP_ATTR_ACTION) range(0, PAI_TRAP_ACTION_DROP);
        return PAI_STATUS_SUCCESS;
    default:
        return PAI_STATUS_NOT_SUPPORTED;
    }
}

namespace {
// Marks the requests the driver sends itself to fetch a MIB upload; the
// simulator echoes trace_id.
const char* const kUploadTrace = "vpai.mib-upload";
}  // namespace

pai_status_t Driver::omci_send(pai_object_id_t oid, const std::uint8_t* data, std::uint32_t len) {
    if (!data || !len) return PAI_STATUS_INVALID_PARAMETER;
    pai_status_t rc = PAI_STATUS_SUCCESS;
    {
        std::lock_guard lk(mu_);
        auto it = onus_.find(oid);
        if (it == onus_.end()) return PAI_STATUS_INVALID_OBJECT_ID;
        auto& onu = it->second;
        if (onu.step != Step::Active) return PAI_STATUS_UNINITIALIZED;
        auto& pon = pons_.at(onu.pon);
        if (cfg_.omci_binary) {
            rc = omci_send_binary(pon, onu, data, len);
        } else {
            json msg = json::parse(data, data + len, nullptr, false);
            if (!msg.is_object()) return PAI_STATUS_INVALID_PARAMETER;
            omci_to_sim(pon, onu, std::move(msg));
        }
        if (rc == PAI_STATUS_SUCCESS) {
            ++onu.stats[PAI_ONU_STAT_OMCI_TX];
            ++pon.stats[PAI_PON_PORT_STAT_OMCI_TX];
        }
    }
    flush();
    return rc;
}

void Driver::omci_to_sim(PonObj& pon, OnuObj& onu, json msg) {
    msg["olt"] = cfg_.olt_id;
    msg["pon"] = wire_index(pon);
    msg["onu"] = onu.id;
    if (!msg.contains("ts")) msg["ts"] = now_rfc3339();
    tr_->send(topic::kOmciDs, cfg_.olt_id + "/" + std::to_string(wire_index(pon)) + "/" + std::to_string(onu.id),
              msg.dump());
}

void Driver::omci_to_app(PonObj& pon, OnuObj& onu, std::vector<std::uint8_t> frame) {
    ++onu.stats[PAI_ONU_STAT_OMCI_RX];
    ++pon.stats[PAI_PON_PORT_STAT_OMCI_RX];
    pai_notification_t n{};
    n.type = PAI_NOTIFICATION_OMCI_RX;
    n.pon_port = pon.oid;
    n.object = onu.oid;
    notify(n, std::string(frame.begin(), frame.end()));
}

pai_status_t Driver::omci_send_binary(PonObj& pon, OnuObj& onu, const std::uint8_t* data, std::uint32_t len) {
    omci::DecodeError err{};
    auto req = omci::decode_request(data, len, &err);
    if (!req) return err == omci::DecodeError::Device ? PAI_STATUS_NOT_SUPPORTED : PAI_STATUS_INVALID_PARAMETER;
    auto& up = onu.upload;
    switch (req->op) {
    case omci::kMibUpload:
        up = OmciUpload{};
        up.fetching = true;
        up.tci = req->tci;
        req->envelope["trace_id"] = kUploadTrace;
        break;
    case omci::kMibUploadNext: {
        // Served from the fetched MIB; out of range (or before the upload
        // response) yields an empty entry.
        omci::Contents c{};
        if (!up.fetching && req->seq < up.chunks.size()) c = up.chunks[req->seq];
        omci_to_app(pon, onu, omci::response(req->tci, omci::kMibUploadNext, req->cls, req->instance, c));
        return PAI_STATUS_SUCCESS;
    }
    default:
        break;
    }
    omci_to_sim(pon, onu, std::move(req->envelope));
    return PAI_STATUS_SUCCESS;
}

void Driver::on_upload_part(PonObj& pon, OnuObj& onu, const json& msg) {
    auto& up = onu.upload;
    if (!up.fetching) return;
    const auto finish = [&] {
        up.fetching = false;
        up.chunks = omci::upload_chunks(up.instances);
        omci::Contents c{};
        c[0] = static_cast<std::uint8_t>(up.chunks.size() >> 8);
        c[1] = static_cast<std::uint8_t>(up.chunks.size());
        omci_to_app(pon, onu, omci::response(up.tci, omci::kMibUpload, 2, 0, c));
    };
    if (msg.value("op", 0) == omci::kMibUpload) {
        up.expected = msg.value("extra", json::object()).value("upload_count", 0u);
        if (msg.value("result", 0) != 0 || up.expected == 0) return finish();
        for (std::size_t i = 0; i < up.expected; ++i)
            omci_to_sim(pon, onu,
                        json{{"tci", 0}, {"op", omci::kMibUploadNext}, {"device_id", omci::kBaselineDevice},
                             {"class", 2}, {"instance", 0}, {"trace_id", kUploadTrace}});
        return;
    }
    if (msg.value("op", 0) != omci::kMibUploadNext) return;
    if (msg.value("result", 0) == 0) up.instances.push_back(msg);
    else up.expected = up.instances.size();  // the ONU ran out early
    if (up.instances.size() >= up.expected) finish();
}

// ---------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------

PonObj* Driver::pon_by_index(std::uint32_t index) {
    for (auto& [_, p] : pons_)
        if (p.index == index) return &p;
    return nullptr;
}

OnuObj* Driver::onu_on(PonObj& pon, std::uint16_t id) {
    auto it = pon.by_id.find(id);
    return it == pon.by_id.end() ? nullptr : &onus_.at(it->second);
}

std::uint8_t Driver::send_ploam(PonObj& pon, std::uint16_t onu, std::uint8_t msg, const std::string& kind,
                                json data) {
    PloamFrame f;
    f.direction = "ds";
    f.pon = static_cast<std::uint8_t>(wire_index(pon));
    f.onu = onu;
    f.olt = cfg_.olt_id;
    f.tech = tech_name(pon.tech);
    f.msg_id = msg;
    f.name = ds_name(msg);
    if (++pon.seq == 0) pon.seq = 1;
    f.seq = pon.seq;
    f.kind = kind;
    f.data = std::move(data);
    tr_->send(topic::kPloamDs, cfg_.olt_id, encode_ploam(f));
    ++pon.stats[PAI_PON_PORT_STAT_DS_PLOAM_TX];
    return f.seq;
}

void Driver::worker() {
    std::vector<Message> batch;
    while (!stopping_) {
        batch.clear();
        tr_->poll(10, batch);
        {
            std::lock_guard lk(mu_);
            const auto now = Clock::now();
            for (const auto& m : batch) handle(m, now);
            poll_switch_ports();
            timers(now);
        }
        flush();
    }
}

bool Driver::foreign_key(const std::string& key) const {
    // Upstream keys are "<olt>" or "<olt>/<pon>/<onu>"; an empty key carries no routing.
    if (key.empty() || cfg_.olt_id.empty()) return false;
    const auto& id = cfg_.olt_id;
    return key.compare(0, id.size(), id) != 0 || (key.size() > id.size() && key[id.size()] != '/');
}

void Driver::handle(const Message& m, Clock::time_point now) {
    if (m.topic != topic::kCommands && foreign_key(m.key)) return;
    if (m.topic == topic::kPloamUs) {
        if (auto f = decode_ploam(m.value); f && (f->olt.empty() || f->olt == cfg_.olt_id)) on_ploam(*f, now);
    } else if (m.topic == topic::kOmciUs) {
        on_omci(m.value, now);
    } else if (m.topic == topic::kDbaSr) {
        on_sr(m.value, now);
    } else if (m.topic == topic::kCommands) {
        on_command(m.value);
    } else if (m.topic == topic::kPacketUs) {
        on_packet(m.value, now);
    }
}

void Driver::on_ploam(const PloamFrame& f, Clock::time_point now) {
    auto* rx = rx_port(f.pon);
    if (!rx) return;
    if (f.msg_id == us::kSerialNumberOnu) {
        on_serial_number(*rx, f, now);
        return;
    }
    PonObj* pon = rx;
    auto* onu = onu_rx(*rx, f.onu, pon);
    if (!pon->admin || upstream_blocked(*pon)) return;
    ++pon->stats[PAI_PON_PORT_STAT_US_PLOAM_RX];
    if (!onu) return;
    if (onu->step == Step::Idle) {
        if (onu->deact.active) onu->last_rx = now;
        return;
    }
    onu->last_rx = now;
    ++onu->stats[PAI_ONU_STAT_PLOAM_RX];
    switch (f.msg_id) {
    case us::kAcknowledge: on_ack(*pon, *onu, f, now); break;
    case us::kRegistration: on_registration(*pon, *onu, f, now); break;
    case us::kPowerConsumptionReport: onu->power_mw = f.data.value("power_mw", 0u); break;
    default: break;
    }
}

void Driver::on_serial_number(PonObj& rx, const PloamFrame& f, Clock::time_point now) {
    auto sn = sn_from_json(f.data.value("sn", json()));
    auto* port = sn ? sn_port(rx, *sn) : &rx;
    if (!port || !port->admin || upstream_blocked(*port)) return;
    auto& pon = *port;
    ++pon.stats[PAI_PON_PORT_STAT_US_PLOAM_RX];
    ++pon.stats[PAI_PON_PORT_STAT_SN_RX];
    if (!sn) return;
    pon.last_seen[*sn] = now;
    auto it = pon.by_sn.find(*sn);
    if (it == pon.by_sn.end()) {
        auto& last = pon.discovered_at[*sn];
        if (last != Clock::time_point{} && now - last < milliseconds(cfg_.discovery_holdoff_ms)) return;
        last = now;
        pai_notification_t n{};
        n.type = PAI_NOTIFICATION_ONU_DISCOVERED;
        n.pon_port = pon.oid;
        n.data.onu_discovered.sn = sn_c(*sn);
        n.data.onu_discovered.us_line_rate = f.data.value<std::uint8_t>("us_line_rate", 0);
        notify(n);
        return;
    }
    auto& onu = onus_.at(it->second);
    if (onu.step == Step::Active) {
        // An operational ONU restarting activation lost its downstream: treat
        // it as LOBi, then let the normal activation path bring it back.
        if (cfg_.trace)
            std::fprintf(stderr, "vpai: %s announced its serial number while operational\n",
                         sn_to_string(onu.sn).c_str());
        lose_onu(pon, onu, false);
    }
    if (!onu.admin || onu.auth_blocked || onu.disabled || onu.step != Step::Idle) return;
    if (onu.state == PAI_ONU_STATE_O1) set_state(onu, PAI_ONU_STATE_O2);
    start_activation(pon, onu, now);
}

void Driver::start_activation(PonObj& pon, OnuObj& onu, Clock::time_point now) {
    onu.step = Step::WaitAssignAck;
    onu.retries = 0;
    send_step(pon, onu, now);
}

void Driver::send_step(PonObj& pon, OnuObj& onu, Clock::time_point now) {
    onu.deadline = now + milliseconds(cfg_.step_timeout_ms);
    switch (onu.step) {
    case Step::WaitAssignAck:
        send_ploam(pon, kBroadcastOnuId, ds::kAssignOnuId, "assign_onu_id",
                   json{{"sn", sn_to_json(onu.sn)}, {"assigned_onu", onu.id}});
        break;
    case Step::WaitRegistration:
        send_ploam(pon, onu.id, ds::kRequestRegistration, "request_registration", json::object());
        break;
    case Step::Tuning:
        send_ploam(pon, onu.id, ds::kTuningControl, "tuning_control",
                   json{{"operation_code", tuning::kRequest}, {"target_channel_id", pons_.at(onu.tune_to).channel_id}});
        break;
    case Step::WaitRangingAck:
    case Step::Reranging:
    case Step::TuneRanging:
        onu.eqd = eqd_for(onu);
        send_ploam(pon, onu.id, ds::kRangingTime, "ranging_time",
                   json{{"equalization_delay", onu.eqd}, {"delay_kind", 1}, {"delay_sign", 0}});
        break;
    default:
        break;
    }
}

void Driver::on_ack(PonObj& pon, OnuObj& onu, const PloamFrame& f, Clock::time_point now) {
    const auto acked = f.data.value<std::uint8_t>("ack_msg_id", 0);
    const auto seq = f.data.value<std::uint8_t>("ack_seq", 0);
    if (acked == ds::kAssignOnuId && onu.step == Step::WaitAssignAck) {
        set_state(onu, PAI_ONU_STATE_O4);
        onu.step = pon.auth == PAI_AUTH_MODE_PASSWORD ? Step::WaitRegistration : Step::WaitRangingAck;
        onu.retries = 0;
        send_step(pon, onu, now);
    } else if (acked == ds::kRangingTime && onu.step == Step::WaitRangingAck) {
        become_active(pon, onu, now);
    } else if (acked == ds::kRangingTime && onu.step == Step::Reranging) {
        finish_rerange(pon, onu, now);
    } else if (acked == ds::kTuningControl && onu.step == Step::Tuning) {
        tuning_acked(pon, onu, now);
    } else if (acked == ds::kRangingTime && onu.step == Step::TuneRanging) {
        tuning_done(pon, onu, now);
    } else if (acked == ds::kAssignAllocId) {
        for (auto toid : onu.tconts) {
            auto& t = tconts_.at(toid);
            if (t.ack_pending && t.ack_seq == seq) {
                t.ack_pending = false;
                set_tcont_state(onu, t, PAI_TCONT_STATE_ASSIGNED);
            }
        }
    } else if (acked == ds::kKeyControl && seq == onu.key_seq && onu.key_seq != 0) {
        onu.key_seq = 0;
        ++onu.stats[PAI_ONU_STAT_KEY_ROTATIONS];
        pai_notification_t n{};
        n.type = PAI_NOTIFICATION_KEY_ROTATED;
        n.pon_port = pon.oid;
        n.object = onu.oid;
        n.data.key_rotated.key_index = onu.key_index;
        notify(n);
    }
}

void Driver::on_registration(PonObj& pon, OnuObj& onu, const PloamFrame& f, Clock::time_point now) {
    if (onu.step != Step::WaitRegistration) return;
    const std::string got = trim_reg_id(f.data.value("reg_id", json()));
    if (got != onu.password) {
        set_alarm(onu, PAI_ONU_ALARM_AUTH_FAIL, true);
        onu.auth_blocked = true;
        lose_onu(pon, onu, true);
        activation_failed(pon, onu, PAI_ACTIVATION_FAIL_AUTH);
        return;
    }
    set_alarm(onu, PAI_ONU_ALARM_AUTH_FAIL, false);
    onu.step = Step::WaitRangingAck;
    onu.retries = 0;
    send_step(pon, onu, now);
}

void Driver::activation_failed(PonObj& pon, OnuObj& onu, pai_activation_fail_t why) {
    onu.last_fail = why;
    pai_notification_t n{};
    n.type = PAI_NOTIFICATION_ONU_ACTIVATION_FAILED;
    n.pon_port = pon.oid;
    n.object = onu.oid;
    n.data.activation_failed.reason = why;
    notify(n);
}

void Driver::become_active(PonObj& pon, OnuObj& onu, Clock::time_point now) {
    onu.step = Step::Active;
    onu.last_rx = now;
    onu.last_probe = now;
    onu.missed = 0;
    onu.next_probe = now + milliseconds(pon.keepalive_ms);
    onu.last_fail = PAI_ACTIVATION_FAIL_NONE;
    ++onu.stats[PAI_ONU_STAT_ACTIVATIONS];
    set_state(onu, PAI_ONU_STATE_O5);
    set_alarm(onu, PAI_ONU_ALARM_SUF, false);
    set_alarm(onu, PAI_ONU_ALARM_LOS, false);
    set_alarm(onu, PAI_ONU_ALARM_DYING_GASP, false);
    set_alarm(onu, PAI_ONU_ALARM_DF, false);
    onu.deact.active = false;
    for (auto toid : onu.tconts) assign_alloc(pon, onu, tconts_.at(toid), now);
    if (pon.encryption) rotate_key(pon, onu);
    if (onu.preferred_ct && onu.preferred_ct != pon.oid) {
        auto& to = pons_.at(onu.preferred_ct);
        if (to.admin && !to.trunk_fail) start_tuning(pon, onu, to, now);
    }
}

void Driver::lose_onu(PonObj& pon, OnuObj& onu, bool send_deactivate) {
    const bool was_active = onu.step == Step::Active;
    if (cfg_.trace && was_active) std::fprintf(stderr, "vpai: %s lost\n", sn_to_string(onu.sn).c_str());
    if (onu.step == Step::Tuning || onu.step == Step::TuneRanging) {
        const auto from = onu.tune_from;
        onu.tune_from = onu.tune_to = 0;
        notify_tuned(onu, from, false);
    }
    // Also while waiting for the Assign_ONU-ID ack: the ONU may hold the ID
    // with its ack lost, and would otherwise sit in O3 without re-announcing.
    if (send_deactivate && onu.step != Step::Idle) deactivate(pon, onu);
    onu.step = Step::Idle;
    onu.key_seq = 0;
    onu.sd = onu.sf = {};
    set_alarm(onu, PAI_ONU_ALARM_SD, false);
    set_alarm(onu, PAI_ONU_ALARM_SF, false);
    if (was_active && onu.admin && pon.admin && !onu.disabled) {
        set_alarm(onu, PAI_ONU_ALARM_LOS, true);
        ++onu.stats[PAI_ONU_STAT_LOS_EVENTS];
    }
    for (auto toid : onu.tconts) {
        auto& t = tconts_.at(toid);
        t.ack_pending = false;
        t.pending_bytes = 0;
        set_tcont_state(onu, t, PAI_TCONT_STATE_PENDING);
    }
    set_state(onu, onu.disabled ? PAI_ONU_STATE_O7 : PAI_ONU_STATE_O1);
}

void Driver::set_disabled(PonObj& pon, OnuObj& onu, bool disabled) {
    onu.disabled = disabled;
    send_ploam(pon, kBroadcastOnuId, ds::kDisableSerialNumber, "disable_serial_number",
               json{{"sn", sn_to_json(onu.sn)}, {"action", disabled ? 0xFF : 0x00}});
    if (!disabled) {
        set_state(onu, PAI_ONU_STATE_O1);
        return;
    }
    const bool mid = onu.step != Step::Idle && onu.step != Step::Active;
    lose_onu(pon, onu, false);
    onu.deact.active = false;
    if (mid) activation_failed(pon, onu, PAI_ACTIVATION_FAIL_ADMIN_DOWN);
}

void Driver::assign_alloc(PonObj& pon, OnuObj& onu, TcontObj& t, Clock::time_point now) {
    t.ack_seq = send_ploam(pon, onu.id, ds::kAssignAllocId, "assign_alloc_id",
                           json{{"alloc_id", t.alloc}, {"alloc_type", 1}});
    t.ack_pending = true;
    t.deadline = now + milliseconds(cfg_.step_timeout_ms);
}

void Driver::rotate_key(PonObj& pon, OnuObj& onu) {
    onu.key_index ^= 1;
    onu.key_seq = send_ploam(pon, onu.id, ds::kKeyControl, "key_control",
                             json{{"key_index", onu.key_index}, {"action", 0}});
}

// ---------------------------------------------------------------------------
// Physical layer
// ---------------------------------------------------------------------------

namespace {
// Pre-FEC BER a rogue transmitter adds to the other ONUs' bursts.
constexpr double kRogueInterference = 1e-6;
// Deactivate_ONU-ID rounds before DFi (G.984.3).
constexpr int kDeactivateAttempts = 3;
}  // namespace

void Driver::deactivate(PonObj& pon, OnuObj& onu) {
    if (auto it = impair_.find(onu.sn); it != impair_.end() && it->second.ignore_deactivate) {
        if (++pon.seq == 0) pon.seq = 1;  // sent, but the ONU does not act on it
        ++pon.stats[PAI_PON_PORT_STAT_DS_PLOAM_TX];
        return;
    }
    send_ploam(pon, onu.id, ds::kDeactivateOnuId, "deactivate_onu_id", json{{"mode", 0}});
}

void Driver::start_deact_check(PonObj& pon, OnuObj& onu, Clock::time_point now) {
    onu.deact.active = true;
    onu.deact.sent = 1;
    onu.deact.probe = now;
    onu.deact.deadline = now + milliseconds(cfg_.step_timeout_ms);
    send_ploam(pon, onu.id, ds::kPowerInquiry, "power_inquiry", json::object());
}

void Driver::deact_check(PonObj& pon, OnuObj& onu, Clock::time_point now) {
    if (onu.last_rx < onu.deact.probe) {  // quiet: deactivated
        onu.deact.active = false;
        set_alarm(onu, PAI_ONU_ALARM_DF, false);
        return;
    }
    if (++onu.deact.sent > kDeactivateAttempts) set_alarm(onu, PAI_ONU_ALARM_DF, true);
    deactivate(pon, onu);
    send_ploam(pon, onu.id, ds::kPowerInquiry, "power_inquiry", json::object());
    onu.deact.probe = now;
    const bool df = onu.alarms & (1u << PAI_ONU_ALARM_DF);
    onu.deact.deadline = now + milliseconds(df ? pon.keepalive_ms : cfg_.step_timeout_ms);
}

void Driver::run_phy(PonObj& pon) {
    std::vector<OnuObj*> active;
    bool rogue = false;
    for (auto& [sn, oid] : pon.by_sn) {
        auto& onu = onus_.at(oid);
        auto it = impair_.find(sn);
        const bool r = it != impair_.end() && it->second.rogue;
        set_alarm(onu, PAI_ONU_ALARM_ROGUE, r);
        rogue |= r;
        if (onu.step == Step::Active) active.push_back(&onu);
    }
    if (active.empty()) return;
    // Every ONU fills its share of the upstream frame (idle XGEM / GEM frames
    // when it has no data).
    const double bits = us_line_rate_bps(pon.tech) * cfg_.dba_cycle_ms / 1000.0 / active.size();
    for (auto* onu : active) {
        auto it = impair_.find(onu->sn);
        const bool self_rogue = it != impair_.end() && it->second.rogue;
        const double ber = (it != impair_.end() ? it->second.ber : 0) + (rogue && !self_rogue ? kRogueInterference : 0);
        const auto pm = phy::receive(pon.tech, bits, ber);
        onu->pm += pm;
        pon.pm += pm;
        const double errors = pm.detected_errors();
        if (onu->sf.add(bits, errors, pon.sf_threshold)) set_alarm(*onu, PAI_ONU_ALARM_SF, onu->sf.raised);
        if (onu->sd.add(bits, errors, pon.sd_threshold)) set_alarm(*onu, PAI_ONU_ALARM_SD, onu->sd.raised);
    }
}

pai_status_t Driver::set_impair(const pai_u8_list_t& v) {
    if (!v.list) return PAI_STATUS_INVALID_ATTR_VALUE;
    json j = json::parse(v.list, v.list + v.count, nullptr, false);
    if (!j.is_object()) return PAI_STATUS_INVALID_ATTR_VALUE;
    auto sn = sn_from_json(j.value("sn", json()));
    if (!sn) return PAI_STATUS_INVALID_ATTR_VALUE;
    Impair e = impair_.count(*sn) ? impair_.at(*sn) : Impair{};
    if (j.contains("ber")) {
        if (!j["ber"].is_number() || j["ber"].get<double>() < 0 || j["ber"].get<double>() > 0.5)
            return PAI_STATUS_INVALID_ATTR_VALUE;
        e.ber = j["ber"].get<double>();
    }
    for (auto [key, field] : {std::pair{"rogue", &Impair::rogue}, {"ignore_deactivate", &Impair::ignore_deactivate}}) {
        if (!j.contains(key)) continue;
        if (!j[key].is_boolean()) return PAI_STATUS_INVALID_ATTR_VALUE;
        e.*field = j[key].get<bool>();
    }
    if (e.ber == 0 && !e.rogue && !e.ignore_deactivate) impair_.erase(*sn);
    else impair_[*sn] = e;
    return PAI_STATUS_SUCCESS;
}

void Driver::timers(Clock::time_point now) {
    if (reconciling_ && cfg_.reconcile_window_ms > 0 && now >= reconcile_deadline_) end_reconcile_locked();
    for (auto& [_, g] : groups_) group_timers(g, now);
    for (auto& [_, pon] : pons_) {
        if (!pon.admin || standby(pon)) continue;
        const bool hold = switch_pending(pon);
        const bool beacon = !pon.channel_group || default_ct(cgroups_.at(pon.channel_group)) == &pon;
        if (beacon && now >= pon.next_beacon) {
            send_ploam(pon, kBroadcastOnuId, ds::kBurstProfile, "burst_profile",
                       json{{"profile_index", 0}, {"speed_bit", 1}});
            pon.next_beacon = now + milliseconds(cfg_.beacon_ms);
        }
        if (now >= pon.next_dba) {
            run_phy(pon);
            run_dba(pon, now);
            pon.next_dba = now + milliseconds(cfg_.dba_cycle_ms);
        }
        const bool rotate = pon.encryption && pon.key_rotate_sec && now >= pon.next_key_rotate;
        if (rotate) pon.next_key_rotate = now + std::chrono::seconds(pon.key_rotate_sec);

        // Tuning moves ONUs between ports, so walk a copy.
        std::vector<pai_object_id_t> ids;
        for (const auto& [_, oid] : pon.by_id) ids.push_back(oid);
        for (auto oid : ids) {
            auto& onu = onus_.at(oid);
            if (onu.pon != pon.oid) continue;
            switch (onu.step) {
            case Step::Idle:
                if (onu.deact.active && now >= onu.deact.deadline) deact_check(pon, onu, now);
                break;
            case Step::WaitAssignAck:
            case Step::WaitRegistration:
            case Step::WaitRangingAck:
            case Step::Reranging:
            case Step::Tuning:
            case Step::TuneRanging:
                if (now < onu.deadline) break;
                if (++onu.retries <= cfg_.step_retries) {
                    send_step(pon, onu, now);
                } else if (onu.step == Step::Tuning || onu.step == Step::TuneRanging) {
                    tuning_failed(pon, onu, now);
                } else {
                    set_alarm(onu, PAI_ONU_ALARM_SUF, true);
                    lose_onu(pon, onu, true);
                    activation_failed(pon, onu, PAI_ACTIVATION_FAIL_TIMEOUT);
                }
                break;
            case Step::Active:
                // Signal fail on the active port of a group: the switchover,
                // not per-ONU LOS, handles it.
                if (hold) break;
                for (auto toid : onu.tconts) {
                    auto& t = tconts_.at(toid);
                    if (t.ack_pending && now >= t.deadline) assign_alloc(pon, onu, t, now);
                }
                if (rotate) rotate_key(pon, onu);
                if (now >= onu.next_probe) {
                    onu.missed = onu.last_rx < onu.last_probe ? onu.missed + 1 : 0;
                    if (onu.missed >= pon.los_threshold) {
                        if (cfg_.trace)
                            std::fprintf(stderr, "vpai: %s missed %d keepalives, last heard %lld ms ago\n",
                                         sn_to_string(onu.sn).c_str(), onu.missed,
                                         static_cast<long long>(
                                             std::chrono::duration_cast<milliseconds>(now - onu.last_rx).count()));
                        lose_onu(pon, onu, true);
                        break;
                    }
                    send_ploam(pon, onu.id, ds::kPowerInquiry, "power_inquiry", json::object());
                    onu.last_probe = now;
                    onu.next_probe = now + milliseconds(pon.keepalive_ms);
                }
                break;
            }
        }
    }
}

// Three-pass CIR/PIR allocator: fixed, then assured (bounded by demand), then
// non-assured / best-effort water filling up to max_bps.
void Driver::run_dba(PonObj& pon, Clock::time_point) {
    struct Row {
        TcontObj* t;
        OnuObj* onu;
        const ProfileObj* p;
        std::uint64_t grant = 0;
        std::uint64_t cap = 0;
    };
    static const ProfileObj kDefault{0, 0, 0, 1'000'000'000ull, PAI_DBA_ADDITIONAL_BEST_EFFORT, 0};
    const double cycle_s = cfg_.dba_cycle_ms / 1000.0;
    auto bytes = [&](std::uint64_t bps) { return static_cast<std::uint64_t>(bps * cycle_s / 8); };
    std::uint64_t budget = static_cast<std::uint64_t>(us_line_rate_bps(pon.tech) * cycle_s / 8 * 0.9);

    std::vector<Row> rows;
    for (auto& [_, oid] : pon.by_id) {
        auto& onu = onus_.at(oid);
        if (onu.step != Step::Active) continue;
        for (auto toid : onu.tconts) {
            auto& t = tconts_.at(toid);
            if (t.state != PAI_TCONT_STATE_ASSIGNED) continue;
            const ProfileObj* p = t.profile ? &profiles_.at(t.profile) : &kDefault;
            rows.push_back({&t, &onu, p, 0, std::min(bytes(p->max), t.pending_bytes + bytes(p->fixed))});
        }
    }
    if (rows.empty()) return;
    ++pon.dba_cycle;
    ++pon.stats[PAI_PON_PORT_STAT_DBA_CYCLES];

    auto give = [&](Row& r, std::uint64_t want) {
        const auto g = std::min({want, budget, r.cap - r.grant});
        r.grant += g;
        budget -= g;
    };
    for (auto& r : rows) give(r, bytes(r.p->fixed));
    for (auto& r : rows) give(r, std::min(bytes(r.p->assured), r.t->pending_bytes));
    for (auto cls : {PAI_DBA_ADDITIONAL_NON_ASSURED, PAI_DBA_ADDITIONAL_BEST_EFFORT}) {
        for (int round = 0; round < 4 && budget > 0; ++round) {
            std::size_t hungry = 0;
            for (auto& r : rows) hungry += r.p->additional == cls && r.grant < r.cap;
            if (!hungry) break;
            const auto share = std::max<std::uint64_t>(budget / hungry, 1);
            for (auto& r : rows)
                if (r.p->additional == cls && r.grant < r.cap) give(r, share);
        }
    }

    const std::string ts = now_rfc3339();
    json entries = json::array();
    for (auto& r : rows) {
        r.t->granted_total += r.grant;
        std::vector<GemObj*> us;
        for (auto g : r.t->gems)
            if (gems_.at(g).direction == PAI_GEM_DIRECTION_BIDIRECTIONAL) us.push_back(&gems_.at(g));
        if (const auto sent = std::min(r.grant, r.t->pending_bytes); sent && !us.empty()) {
            for (std::size_t i = 0; i < us.size(); ++i)
                us[i]->us_bytes += sent / us.size() + (i < sent % us.size());
        }
        entries.push_back({{"olt", cfg_.olt_id},
                           {"pon", wire_index(pon)},
                           {"onu", r.onu->id},
                           {"alloc_id", r.t->alloc},
                           {"ts", ts},
                           {"cycle", pon.dba_cycle},
                           {"bytes", r.grant},
                           {"bps", static_cast<std::uint64_t>(r.grant * 8 / cycle_s)},
                           {"bytes_pending", r.t->pending_bytes},
                           {"reason", "vpai"}});
        r.t->pending_bytes = 0;
    }
    json batch = {{"olt", cfg_.olt_id}, {"pon", wire_index(pon)}, {"ts", ts}, {"cycle", pon.dba_cycle},
                  {"entries", entries}};
    tr_->send(topic::kDbaGrants, cfg_.olt_id + "/" + std::to_string(wire_index(pon)), batch.dump());
}

void Driver::on_omci(const std::string& text, Clock::time_point now) {
    if (text.empty() || text.front() != '{') return;  // GEM/TC framing shims are not supported
    json msg = json::parse(text, nullptr, false);
    auto r = routing_of(msg);
    if (!r || (!r->olt.empty() && r->olt != cfg_.olt_id)) return;
    auto* rx = rx_port(r->pon);
    if (!rx) return;
    PonObj* pon = rx;
    auto* onu = onu_rx(*rx, r->onu, pon);
    if (upstream_blocked(*pon) || !onu || onu->step != Step::Active) return;
    onu->last_rx = now;
    if (!cfg_.omci_binary) return omci_to_app(*pon, *onu, std::vector<std::uint8_t>(text.begin(), text.end()));
    if (msg.value("trace_id", "") == kUploadTrace) return on_upload_part(*pon, *onu, msg);
    omci_to_app(*pon, *onu, omci::encode_upstream(msg));
}

void Driver::on_sr(const std::string& text, Clock::time_point now) {
    json sr = json::parse(text, nullptr, false);
    auto r = routing_of(sr);
    if (!r || (!r->olt.empty() && r->olt != cfg_.olt_id)) return;
    auto* rx = rx_port(r->pon);
    if (!rx) return;
    PonObj* pon = rx;
    auto* onu = onu_rx(*rx, r->onu, pon);
    if (upstream_blocked(*pon) || !onu || onu->step != Step::Active) return;
    onu->last_rx = now;
    const auto entries = sr.value("entries", json::array());
    for (const auto& e : entries) {
        const auto alloc = e.value<std::uint16_t>("alloc_id", 0);
        const auto pending = e.value<std::uint64_t>("bytes_pending", 0);
        auto it = pon->alloc_ids.find(alloc);
        if (it == pon->alloc_ids.end()) continue;
        auto& t = tconts_.at(it->second);
        if (t.onu != onu->oid) continue;
        t.pending_bytes = pending;
        t.reported_total += pending;
    }
}

void Driver::on_command(const std::string& text) {
    json cmd = json::parse(text, nullptr, false);
    if (!cmd.is_object() || cmd.value("olt", cfg_.olt_id) != cfg_.olt_id) return;
    if (cmd.value("kind", "") != "onu_power_off") return;
    // A powering-down ONU emits dying gasp before it goes dark; the simulator
    // does not model that frame, so the virtual chip derives DGi from the event.
    auto* pon = rx_port(cmd.value<std::uint8_t>("pon", 0));
    OnuObj* onu = nullptr;
    if (auto sn = sn_from_json(cmd.value("sn", json())); sn && *sn != Sn{}) {
        for (auto& [_, p] : pons_)
            if (auto it = p.by_sn.find(*sn); it != p.by_sn.end()) onu = &onus_.at(it->second);
    } else if (pon) {
        PonObj* on = pon;
        onu = onu_rx(*pon, cmd.value<std::uint16_t>("onu", 0), on);
    }
    if (onu && onu->step == Step::Active) set_alarm(*onu, PAI_ONU_ALARM_DYING_GASP, true);
}

}  // namespace vpai
