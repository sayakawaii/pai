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
    std::size_t upload_cursor = 0;
};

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

    void on_omci(const std::string& text) {
        json req = json::parse(text, nullptr, false);
        auto r = routing_of(req);
        if (!r || (!r->olt.empty() && r->olt != olt_)) return;
        auto* u = by_id(r->pon, r->onu);
        if (!u || u->state != 5) return;
        json resp = req;
        resp["ak"] = true;
        resp.erase("result");  // like gopon: success (0) is omitted from the JSON
        resp["ts"] = now_rfc3339();
        static const int kMib[][2] = {{256, 0}, {263, 0x8001}, {7, 0}, {7, 1}};
        switch (req.value("op", 0)) {
        case 0x0D:  // MIB upload
            u->upload_cursor = 0;
            resp["extra"] = {{"upload_count", 4}};
            break;
        case 0x0E:  // MIB upload next
            if (u->upload_cursor < 4) {
                resp["class"] = kMib[u->upload_cursor][0];
                resp["instance"] = kMib[u->upload_cursor][1];
                ++u->upload_cursor;
            } else {
                resp["result"] = 1;
            }
            break;
        default:
            break;
        }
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
        }
    }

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
