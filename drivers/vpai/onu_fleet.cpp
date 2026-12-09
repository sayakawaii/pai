// SPDX-License-Identifier: Apache-2.0
#include "onu_fleet.h"

#include <algorithm>
#include <cstdio>

#include "omci_codec.h"

namespace vpai {
namespace {

using std::chrono::milliseconds;

constexpr std::uint8_t kInstanceExists = 0x07;
constexpr std::uint16_t kOnuData = 2, kCircuitPack = 6, kSoftwareImage = 7, kPptpEthernetUni = 11, kOnuG = 256,
                        kOnu2G = 257, kTcont = 262, kAniG = 263, kUniG = 264, kGemPortCtp = 268,
                        kPriorityQueue = 277, kTrafficScheduler = 278;
constexpr std::uint16_t kAni = 0x8001;
constexpr int kQueuesPerPort = 8;
// G.988 table 9.1.5-1: 10/100/1000BASE-T.
constexpr int kGigabitEthernet = 47;

std::string hex_of(const Sn& sn) {
    char hex[17];
    std::snprintf(hex, sizeof hex, "%02x%02x%02x%02x%02x%02x%02x%02x", sn[0], sn[1], sn[2], sn[3], sn[4], sn[5],
                  sn[6], sn[7]);
    return hex;
}

}  // namespace

OnuFleet::OnuFleet(FleetConfig cfg, Clock::time_point now) : cfg_(std::move(cfg)) {
    for (const auto& s : cfg_.onus) {
        Onu u;
        u.spec = s;
        u.start_at = now + s.start_after;
        onus_.push_back(std::move(u));
    }
    next_sr_ = now + cfg_.sr_interval;
}

// The MEs an ONU creates by itself (G.988 clause 9), with the values the MIB
// upload carries.
void OnuFleet::mib_reset(Onu& u) {
    const auto& sn = u.spec.sn;
    const bool qos = cfg_.onu_created_qos;
    const int tconts = qos ? cfg_.tconts : 8;
    const int queues = qos ? kQueuesPerPort * (tconts + cfg_.unis) : 8;
    const int schedulers = qos ? tconts : 4;
    u.mib.clear();
    u.mib[{kOnuData, 0}] = {{"mib_data_sync", 0}};
    u.mib[{kSoftwareImage, 0}] = {{"version", cfg_.version}, {"is_committed", 1}, {"is_active", 1}, {"is_valid", 1}};
    u.mib[{kSoftwareImage, 1}] = {{"version", "previous"}, {"is_committed", 0}, {"is_active", 0}, {"is_valid", 1}};
    u.mib[{kOnuG, 0}] = {{"vendor_id", std::string(sn.begin(), sn.begin() + 4)},
                         {"version", cfg_.version},
                         {"serial_number", hex_of(sn)},
                         {"traffic_management_option", qos ? 2 : 1},
                         {"battery_backup", 0},
                         {"administrative_state", 0},
                         {"operational_state", 0},
                         {"onu_survival_time", 0},
                         {"logical_onu_id", ""}};
    // Connectivity: N:1 bridging, 1:M and 1:P mapping, and their mixes
    // (bits 1-7). QoS flexibility: every priority queue and traffic
    // scheduler attribute is writable (bits 1-6).
    u.mib[{kOnu2G, 0}] = {{"equipment_id", cfg_.equipment_id},
                          {"optical_network_unit_management_and_control_channel_omcc_version", 0xA3},
                          {"vendor_product_code", 0},
                          {"security_capability", 1},
                          {"security_mode", 1},
                          {"total_priority_queue_number", queues},
                          {"total_traffic_scheduler_number", schedulers},
                          {"mode", 1},
                          {"total_gem_port_number", qos ? 256 : 64},
                          {"sys_up_time", 0},
                          {"connectivity_capability", 0x007F},
                          {"current_connectivity_mode", 0},
                          {"qos_configuration_flexibility", 0x003F},
                          {"priority_queue_scale_factor", 1}};
    u.mib[{kAniG, kAni}] = {{"sr_indication", 1},         {"total_tcont_number", tconts},
                            {"gem_block_length", 48},     {"piggyback_dba_reporting", 0},
                            {"whole_onu_dba_reporting", 0}, {"sf_threshold", 5},
                            {"sd_threshold", 9},          {"arc", 0},
                            {"arc_interval", 0},          {"optical_signal_level", 0xE0C0},
                            {"lower_optical_threshold", 0xFF}, {"upper_optical_threshold", 0xFF}};
    if (cfg_.unis > 0) {
        u.mib[{kCircuitPack, 0x0101}] = {{"type", kGigabitEthernet},
                                         {"number_of_ports", cfg_.unis},
                                         {"serial_number", sn_to_string(sn).substr(4)},
                                         {"version", cfg_.version},
                                         {"vendor_id", std::string(sn.begin(), sn.begin() + 4)},
                                         {"administrative_state", 0},
                                         {"operational_state", 0},
                                         {"bridged_or_ip_ind", 0},
                                         {"equipment_id", cfg_.equipment_id}};
    }
    for (int p = 1; p <= cfg_.unis; ++p) {
        const auto id = static_cast<std::uint16_t>(0x0100 | p);
        u.mib[{kPptpEthernetUni, id}] = {{"expected_type", 0},
                                         {"sensed_type", kGigabitEthernet},
                                         {"auto_detection_configuration", 0},
                                         {"ethernet_loopback_configuration", 0},
                                         {"administrative_state", 0},
                                         {"operational_state", 0},
                                         {"configuration_ind", 3},
                                         {"max_frame_size", 2000},
                                         {"dte_dce_ind", 0},
                                         {"pause_time", 0},
                                         {"bridged_or_ip_ind", 2},
                                         {"arc", 0},
                                         {"arc_interval", 0}};
        u.mib[{kUniG, id}] = {{"configuration_option_status", 0},
                              {"administrative_state", 0},
                              {"management_capability", 0},
                              {"non_omci_management_identifier", 0},
                              {"relay_agent_options", 0}};
    }
    if (!qos) return;
    // Upstream queues: related port = T-CONT << 16 | priority. Downstream
    // queues: related port = slot << 24 | UNI << 16 | priority.
    for (int t = 0; t < tconts; ++t) {
        const auto tcont = static_cast<std::uint16_t>(0x8001 + t);
        const auto ts = static_cast<std::uint16_t>(0x8000 + t);
        u.mib[{kTcont, tcont}] = {{"alloc_id", 0xFFFF}, {"deprecated", 1}, {"policy", 1}};
        u.mib[{kTrafficScheduler, ts}] = {
            {"tcont_pointer", tcont}, {"traffic_scheduler_pointer", 0}, {"policy", 2}, {"priority_weight", 0}};
        for (int q = 0; q < kQueuesPerPort; ++q)
            u.mib[{kPriorityQueue, static_cast<std::uint16_t>(0x8000 + t * kQueuesPerPort + q)}] = {
                {"queue_configuration_option", 0},
                {"maximum_queue_size", 100},
                {"allocated_queue_size", 100},
                {"related_port", static_cast<std::uint32_t>(tcont) << 16 | q},
                {"traffic_scheduler_pointer", ts},
                {"weight", 1},
                {"back_pressure_operation", 1}};
    }
    for (int p = 1; p <= cfg_.unis; ++p)
        for (int q = 0; q < kQueuesPerPort; ++q)
            u.mib[{kPriorityQueue, static_cast<std::uint16_t>((p - 1) * kQueuesPerPort + q + 1)}] = {
                {"queue_configuration_option", 0},
                {"maximum_queue_size", 100},
                {"allocated_queue_size", 100},
                {"related_port", 0x01000000u | static_cast<std::uint32_t>(p) << 16 | q},
                {"traffic_scheduler_pointer", 0},
                {"weight", 1},
                {"back_pressure_operation", 1}};
}

// G.988 9.1.3: incremented by every successful Create, Delete and Set,
// wrapping from 255 to 1.
void OnuFleet::bump_mds(Onu& u) {
    auto& mds = u.mib[{kOnuData, 0}]["mib_data_sync"];
    const int v = mds.is_number() ? mds.get<int>() : 0;
    mds = v >= 255 ? 1 : v + 1;
}

void OnuFleet::downstream_seen(Onu& u, Clock::time_point now) {
    if (u.state != 1 || !u.powered || !u.started) return;
    u.state = 2;
    u.next_sn = now;
}

void OnuFleet::deactivate(Onu& u) {
    u.state = 1;
    u.onu_id = kUnassignedOnuId;
    u.allocs.clear();
}

OnuFleet::Onu* OnuFleet::by_sn(const Sn& sn) {
    for (auto& u : onus_)
        if (u.spec.sn == sn) return &u;
    return nullptr;
}

OnuFleet::Onu* OnuFleet::by_id(std::uint8_t pon, std::uint16_t id) {
    for (auto& u : onus_)
        if (u.spec.pon == pon && u.onu_id == id && u.state >= 3) return &u;
    return nullptr;
}

const OnuFleet::Onu* OnuFleet::by_text(const std::string& sn) const {
    const auto s = sn_parse(sn);
    if (!s) return nullptr;
    for (const auto& u : onus_)
        if (u.spec.sn == *s) return &u;
    return nullptr;
}

void OnuFleet::emit(const std::string& topic, const json& j) { out_.push_back({topic, cfg_.olt, j.dump()}); }

void OnuFleet::emit_ploam(Onu& u, std::uint8_t msg, std::uint16_t onu, const std::string& kind, json data) {
    PloamFrame f;
    f.direction = "us";
    f.pon = u.spec.pon;
    f.onu = onu;
    f.olt = cfg_.olt;
    f.tech = "XGSPON";
    f.msg_id = msg;
    f.name = us_name(msg);
    f.seq = ++u.seq == 0 ? ++u.seq : u.seq;
    f.kind = kind;
    f.data = std::move(data);
    out_.push_back({topic::kPloamUs, cfg_.olt, encode_ploam(f)});
}

void OnuFleet::ack(Onu& u, const PloamFrame& f) {
    emit_ploam(u, us::kAcknowledge, u.onu_id, "acknowledge",
               json{{"ack_msg_id", f.msg_id}, {"completion_code", 0}, {"ack_seq", f.seq}});
}

std::vector<Message> OnuFleet::drain() {
    std::vector<Message> out;
    out.swap(out_);
    return out;
}

OnuFleet::Clock::time_point OnuFleet::tick(Clock::time_point now) {
    Clock::time_point next = now + milliseconds(50);
    for (auto& u : onus_) {
        if (!u.started && now >= u.start_at) {
            u.started = true;
            downstream_seen(u, now);
        }
        if (u.reboot_at != Clock::time_point{} && now >= u.reboot_at) {
            u.reboot_at = {};
            deactivate(u);
            downstream_seen(u, now);
        }
        if (u.state == 2 && u.powered && now >= u.next_sn) {
            emit_ploam(u, us::kSerialNumberOnu, kBroadcastOnuId, "serial_number_onu",
                       json{{"sn", sn_to_json(u.spec.sn)}, {"us_line_rate", 2}});
            u.next_sn = now + cfg_.sn_interval;
        }
        if (u.state == 2) next = std::min(next, u.next_sn);
        if (!u.started) next = std::min(next, u.start_at);
        if (u.reboot_at != Clock::time_point{}) next = std::min(next, u.reboot_at);
    }
    if (now >= next_sr_) {
        ++cycle_;
        for (auto& u : onus_) {
            if (u.state != 5 || u.allocs.empty()) continue;
            json entries = json::array();
            for (auto a : u.allocs) entries.push_back({{"alloc_id", a}, {"bytes_pending", 4096 + a}});
            emit(topic::kDbaSr, {{"olt", cfg_.olt},
                                 {"pon", u.spec.pon},
                                 {"onu", u.onu_id},
                                 {"ts", now_rfc3339()},
                                 {"cycle", cycle_},
                                 {"entries", entries}});
        }
        next_sr_ = now + cfg_.sr_interval;
    }
    return std::min(next, next_sr_);
}

void OnuFleet::receive(const std::string& t, const std::string& value, Clock::time_point now) {
    if (t == topic::kPloamDs) on_ploam(value, now);
    else if (t == topic::kOmciDs) on_omci(value, now);
    else if (t == topic::kPacketDs) on_packet(value);
    else if (t == topic::kCommands) on_command(value, now);
}

void OnuFleet::on_ploam(const std::string& text, Clock::time_point now) {
    auto f = decode_ploam(text);
    if (!f || (!f->olt.empty() && f->olt != cfg_.olt)) return;
    switch (f->msg_id) {
    case ds::kBurstProfile:
        for (auto& u : onus_)
            if (u.spec.pon == f->pon) downstream_seen(u, now);
        break;
    case ds::kAssignOnuId: {
        auto sn = sn_from_json(f->data.value("sn", json()));
        if (!sn) return;
        auto* u = by_sn(*sn);
        if (!u || u->spec.pon != f->pon || u->state < 2) return;
        u->onu_id = f->data.value<std::uint16_t>("assigned_onu", kUnassignedOnuId);
        if (u->state == 2) u->state = 3;
        ack(*u, *f);
        break;
    }
    case ds::kRangingTime:
        if (auto* u = by_id(f->pon, f->onu)) {
            ack(*u, *f);
            u->state = 5;
        }
        break;
    case ds::kRequestRegistration:
        if (auto* u = by_id(f->pon, f->onu)) {
            const std::string pw = sn_to_string(u->spec.sn);
            json reg = json::array();
            for (std::size_t i = 0; i < 36; ++i) reg.push_back(i < pw.size() ? static_cast<int>(pw[i]) : 0);
            emit_ploam(*u, us::kRegistration, u->onu_id, "registration", json{{"reg_id", reg}});
        }
        break;
    case ds::kDeactivateOnuId:
        if (f->onu == kBroadcastOnuId) {
            for (auto& u : onus_)
                if (u.spec.pon == f->pon) deactivate(u);
        } else if (auto* u = by_id(f->pon, f->onu)) {
            deactivate(*u);
        }
        break;
    case ds::kDisableSerialNumber: {
        auto sn = sn_from_json(f->data.value("sn", json()));
        if (auto* u = sn ? by_sn(*sn) : nullptr) {
            const int action = f->data.value("action", 0);
            if (action == 0xFF) {
                deactivate(*u);
                u->state = 7;
            } else if (action == 0x00 && u->state == 7) {
                u->state = 1;
            }
        }
        break;
    }
    case ds::kAssignAllocId:
        if (auto* u = by_id(f->pon, f->onu)) {
            const auto alloc = f->data.value<std::uint16_t>("alloc_id", 0);
            if (f->data.value("alloc_type", 1) == 0xFF) u->allocs.erase(alloc);
            else u->allocs.insert(alloc);
            ack(*u, *f);
        }
        break;
    case ds::kKeyControl:
        if (auto* u = by_id(f->pon, f->onu)) ack(*u, *f);
        break;
    case ds::kPowerInquiry:
        if (auto* u = by_id(f->pon, f->onu))
            emit_ploam(*u, us::kPowerConsumptionReport, u->onu_id, "power_consumption_report",
                       json{{"power_mw", 4500}});
        break;
    case ds::kRebootOnu:
        if (auto* u = by_id(f->pon, f->onu)) {
            deactivate(*u);
            downstream_seen(*u, now);
        }
        break;
    default:
        if (auto* u = by_id(f->pon, f->onu)) ack(*u, *f);
    }
}

// The response is the request with ak set; result is omitted on success.
void OnuFleet::on_omci(const std::string& text, Clock::time_point now) {
    json req = json::parse(text, nullptr, false);
    auto r = routing_of(req);
    if (!r || (!r->olt.empty() && r->olt != cfg_.olt)) return;
    auto* u = by_id(r->pon, r->onu);
    if (!u || u->state != 5) return;
    json resp = req;
    resp["ak"] = true;
    resp.erase("result");
    resp["ts"] = now_rfc3339();
    if (u->mib.empty()) mib_reset(*u);
    const Key key{req.value("class", 0), req.value("instance", 0)};
    const auto* me = omci::find_me(key.first);
    const json attrs = req.value("attrs", json::object());
    int result = 0;
    switch (req.value("op", 0)) {
    case omci::kMibReset:
        mib_reset(*u);
        break;
    case omci::kMibUpload:
        u->upload.clear();
        for (const auto& [k, _] : u->mib) u->upload.push_back(k);
        u->upload_cursor = 0;
        resp["extra"] = {{"upload_count", u->upload.size()}};
        break;
    case omci::kMibUploadNext:
        if (u->upload_cursor < u->upload.size()) {
            const auto k = u->upload[u->upload_cursor++];
            resp["class"] = k.first;
            resp["instance"] = k.second;
            resp["attrs"] = u->mib.count(k) ? u->mib[k] : json::object();
        } else {
            result = omci::kProcessingError;
        }
        break;
    case omci::kCreate:
        if (!me) result = omci::kUnknownEntity;
        else if (u->mib.count(key)) result = kInstanceExists;
        else u->mib[key] = attrs;
        if (!result) bump_mds(*u);
        break;
    case omci::kDelete:
        resp.erase("attrs");
        if (!u->mib.erase(key)) result = omci::kUnknownInstance;
        else bump_mds(*u);
        break;
    case omci::kSet:
        if (!me) result = omci::kUnknownEntity;
        else if (!u->mib.count(key)) result = omci::kUnknownInstance;
        else
            for (const auto& [name, v] : attrs.items()) {
                const auto* a = me->attr(name);
                if (!a) result = omci::kParameterError;
                else if (!(a->flags & omci::kW)) result = omci::kAttributesFailed;
                else u->mib[key][name] = v;
            }
        if (!result && key.first != kOnuData) bump_mds(*u);
        break;
    case omci::kGet: {
        if (!me) {
            result = omci::kUnknownEntity;
            break;
        }
        auto it = u->mib.find(key);
        if (it == u->mib.end()) {
            result = omci::kUnknownInstance;
            break;
        }
        json out = json::object();
        const std::uint16_t mask = req.value("attr_mask", 0);
        for (std::uint8_t idx = 1; idx <= 16; ++idx) {
            if (!(mask & (1u << (16 - idx)))) continue;
            const auto* a = me->attr(idx);
            if (!a) result = omci::kParameterError;
            else out[a->name] = it->second.value(a->name, json());
        }
        resp["attrs"] = out;
        break;
    }
    case omci::kReboot:
        // The response goes out before the ONU drops off the PON.
        u->reboot_at = now + milliseconds(200);
        break;
    default:
        break;
    }
    if (result) resp["result"] = result;
    out_.push_back({topic::kOmciUs, cfg_.olt, resp.dump()});
}

void OnuFleet::on_command(const std::string& text, Clock::time_point now) {
    json cmd = json::parse(text, nullptr, false);
    if (!cmd.is_object() || cmd.value("olt", cfg_.olt) != cfg_.olt) return;
    Onu* u = nullptr;
    if (auto sn = sn_from_json(cmd.value("sn", json())); sn && *sn != Sn{}) u = by_sn(*sn);
    else u = by_id(cmd.value<std::uint8_t>("pon", 0), cmd.value<std::uint16_t>("onu", 0));
    if (!u) return;
    const std::string kind = cmd.value("kind", "");
    if (kind == "onu_power_off") {
        deactivate(*u);
        u->powered = false;
    } else if (kind == "inject_los") {
        deactivate(*u);
    } else if (kind == "onu_power_on") {
        u->powered = true;
        downstream_seen(*u, now);
    } else if (kind == "onu_send_packet" && u->state == 5) {
        const json params = cmd.value("params", json::object());
        upstream(*u, params.value<std::uint16_t>("gem", 0), params.value("frame", ""));
    }
}

bool OnuFleet::has_gem(const Onu& u, std::uint16_t gem) {
    for (const auto& [key, attrs] : u.mib)
        if (key.first == kGemPortCtp && attrs.value<std::uint16_t>("port_id_value", 0) == gem) return true;
    return false;
}

void OnuFleet::deliver(Onu& u, std::uint16_t gem, const std::string& frame) {
    ++u.down_frames;
    u.down_bytes += frame.size() / 2;
    u.last.push_back({gem, frame, now_rfc3339()});
    while (u.last.size() > cfg_.frames_kept) u.last.pop_front();
}

void OnuFleet::upstream(Onu& u, std::uint16_t gem, const std::string& frame) {
    ++u.up_frames;
    emit(topic::kPacketUs, {{"olt", cfg_.olt},
                            {"pon", u.spec.pon},
                            {"onu", u.onu_id},
                            {"gem", gem},
                            {"frame", frame},
                            {"ts", now_rfc3339()}});
}

// A unicast frame reaches its ONU; a multicast one every ONU of the PON with
// a GEM port network CTP for its GEM port.
void OnuFleet::on_packet(const std::string& text) {
    json pkt = json::parse(text, nullptr, false);
    auto r = routing_of(pkt);
    if (!r || (!r->olt.empty() && r->olt != cfg_.olt)) return;
    const auto gem = pkt.value<std::uint16_t>("gem", 0);
    const std::string frame = pkt.value("frame", "");
    if (!pkt.value("multicast", false)) {
        if (auto* u = by_id(r->pon, r->onu); u && u->state == 5) deliver(*u, gem, frame);
        return;
    }
    for (auto& u : onus_)
        if (u.spec.pon == r->pon && u.state == 5 && has_gem(u, gem)) deliver(u, gem, frame);
}

json OnuFleet::onus() const {
    json a = json::array();
    for (const auto& u : onus_) {
        json o = {{"sn", sn_to_string(u.spec.sn)}, {"pon", u.spec.pon}, {"state", "O" + std::to_string(u.state)},
                  {"powered", u.powered}};
        if (u.onu_id != kUnassignedOnuId) o["onu_id"] = u.onu_id;
        a.push_back(std::move(o));
    }
    return a;
}

json OnuFleet::packets(const std::string& sn) const {
    const auto* u = by_text(sn);
    if (!u) return nullptr;
    json last = json::array();
    for (const auto& f : u->last) last.push_back({{"gem", f.gem}, {"frame", f.frame}, {"ts", f.ts}});
    return {{"upstream_frames", u->up_frames},
            {"downstream_frames", u->down_frames},
            {"downstream_bytes", u->down_bytes},
            {"last", last}};
}

// G.988 9.2.3 direction: 1 UNI-to-ANI, 2 ANI-to-UNI, 3 bidirectional.
bool OnuFleet::send_upstream(const std::string& sn, std::optional<std::uint16_t> gem, const std::string& hex) {
    auto* u = const_cast<Onu*>(by_text(sn));
    if (!u || u->state != 5 || hex.empty()) return false;
    if (!gem) {
        for (const auto& [key, attrs] : u->mib) {
            if (key.first != kGemPortCtp || attrs.value("direction", 3) == 2) continue;
            const auto port = attrs.value<std::uint16_t>("port_id_value", 0);
            if (!gem || port < *gem) gem = port;
        }
        if (!gem) return false;
    }
    upstream(*u, *gem, hex);
    return true;
}

json OnuFleet::command(const std::string& sn, const std::string& kind) const {
    const auto* u = by_text(sn);
    if (!u) return nullptr;
    json cmd = {{"kind", kind}, {"olt", cfg_.olt}, {"sn", sn_to_json(u->spec.sn)}, {"pon", u->spec.pon},
                {"ts", now_rfc3339()}};
    if (u->onu_id != kUnassignedOnuId) cmd["onu"] = u->onu_id;
    return cmd;
}

std::optional<std::vector<FleetOnu>> parse_fleet(const std::string& text, std::chrono::milliseconds stagger) {
    std::vector<FleetOnu> out;
    char prefix[5] = {};
    unsigned count = 0, pons = 0, first = 1;
    const int n = std::sscanf(text.c_str(), "%4[A-Za-z0-9]:%u:%u:%u", prefix, &count, &pons, &first);
    if (n < 3 || std::string(prefix).size() != 4 || pons == 0 || pons > 256) return std::nullopt;
    for (unsigned i = 0; i < count; ++i) {
        FleetOnu o;
        for (int k = 0; k < 4; ++k) o.sn[k] = static_cast<std::uint8_t>(prefix[k]);
        const std::uint32_t vssn = first + i;
        o.sn[4] = vssn >> 24;
        o.sn[5] = vssn >> 16;
        o.sn[6] = vssn >> 8;
        o.sn[7] = vssn;
        o.pon = static_cast<std::uint8_t>(i % pons);
        o.start_after = stagger * static_cast<int>(i);
        out.push_back(o);
    }
    return out;
}

}  // namespace vpai
