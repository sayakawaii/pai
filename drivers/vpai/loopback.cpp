// SPDX-License-Identifier: Apache-2.0
//
// In-process ONU emulator. It speaks exactly the same JSON topics as the gopon
// ont-simulator so the driver code path is identical to the Kafka setup; only
// the broker is missing.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "codec.h"
#include "omci_codec.h"
#include "transport.h"

namespace vpai {
namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

std::string opt(const Options& o, const std::string& k, const std::string& dflt) {
    auto it = o.find(k);
    return it == o.end() ? dflt : it->second;
}

struct LoopOnu {
    Sn sn{};
    std::uint8_t pon = 0;
    int state = 1;  // O1..O7
    std::uint16_t onu_id = kUnassignedOnuId;
    bool powered = true;
    std::uint8_t seq = 0;
    Clock::time_point next_sn{};
    Clock::time_point start_at{};
    bool started = false;
    std::set<std::uint16_t> allocs;
    std::map<std::pair<std::uint16_t, std::uint16_t>, json> mib;  // (class, instance) -> attributes
    std::vector<std::pair<std::uint16_t, std::uint16_t>> upload;
    std::size_t upload_cursor = 0;
};

// The MEs an ONU creates by itself (G.988 clause 9.1), with values the MIB
// upload carries.
void mib_reset(LoopOnu& u) {
    char hex[17];
    std::snprintf(hex, sizeof hex, "%02x%02x%02x%02x%02x%02x%02x%02x", u.sn[0], u.sn[1], u.sn[2], u.sn[3], u.sn[4],
                  u.sn[5], u.sn[6], u.sn[7]);
    u.mib.clear();
    u.mib[{2, 0}] = {{"mib_data_sync", 0}};
    u.mib[{7, 0}] = {{"version", "vpai-loop-1.0"}, {"is_committed", 1}, {"is_active", 1}, {"is_valid", 1}};
    u.mib[{7, 1}] = {{"version", "vpai-loop-0.9"}, {"is_committed", 0}, {"is_active", 0}, {"is_valid", 1}};
    u.mib[{256, 0}] = {{"vendor_id", std::string(u.sn.begin(), u.sn.begin() + 4)},
                       {"version", "vpai-loop"},
                       {"serial_number", hex},
                       {"traffic_management_option", 1},
                       {"battery_backup", 0},
                       {"administrative_state", 0},
                       {"operational_state", 0},
                       {"onu_survival_time", 0},
                       {"logical_onu_id", ""}};
    u.mib[{257, 0}] = {{"equipment_id", "vpai-loopback"},
                       {"optical_network_unit_management_and_control_channel_omcc_version", 0xA3},
                       {"security_capability", 1},
                       {"total_priority_queue_number", 8},
                       {"total_traffic_scheduler_number", 4},
                       {"total_gem_port_number", 64}};
    u.mib[{263, 0x8001}] = {{"sr_indication", 1},
                            {"total_tcont_number", 8},
                            {"gem_block_length", 48},
                            {"optical_signal_level", 0xE0C0}};
}

class LoopbackTransport final : public Transport {
public:
    explicit LoopbackTransport(const Options& o) {
        olt_ = opt(o, "olt_id", "olt-1");
        const int count = std::stoi(opt(o, "loopback.onus", "8"));
        const int pons = std::max(1, std::stoi(opt(o, "loopback.pons", "1")));
        const std::string prefix = opt(o, "loopback.sn_prefix", "LOOP");
        sn_interval_ = milliseconds(std::stoi(opt(o, "loopback.sn_interval_ms", "100")));
        sr_interval_ = milliseconds(std::stoi(opt(o, "loopback.sr_interval_ms", "100")));
        const auto stagger = milliseconds(std::stoi(opt(o, "loopback.stagger_ms", "2")));
        const auto now = Clock::now();
        for (int i = 0; i < count; ++i) {
            LoopOnu u;
            for (int k = 0; k < 4; ++k) u.sn[k] = static_cast<std::uint8_t>(prefix[k % prefix.size()]);
            const std::uint32_t vssn = static_cast<std::uint32_t>(i + 1);
            u.sn[4] = vssn >> 24;
            u.sn[5] = vssn >> 16;
            u.sn[6] = vssn >> 8;
            u.sn[7] = vssn;
            u.pon = static_cast<std::uint8_t>(i % pons);
            u.start_at = now + stagger * i;
            onus_.push_back(u);
        }
        next_sr_ = now + sr_interval_;
    }

    void send(const std::string& t, const std::string&, const std::string& value) override {
        std::lock_guard lk(mu_);
        if (t == topic::kPloamDs) on_ploam(value);
        else if (t == topic::kOmciDs) on_omci(value);
        else if (t == topic::kPacketDs) on_packet(value);
        else if (t == topic::kCommands) {
            inbox_.push_back({t, {}, value});
            on_command(value);
        }
        // dba.grants is fire-and-forget
        cv_.notify_one();
    }

    void poll(int timeout_ms, std::vector<Message>& out) override {
        std::unique_lock lk(mu_);
        const auto deadline = Clock::now() + milliseconds(timeout_ms);
        for (;;) {
            const auto next = tick(Clock::now());
            if (!inbox_.empty() || Clock::now() >= deadline) break;
            cv_.wait_until(lk, std::min(deadline, next));
        }
        while (!inbox_.empty()) {
            out.push_back(std::move(inbox_.front()));
            inbox_.pop_front();
        }
    }

    std::string describe() const override { return "loopback"; }

private:
    // Runs periodic behaviour; returns the next wakeup time.
    Clock::time_point tick(Clock::time_point now) {
        Clock::time_point next = now + milliseconds(50);
        for (auto& u : onus_) {
            if (!u.started && now >= u.start_at) {
                u.started = true;
                downstream_seen(u, now);
            }
            if (u.state == 2 && u.powered && now >= u.next_sn) {
                emit_us(u, us::kSerialNumberOnu, kBroadcastOnuId, "serial_number_onu",
                        json{{"sn", sn_to_json(u.sn)}, {"us_line_rate", 2}});
                u.next_sn = now + sn_interval_;
            }
            if (u.state == 2) next = std::min(next, u.next_sn);
            if (!u.started) next = std::min(next, u.start_at);
        }
        if (now >= next_sr_) {
            ++cycle_;
            for (auto& u : onus_) {
                if (u.state != 5 || u.allocs.empty()) continue;
                json entries = json::array();
                for (auto a : u.allocs) entries.push_back({{"alloc_id", a}, {"bytes_pending", 4096 + a}});
                json sr = {{"olt", olt_},    {"pon", u.pon},       {"onu", u.onu_id},
                           {"ts", now_rfc3339()}, {"cycle", cycle_}, {"entries", entries}};
                inbox_.push_back({topic::kDbaSr, "", sr.dump()});
            }
            next_sr_ = now + sr_interval_;
        }
        return std::min(next, next_sr_);
    }

    void downstream_seen(LoopOnu& u, Clock::time_point now) {
        if (u.state != 1 || !u.powered || !u.started) return;
        u.state = 2;
        u.next_sn = now;
    }

    void deactivate(LoopOnu& u) {
        u.state = 1;
        u.onu_id = kUnassignedOnuId;
        u.allocs.clear();
    }

    LoopOnu* by_sn(const Sn& sn) {
        for (auto& u : onus_)
            if (u.sn == sn) return &u;
        return nullptr;
    }
    LoopOnu* by_id(std::uint8_t pon, std::uint16_t id) {
        for (auto& u : onus_)
            if (u.pon == pon && u.onu_id == id && u.state >= 3) return &u;
        return nullptr;
    }

    void emit_us(LoopOnu& u, std::uint8_t msg, std::uint16_t onu, const std::string& kind, json data) {
        PloamFrame f;
        f.direction = "us";
        f.pon = u.pon;
        f.onu = onu;
        f.olt = olt_;
        f.tech = "XGSPON";
        f.msg_id = msg;
        f.name = us_name(msg);
        f.seq = ++u.seq == 0 ? ++u.seq : u.seq;
        f.kind = kind;
        f.data = std::move(data);
        inbox_.push_back({topic::kPloamUs, olt_, encode_ploam(f)});
    }

    void ack(LoopOnu& u, const PloamFrame& f) {
        emit_us(u, us::kAcknowledge, u.onu_id, "acknowledge",
                json{{"ack_msg_id", f.msg_id}, {"completion_code", 0}, {"ack_seq", f.seq}});
    }

    void on_ploam(const std::string& text) {
        auto f = decode_ploam(text);
        if (!f || (!f->olt.empty() && f->olt != olt_)) return;
        const auto now = Clock::now();
        switch (f->msg_id) {
        case ds::kBurstProfile:
            for (auto& u : onus_)
                if (u.pon == f->pon) downstream_seen(u, now);
            break;
        case ds::kAssignOnuId: {
            auto sn = sn_from_json(f->data.value("sn", json()));
            if (!sn) return;
            auto* u = by_sn(*sn);
            if (!u || u->pon != f->pon || u->state < 2) return;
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
                const std::string pw = sn_to_string(u->sn);
                json reg = json::array();
                for (std::size_t i = 0; i < 36; ++i) reg.push_back(i < pw.size() ? static_cast<int>(pw[i]) : 0);
                emit_us(*u, us::kRegistration, u->onu_id, "registration", json{{"reg_id", reg}});
            }
            break;
        case ds::kDeactivateOnuId:
            if (f->onu == kBroadcastOnuId) {
                for (auto& u : onus_)
                    if (u.pon == f->pon) deactivate(u);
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
                emit_us(*u, us::kPowerConsumptionReport, u->onu_id, "power_consumption_report",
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

    // Answers like gopon's ont-simulator: the request echoed with ak set,
    // result omitted on success.
    void on_omci(const std::string& text) {
        json req = json::parse(text, nullptr, false);
        auto r = routing_of(req);
        if (!r || (!r->olt.empty() && r->olt != olt_)) return;
        auto* u = by_id(r->pon, r->onu);
        if (!u || u->state != 5) return;
        json resp = req;
        resp["ak"] = true;
        resp.erase("result");
        resp["ts"] = now_rfc3339();
        if (u->mib.empty()) mib_reset(*u);
        const std::pair<std::uint16_t, std::uint16_t> key{req.value("class", 0), req.value("instance", 0)};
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
            else if (u->mib.count(key)) result = 0x07;  // instance exists
            else u->mib[key] = attrs;
            break;
        case omci::kDelete:
            resp.erase("attrs");
            if (!u->mib.erase(key)) result = omci::kUnknownInstance;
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
        default:
            break;
        }
        if (result) resp["result"] = result;
        inbox_.push_back({topic::kOmciUs, "", resp.dump()});
    }

    void on_command(const std::string& text) {
        json cmd = json::parse(text, nullptr, false);
        if (!cmd.is_object() || cmd.value("olt", olt_) != olt_) return;
        LoopOnu* u = nullptr;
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
            downstream_seen(*u, Clock::now());
        } else if (kind == "onu_send_packet" && u->state == 5) {
            const json params = cmd.value("params", json::object());
            json pkt = {{"olt", olt_},
                        {"pon", u->pon},
                        {"onu", u->onu_id},
                        {"gem", params.value("gem", 0)},
                        {"frame", params.value("frame", "")},
                        {"ts", now_rfc3339()}};
            inbox_.push_back({topic::kPacketUs, olt_, pkt.dump()});
        }
    }

    // Downstream frames are only counted: the emulated ONUs have no UNIs. A
    // multicast frame counts for every ONU with a GEM port network CTP for it.
    void on_packet(const std::string& text) {
        json pkt = json::parse(text, nullptr, false);
        auto r = routing_of(pkt);
        if (!r || (!r->olt.empty() && r->olt != olt_)) return;
        if (!pkt.value("multicast", false)) {
            if (by_id(r->pon, r->onu)) ++ds_packets_;
            return;
        }
        const auto gem = pkt.value<std::uint16_t>("gem", 0);
        for (const auto& u : onus_) {
            if (u.pon != r->pon || u.state != 5) continue;
            for (const auto& [key, attrs] : u.mib)
                if (key.first == 268 && attrs.value<std::uint16_t>("port_id_value", 0) == gem) {
                    ++ds_packets_;
                    break;
                }
        }
    }
    std::uint64_t ds_packets_ = 0;

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Message> inbox_;
    std::vector<LoopOnu> onus_;
    std::string olt_;
    milliseconds sn_interval_{100};
    milliseconds sr_interval_{100};
    Clock::time_point next_sr_{};
    std::uint64_t cycle_ = 0;

public:
    // Drops traffic queued while no driver was attached, like a broker
    // consumer that starts at the log end.
    void reattach() {
        std::lock_guard lk(mu_);
        inbox_.clear();
    }
};

// With loopback.persist=1 the emulated fibre outlives the driver instance, so
// a warm restart in the same process finds its ONUs still operational. Test
// only; it is the one piece of process-wide state in vpai.
class SharedLoopback final : public Transport {
public:
    explicit SharedLoopback(std::shared_ptr<LoopbackTransport> impl) : impl_(std::move(impl)) {}
    void send(const std::string& t, const std::string& k, const std::string& v) override { impl_->send(t, k, v); }
    void poll(int timeout_ms, std::vector<Message>& out) override { impl_->poll(timeout_ms, out); }
    std::string describe() const override { return "loopback (persistent)"; }

private:
    std::shared_ptr<LoopbackTransport> impl_;
};

}  // namespace

std::unique_ptr<Transport> make_loopback_transport(const Options& opts, std::string&) {
    if (opt(opts, "loopback.persist", "0") != "1") return std::make_unique<LoopbackTransport>(opts);
    static std::mutex mu;
    static std::map<std::string, std::shared_ptr<LoopbackTransport>> fibres;
    std::lock_guard lk(mu);
    auto& f = fibres[opt(opts, "olt_id", "olt-1")];
    if (f) f->reattach();
    else f = std::make_shared<LoopbackTransport>(opts);
    return std::make_unique<SharedLoopback>(f);
}

}  // namespace vpai
