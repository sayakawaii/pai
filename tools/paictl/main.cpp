// paictl - command line client for PAI drivers.
// SPDX-License-Identifier: Apache-2.0
#include <coroutine>
#include <expected>
#include <variant>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include <vpai_ext.h>

#include "omci_baseline.h"

import pai;

using namespace std::chrono_literals;
using json = nlohmann::json;
using pai::Clock;

namespace {

struct Options {
    std::string command;
    std::string driver = "vpai";
    pai::Config config;
    std::uint32_t pons = 1;
    std::uint32_t onus = 8;
    int timeout_s = 120;
    int duration_s = 10;
    bool auth = false;
    bool mib_upload = false;
    bool fault_test = false;
    bool warm_restart_test = false;
    bool protection = false;
    std::vector<std::string> olt_ids;  // empty: one OLT, olt_id from -c or driver default
    bool encryption = false;
    pai::Tech tech = pai::Tech::XgsPon;
    std::uint32_t keepalive_ms = 1000;
    std::uint32_t los_threshold = 3;
};

void usage() {
    std::println(stderr, R"(usage: paictl <command> [options]

commands:
  info       print driver identity and capabilities
  bringup    discover, activate and provision ONUs; optional OMCI MIB upload and fault test
  events     enable PON ports and print every event for --duration seconds

options:
  --driver NAME|PATH     driver to load (default vpai)
  -c KEY=VALUE           driver configuration (repeatable)
  --pons N               PON ports to enable (default 1)
  --onus N               ONUs expected across all PONs (default 8)
  --tech gpon|xgspon|ngpon2
  --timeout S            bring-up deadline in seconds (default 120)
  --duration S           events: how long to listen (default 10)
  --auth                 password authentication (password = serial number)
  --encryption           run the key exchange on activation
  --mib-upload           OMCI MIB reset + upload on every ONU
  --fault-test           after bring-up: inject LOS and power-off on two ONUs and check alarms
  --warm-restart-test    after bring-up: warm-restart the driver, replay, and check no ONU dropped
  --olt-ids A,B,...      drive several OLT chips (one context each, one thread);
                         --pons/--onus apply per OLT
  --protection-test      pair PON i with a protect port at index pons+i (Type-B), then cut
                         the working feeder of PON 0 and check switchover and revert
  --keepalive-ms N       ONU liveness probe period (default 1000)
  --los-threshold N      missed probes before LOS (default 3))");
}

std::optional<Options> parse(int argc, char** argv) {
    if (argc < 2) return std::nullopt;
    Options o;
    o.command = argv[1];
    for (int i = 2; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto next = [&]() -> std::string_view { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--driver") o.driver = next();
        else if (a == "-c") {
            const std::string kv(next());
            const auto eq = kv.find('=');
            if (eq == std::string::npos) return std::nullopt;
            o.config.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        } else if (a == "--pons") o.pons = std::stoul(std::string(next()));
        else if (a == "--onus") o.onus = std::stoul(std::string(next()));
        else if (a == "--timeout") o.timeout_s = std::stoi(std::string(next()));
        else if (a == "--duration") o.duration_s = std::stoi(std::string(next()));
        else if (a == "--auth") o.auth = true;
        else if (a == "--encryption") o.encryption = true;
        else if (a == "--mib-upload") o.mib_upload = true;
        else if (a == "--fault-test") o.fault_test = true;
        else if (a == "--warm-restart-test") o.warm_restart_test = true;
        else if (a == "--protection-test") o.protection = true;
        else if (a == "--olt-ids") {
            const std::string list(next());
            for (std::size_t pos = 0; pos < list.size();) {
                auto end = list.find(',', pos);
                if (end == std::string::npos) end = list.size();
                if (end > pos) o.olt_ids.push_back(list.substr(pos, end - pos));
                pos = end + 1;
            }
        }
        else if (a == "--keepalive-ms") o.keepalive_ms = std::stoul(std::string(next()));
        else if (a == "--los-threshold") o.los_threshold = std::stoul(std::string(next()));
        else if (a == "--tech") {
            const auto t = next();
            o.tech = t == "gpon" ? pai::Tech::Gpon : t == "ngpon2" ? pai::Tech::NgPon2 : pai::Tech::XgsPon;
        } else {
            return std::nullopt;
        }
    }
    return o;
}

std::vector<std::uint8_t> bytes_of(const json& j) {
    const auto s = j.dump();
    return {s.begin(), s.end()};
}

// --- OMCI helpers (JSON envelope as reported by OmciFormat::Json) ---------

pai::Task<std::optional<json>> omci_request(pai::OmciChannel& ch, json req, Clock::duration timeout) {
    const auto tci = req.at("tci").get<int>();
    if (!ch.send(bytes_of(req))) co_return std::nullopt;
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        auto raw = co_await ch.receive(deadline - Clock::now());
        if (!raw) break;
        json rsp = json::parse(raw->begin(), raw->end(), nullptr, false);
        if (rsp.is_object() && rsp.value("ak", false) && rsp.value("tci", -1) == tci) co_return rsp;
    }
    co_return std::nullopt;
}

// --- OMCI helpers (G.988 baseline, OmciFormat::G988Binary) ----------------

pai::Task<std::optional<pai_tools::omci::Frame>> omci_request(pai::OmciChannel& ch, std::vector<std::uint8_t> req,
                                                             Clock::duration timeout) {
    const auto tci = static_cast<std::uint16_t>(req[0] << 8 | req[1]);
    if (!ch.send(req)) co_return std::nullopt;
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        auto raw = co_await ch.receive(deadline - Clock::now());
        if (!raw) break;
        auto rsp = pai_tools::omci::parse(*raw);
        if (rsp && rsp->ak && rsp->tci == tci) co_return rsp;
    }
    co_return std::nullopt;
}

pai::Task<int> mib_upload_binary(pai::Onu onu) {
    namespace o = pai_tools::omci;
    auto ch = onu.open_omci();
    std::uint16_t tci = 0x8001;
    auto reset = co_await omci_request(ch, o::request(tci++, o::kMibReset, 2, 0), 5s);
    if (!reset || reset->contents[0] != 0) co_return -1;
    auto up = co_await omci_request(ch, o::request(tci++, o::kMibUpload, 2, 0), 5s);
    if (!up) co_return -1;
    const int count = up->u16(0);
    for (int i = 0; i < count; ++i) {
        auto nx = co_await omci_request(
            ch, o::request(tci++, o::kMibUploadNext, 2, 0, {static_cast<std::uint8_t>(i >> 8), static_cast<std::uint8_t>(i)}),
            5s);
        if (!nx || nx->u16(0) == 0) co_return -1;
    }
    co_return count;
}

pai::Task<int> mib_upload(pai::Onu onu, bool binary) {
    if (binary) co_return co_await mib_upload_binary(onu);
    auto ch = onu.open_omci();
    int tci = 1;
    auto reset = co_await omci_request(ch, json{{"tci", tci++}, {"op", 0x0F}, {"device_id", 10}, {"class", 2}, {"instance", 0}}, 5s);
    if (!reset || reset->value("result", 0) != 0) co_return -1;
    auto up = co_await omci_request(ch, json{{"tci", tci++}, {"op", 0x0D}, {"device_id", 10}, {"class", 2}, {"instance", 0}}, 5s);
    if (!up) co_return -1;
    const int count = up->value("extra", json::object()).value("upload_count", 0);
    for (int i = 0; i < count; ++i) {
        auto nx = co_await omci_request(
            ch, json{{"tci", tci++}, {"op", 0x0E}, {"device_id", 10}, {"class", 2}, {"instance", 0}, {"extra", {{"seq", i}}}}, 5s);
        if (!nx || nx->value("result", 0) != 0) co_return -1;
    }
    co_return count;
}

// --- bring-up -------------------------------------------------------------

struct OnuRecord {
    pai::Onu onu;
    pai::PonPort pon;
    std::uint32_t pon_index = 0;
    std::uint16_t onu_id = 0;
    pai::SerialNumber sn;
    Clock::time_point discovered;
    std::optional<Clock::duration> activation_time;
    bool provisioned = false;
    std::vector<pai::ObjectId> flows;
    int mib_entries = -1;
    std::string error;
    bool done = false;
};

struct Bringup {
    pai::Context* ctx;
    const Options& opt;
    pai::Config config;  // this OLT's driver configuration
    pai::DbaProfile profile;
    std::vector<pai::PonPort> pons;
    std::vector<pai::PonPort> protect_ports;
    std::vector<pai::ProtectionGroup> groups;
    std::map<pai::ObjectId, std::uint32_t> pon_index;
    std::map<pai::SerialNumber, std::shared_ptr<OnuRecord>> onus;
    std::map<std::uint32_t, std::uint16_t> next_id;
    std::size_t finished = 0;
    bool omci_binary = false;
};

// 1:1 VLANs: the subscriber's C-VID 10 travels as a per-ONU VID on the PON
// side (unique per PON port); the S-tag is pushed by the SAI switch at the NNI.
constexpr std::uint16_t kSubscriberVid = 10;

pai::GemPortSpec gem_spec(const OnuRecord& r, std::uint16_t gem_id) {
    // Stand-in for the SAI bridge port OID a SAI switch would hand out.
    const std::uint64_t bridge_port = (std::uint64_t{0x3a} << 48) | (std::uint64_t{r.pon_index} << 16) | gem_id;
    return {.gem_id = gem_id, .sai_bridge_port = bridge_port};
}

pai::Expected<std::vector<pai::ObjectId>> create_flows(pai::GemPort& gem, const OnuRecord& r) {
    const auto line_vid = static_cast<std::uint16_t>(2 + r.onu_id);
    std::vector<pai::ObjectId> ids;
    for (const pai::FlowSpec& s :
         {pai::FlowSpec{.direction = pai::FlowDirection::Upstream,
                        .match_outer_vid = kSubscriberVid,
                        .action = pai::VlanAction::Translate,
                        .action_vid = line_vid},
          pai::FlowSpec{.direction = pai::FlowDirection::Downstream,
                        .match_outer_vid = line_vid,
                        .action = pai::VlanAction::Translate,
                        .action_vid = kSubscriberVid}}) {
        auto f = gem.create_flow(s);
        if (!f) return std::unexpected(f.error());
        ids.push_back(f->id());
    }
    return ids;
}

pai::Task<void> bring_one(Bringup& b, std::shared_ptr<OnuRecord> r) {
    auto act = co_await r->onu.activate(std::chrono::seconds(b.opt.timeout_s));
    if (!act) {
        r->error = act.error().describe();
    } else {
        r->activation_time = Clock::now() - r->discovered;
        const auto alloc = static_cast<std::uint16_t>(1024 + r->onu_id);
        auto tc = r->onu.create_tcont({.alloc_id = alloc, .dba_profile = b.profile.id()});
        if (!tc) {
            r->error = "tcont: " + tc.error().describe();
        } else {
            auto sub = b.ctx->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::TcontStateChanged),
                                        .object = tc->id()});
            auto gem = tc->create_gem_port(gem_spec(*r, alloc));
            if (!gem) r->error = "gem: " + gem.error().describe();
            if (gem) {
                if (auto flows = create_flows(*gem, *r)) r->flows = std::move(*flows);
                else r->error = "flow: " + flows.error().describe();
            }
            auto st = tc->state();
            while (gem && st && *st != pai::TcontState::Assigned) {
                auto ev = co_await sub.next(10s);
                if (!ev) break;
                st = tc->state();
            }
            r->provisioned = gem && r->error.empty() && st && *st == pai::TcontState::Assigned;
            if (gem && r->error.empty() && !r->provisioned) r->error = "Assign_Alloc-ID not acknowledged";
        }
        if (b.opt.mib_upload && r->error.empty()) {
            r->mib_entries = co_await mib_upload(r->onu, b.omci_binary);
            if (r->mib_entries < 0) r->error = "OMCI MIB upload failed";
        }
    }
    r->done = true;
    ++b.finished;
}

std::string percentile(std::vector<double> v, double p) {
    if (v.empty()) return "n/a";
    std::ranges::sort(v);
    return std::format("{:.0f}ms", v[std::min(v.size() - 1, static_cast<std::size_t>(p * (v.size() - 1)))]);
}

// Waits until `pred` holds for an event on `sub`, up to `timeout`.
template <class Pred>
pai::Task<bool> wait_for(pai::Subscription& sub, Clock::duration timeout, Pred pred) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        auto ev = co_await sub.next(deadline - Clock::now());
        if (!ev) co_return false;
        std::println("  event: {}", pai::describe(*ev));
        if (pred(*ev)) co_return true;
    }
    co_return false;
}

bool alarm_is(const pai::Event& e, pai::OnuAlarm a, bool raised) {
    auto* x = e.as<pai::OnuAlarmChanged>();
    return x && x->alarm == a && x->raised == raised;
}

bool reached(const pai::Event& e, pai::OnuState s) {
    auto* x = e.as<pai::OnuStateChanged>();
    return x && x->to == s;
}

pai::PonPortSpec pon_spec(const Options& opt, std::uint32_t index) {
    return {.index = index,
            .tech = opt.tech,
            .admin_up = true,
            .auth = opt.auth ? pai::AuthMode::Password : pai::AuthMode::SerialNumber,
            .encryption = opt.encryption,
            .keepalive_ms = opt.keepalive_ms,
            .los_threshold = opt.los_threshold};
}

pai::OnuSpec onu_spec(const Options& opt, const OnuRecord& r) {
    return {.serial = r.sn, .onu_id = r.onu_id, .password = opt.auth ? r.sn.to_string() : std::string{}};
}

pai::ProtectionGroupSpec group_spec(const Bringup& b, std::uint32_t i) {
    return {.working = b.pons[i].id(), .protect = b.protect_ports[i].id(), .revertive = true, .wtr_sec = 2, .hold_off_ms = 50};
}

// Creates the protect ports and groups for every working port in `b.pons`.
pai::Expected<void> create_groups(pai::Context& ctx, Bringup& b) {
    b.protect_ports.clear();
    b.groups.clear();
    for (std::uint32_t i = 0; i < b.pons.size(); ++i) {
        auto p = ctx.create_pon_port(pon_spec(b.opt, static_cast<std::uint32_t>(b.pons.size()) + i));
        if (!p) return std::unexpected(p.error());
        b.protect_ports.push_back(*p);
        auto g = ctx.create_protection_group(group_spec(b, i));
        if (!g) return std::unexpected(g.error());
        b.groups.push_back(*g);
    }
    return {};
}

pai::Expected<pai::Onu> create_onu(Bringup& b, const OnuRecord& r) {
    const auto spec = onu_spec(b.opt, r);
    return b.opt.protection ? b.groups[r.pon_index].create_onu(spec) : b.pons[r.pon_index].create_onu(spec);
}

constexpr pai::DbaProfileSpec kProfile{.assured_bps = 10'000'000, .max_bps = 100'000'000};

pai::Expected<void> inject(pai::Context& ctx, json cmd) {
    return ctx.set(ctx.olt(), pai::ObjectType::Olt, VPAI_OLT_ATTR_INJECT_COMMAND, bytes_of(cmd));
}

pai::Task<json> fault_test(Bringup& b, std::shared_ptr<OnuRecord> los_onu, std::shared_ptr<OnuRecord> dg_onu) {
    json out;
    const auto ka = std::chrono::milliseconds(b.opt.keepalive_ms) * (b.opt.los_threshold + 2);

    auto lsub = b.ctx->subscribe({.object = los_onu->onu.id()});
    std::println("fault test 1: inject_los on {} (pon {} onu {})", los_onu->sn.to_string(), los_onu->pon_index,
                 los_onu->onu_id);
    const auto t0 = Clock::now();
    if (auto r = inject(*b.ctx, {{"kind", "inject_los"}, {"pon", los_onu->pon_index}, {"onu", los_onu->onu_id}}); !r)
        co_return json{{"error", r.error().describe()}};
    const bool los_raised = co_await wait_for(lsub, ka + 10s, [](auto& e) { return alarm_is(e, pai::OnuAlarm::Los, true); });
    bool back = false, los_cleared = false;
    if (los_raised)
        co_await wait_for(lsub, 30s, [&](auto& e) {
            back = back || reached(e, pai::OnuState::O5);
            los_cleared = los_cleared || alarm_is(e, pai::OnuAlarm::Los, false);
            return back && los_cleared;
        });
    out["los"] = {{"onu", los_onu->sn.to_string()},
                  {"raised", los_raised},
                  {"reactivated", back},
                  {"cleared", los_cleared},
                  {"recovery_ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count()}};

    auto dsub = b.ctx->subscribe({.object = dg_onu->onu.id()});
    std::println("fault test 2: onu_power_off on {} (pon {} onu {})", dg_onu->sn.to_string(), dg_onu->pon_index,
                 dg_onu->onu_id);
    if (auto r = inject(*b.ctx, {{"kind", "onu_power_off"}, {"pon", dg_onu->pon_index}, {"onu", dg_onu->onu_id}}); !r)
        co_return json{{"error", r.error().describe()}};
    const bool dg = co_await wait_for(dsub, 10s, [](auto& e) { return alarm_is(e, pai::OnuAlarm::DyingGasp, true); });
    const bool dg_los = dg && co_await wait_for(dsub, ka + 10s, [](auto& e) { return alarm_is(e, pai::OnuAlarm::Los, true); });
    // Addressed by serial number: a deactivated ONU no longer owns its ONU-ID.
    json on = {{"kind", "onu_power_on"}, {"pon", dg_onu->pon_index}, {"sn", json::array()}};
    for (auto byte : dg_onu->sn.bytes) on["sn"].push_back(byte);
    if (auto r = inject(*b.ctx, on); !r) co_return json{{"error", r.error().describe()}};
    const bool dg_back = co_await wait_for(dsub, 30s, [](auto& e) { return reached(e, pai::OnuState::O5); });
    out["dying_gasp"] = {{"onu", dg_onu->sn.to_string()}, {"dg_raised", dg}, {"los_raised", dg_los}, {"reactivated", dg_back}};

    // The ONU keeps answering after Deactivate_ONU-ID (vpai impairment).
    std::println("fault test 3: deactivation failure on {} (pon {} onu {})", los_onu->sn.to_string(),
                 los_onu->pon_index, los_onu->onu_id);
    auto impair = [&](bool ignore) {
        json j = {{"sn", json::array()}, {"ignore_deactivate", ignore}};
        for (auto byte : los_onu->sn.bytes) j["sn"].push_back(byte);
        return b.ctx->set(b.ctx->olt(), pai::ObjectType::Olt, VPAI_OLT_ATTR_IMPAIR, bytes_of(j));
    };
    if (auto r = impair(true); !r) co_return json{{"error", r.error().describe()}};
    if (auto r = los_onu->onu.deactivate(); !r) co_return json{{"error", r.error().describe()}};
    const bool df = co_await wait_for(lsub, 10s, [](auto& e) { return alarm_is(e, pai::OnuAlarm::DeactivationFailure, true); });
    if (auto r = impair(false); !r) co_return json{{"error", r.error().describe()}};
    const bool df_cleared =
        co_await wait_for(lsub, 10s, [](auto& e) { return alarm_is(e, pai::OnuAlarm::DeactivationFailure, false); });
    const bool df_back = (co_await los_onu->onu.activate(30s)).has_value();
    out["deactivation_failure"] = {{"onu", los_onu->sn.to_string()}, {"raised", df}, {"cleared", df_cleared},
                                   {"reactivated", df_back}};
    out["passed"] = los_raised && back && los_cleared && dg && dg_los && dg_back && df && df_cleared && df_back;
    co_return out;
}

pai::Task<json> warm_restart_test(std::unique_ptr<pai::Context>& ctx, Bringup& b);

std::string olt_name(const pai::Config& cfg) {
    std::string id;
    for (const auto& [k, v] : cfg)
        if (k == "olt_id") id = v;
    return id;
}
pai::Task<json> protection_test(Bringup& b);

pai::Task<json> run_bringup(std::unique_ptr<pai::Context>& owner, const Options& opt, pai::Config config) {
    auto& ctx = *owner;
    Bringup b{&ctx, opt, std::move(config)};
    b.omci_binary = ctx.omci_format() == pai::OmciFormat::G988Binary;
    auto prof = ctx.create_dba_profile(kProfile);
    if (!prof) co_return json{{"error", "dba profile: " + prof.error().describe()}, {"passed", false}};
    b.profile = *prof;

    auto disc = ctx.subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered)});
    for (std::uint32_t i = 0; i < opt.pons; ++i) {
        auto pon = ctx.create_pon_port(pon_spec(opt, i));
        if (!pon) co_return json{{"error", std::format("pon {}: {}", i, pon.error().describe())}, {"passed", false}};
        b.pons.push_back(*pon);
        b.pon_index[pon->id()] = i;
    }
    if (opt.protection) {
        if (auto r = create_groups(ctx, b); !r)
            co_return json{{"error", "protection groups: " + r.error().describe()}, {"passed", false}};
    }

    const auto start = Clock::now();
    const auto deadline = start + std::chrono::seconds(opt.timeout_s);
    std::println("bring-up: {} PON(s), expecting {} ONU(s), driver {} {}", opt.pons, opt.onus, ctx.driver_name(),
                 olt_name(b.config));
    auto last_report = start;
    while (Clock::now() < deadline && (b.onus.size() < opt.onus || b.finished < b.onus.size())) {
        auto ev = co_await disc.next(200ms);
        if (ev) {
            const auto& d = std::get<pai::OnuDiscovered>(ev->data);
            if (!b.onus.contains(d.serial)) {
                const auto idx = b.pon_index.at(ev->pon);
                auto& id = b.next_id[idx];
                auto r = std::make_shared<OnuRecord>();
                r->pon = b.pons[idx];
                r->pon_index = idx;
                r->onu_id = ++id;
                r->sn = d.serial;
                r->discovered = Clock::now();
                auto onu = create_onu(b, *r);
                if (!onu) {
                    std::println(stderr, "create onu {}: {}", d.serial.to_string(), onu.error().describe());
                    continue;
                }
                r->onu = *onu;
                b.onus[d.serial] = r;
                ctx.loop().spawn(bring_one(b, r));
            }
        }
        if (Clock::now() - last_report > 5s) {
            last_report = Clock::now();
            std::println("  {} discovered {} / finished {} ({}s)", olt_name(b.config), b.onus.size(), b.finished,
                         std::chrono::duration_cast<std::chrono::seconds>(last_report - start).count());
        }
    }

    std::vector<double> act_ms;
    std::size_t active = 0, provisioned = 0, flows = 0, mib_ok = 0;
    std::vector<std::shared_ptr<OnuRecord>> good;
    json failures = json::array();
    for (auto& [_, r] : b.onus) {
        if (r->activation_time) {
            ++active;
            act_ms.push_back(std::chrono::duration<double, std::milli>(*r->activation_time).count());
        }
        if (r->provisioned) ++provisioned;
        flows += r->flows.size();
        if (r->mib_entries >= 0) ++mib_ok;
        if (r->provisioned && r->error.empty()) good.push_back(r);
        if (!r->error.empty() || !r->done) failures.push_back({{"sn", r->sn.to_string()}, {"error", r->done ? r->error : "unfinished"}});
    }
    const auto total = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();

    json summary = {{"expected", opt.onus},
                    {"discovered", b.onus.size()},
                    {"activated", active},
                    {"provisioned", provisioned},
                    {"flows", flows},
                    {"total_ms", total},
                    {"activation_p50", percentile(act_ms, 0.5)},
                    {"activation_p99", percentile(act_ms, 0.99)},
                    {"failures", failures.size() > 20 ? json(failures.size()) : failures}};
    if (opt.mib_upload) summary["mib_uploaded"] = mib_ok;

    bool ok = b.onus.size() >= opt.onus && active == b.onus.size() && provisioned == b.onus.size() &&
              (!opt.mib_upload || mib_ok == b.onus.size());
    if (opt.fault_test) {
        // Both faults on the same PON, on two different ONUs.
        std::shared_ptr<OnuRecord> second;
        for (auto& r : good)
            if (r != good.front() && r->pon_index == good.front()->pon_index) second = r;
        if (!second) {
            summary["fault_test"] = "skipped: need two provisioned ONUs on one PON";
            ok = false;
        } else {
            auto ft = co_await fault_test(b, good.front(), second);
            ok = ok && ft.value("passed", false);
            summary["fault_test"] = ft;
        }
    }
    if (opt.protection) {
        auto pt = co_await protection_test(b);
        ok = ok && pt.value("passed", false);
        summary["protection_test"] = pt;
    }
    if (opt.warm_restart_test) {
        auto wr = co_await warm_restart_test(owner, b);
        ok = ok && wr.value("passed", false);
        summary["warm_restart_test"] = wr;
    }
    summary["passed"] = ok;
    co_return summary;
}

// Warm-restarts the driver under a live PON: saves state, reopens with
// pai.warm_boot=1, replays the configuration bring-up created, and checks that
// every ONU kept its object ID and stayed in O5 throughout.
pai::Task<json> warm_restart_test(std::unique_ptr<pai::Context>& ctx, Bringup& b) {
    const auto& opt = b.opt;
    auto ms = [](Clock::duration d) { return std::chrono::duration_cast<std::chrono::milliseconds>(d).count(); };
    if (!ctx->supports_warm_restart()) co_return json{{"error", "driver does not support warm restart"}};
    std::println("warm restart test {}: {} ONU(s)", olt_name(b.config), b.onus.size());

    const auto t0 = Clock::now();
    if (auto r = ctx->shutdown_warm(); !r) co_return json{{"error", "shutdown_warm: " + r.error().describe()}};
    const auto t1 = Clock::now();
    auto cfg = b.config;
    cfg.emplace_back(PAI_CONFIG_WARM_BOOT, "1");
    cfg.emplace_back(PAI_CONFIG_RECONCILE_WINDOW_MS, "0");
    auto next = pai::Context::open(opt.driver, cfg, &ctx->loop());
    if (!next) co_return json{{"error", "reopen: " + next.error().describe()}};
    const auto t2 = Clock::now();
    {
        auto old = std::move(ctx);
        ctx = std::move(*next);
    }
    b.ctx = ctx.get();
    auto sub = ctx->subscribe({.kinds = pai::EventFilter::mask({pai::EventKind::OnuStateChanged,
                                                                pai::EventKind::OnuAlarmChanged,
                                                                pai::EventKind::PonStateChanged})});
    const bool warm = ctx->warm_booted();

    // Replay exactly what bring-up created.
    std::size_t same_id = 0, same_flows = 0, in_o5 = 0, replayed = 0;
    json mismatches = json::array();
    auto note = [&](const OnuRecord& r, const std::string& what) {
        if (mismatches.size() < 20) mismatches.push_back({{"sn", r.sn.to_string()}, {"error", what}});
    };
    auto prof = ctx->create_dba_profile(kProfile);
    if (!prof) co_return json{{"error", "replay profile: " + prof.error().describe()}};
    const bool same_profile = prof->id() == b.profile.id();
    b.profile = *prof;
    std::size_t same_pons = 0;
    for (std::uint32_t i = 0; i < b.pons.size(); ++i) {
        auto p = ctx->create_pon_port(pon_spec(opt, i));
        if (!p) co_return json{{"error", std::format("replay pon {}: {}", i, p.error().describe())}};
        same_pons += p->id() == b.pons[i].id();
        b.pons[i] = *p;
    }
    std::size_t expected_pons = b.pons.size();
    if (opt.protection) {
        const auto old_groups = b.groups;
        const auto old_protect = b.protect_ports;
        if (auto r = create_groups(*ctx, b); !r) co_return json{{"error", "replay groups: " + r.error().describe()}};
        for (std::size_t i = 0; i < b.groups.size(); ++i) {
            same_pons += b.protect_ports[i].id() == old_protect[i].id();
            same_pons += b.groups[i].id() == old_groups[i].id();
        }
        expected_pons += 2 * b.groups.size();
    }
    for (auto& [_, r] : b.onus) {
        if (!r->onu) continue;
        const auto old_id = r->onu.id();
        auto onu = create_onu(b, *r);
        if (!onu) {
            note(*r, "onu: " + onu.error().describe());
            continue;
        }
        r->onu = *onu;
        if (!r->provisioned) continue;  // replayed so it survives reconcile; nothing to check
        ++replayed;
        const auto alloc = static_cast<std::uint16_t>(1024 + r->onu_id);
        auto tc = onu->create_tcont({.alloc_id = alloc, .dba_profile = b.profile.id()});
        auto gem = tc ? tc->create_gem_port(gem_spec(*r, alloc)) : pai::Expected<pai::GemPort>(std::unexpected(tc.error()));
        if (!gem) {
            note(*r, "tcont/gem: " + gem.error().describe());
            continue;
        }
        auto flows = create_flows(*gem, *r);
        if (!flows) {
            note(*r, "flow: " + flows.error().describe());
            continue;
        }
        if (*flows != r->flows) note(*r, "flow IDs changed");
        else ++same_flows;
        same_id += onu->id() == old_id;
        r->pon = b.pons[r->pon_index];
        auto st = onu->state();
        if (st && *st == pai::OnuState::O5) ++in_o5;
        else note(*r, "not in O5 after restart");
    }
    const auto t3 = Clock::now();
    auto removed = ctx->end_reconcile();

    // Several keepalive periods: any LOS or re-ranging caused by the restart shows up here.
    std::size_t changes = 0;
    const auto settle = std::chrono::milliseconds(opt.keepalive_ms) * (opt.los_threshold + 2);
    const auto until = Clock::now() + settle;
    while (Clock::now() < until) {
        auto ev = co_await sub.next(until - Clock::now());
        if (!ev) break;
        if (changes++ < 5) std::println("  unexpected event: {}", pai::describe(*ev));
    }
    std::size_t still_o5 = 0;
    for (auto& [_, r] : b.onus)
        if (r->provisioned)
            if (auto st = r->onu.state(); st && *st == pai::OnuState::O5) ++still_o5;

    json out = {{"warm_booted", warm},
                {"shutdown_ms", ms(t1 - t0)},
                {"reopen_ms", ms(t2 - t1)},
                {"replay_ms", ms(t3 - t2)},
                {"replayed", replayed},
                {"same_ids", same_id},
                {"same_flows", same_flows},
                {"in_o5", in_o5},
                {"still_o5", still_o5},
                {"events_after_restart", changes},
                {"removed", removed ? json(*removed) : json(removed.error().describe())}};
    if (!mismatches.empty()) out["mismatches"] = mismatches;
    out["passed"] = warm && same_profile && same_pons == expected_pons && same_id == replayed &&
                    same_flows == replayed && in_o5 == replayed &&
                    still_o5 == replayed && changes == 0 && removed && *removed == 0;
    co_return out;
}

// Cuts the working feeder of the first group, waits for every ONU on it to
// be re-ranged on the protect port without LOS, then repairs the fibre and
// waits for the revertive switch back after WTR.
pai::Task<json> protection_test(Bringup& b) {
    auto& ctx = *b.ctx;
    auto ms = [](Clock::duration d) { return std::chrono::duration_cast<std::chrono::milliseconds>(d).count(); };
    std::set<pai::ObjectId> members;
    for (auto& [_, r] : b.onus)
        if (r->pon_index == 0 && r->provisioned) members.insert(r->onu.id());
    if (b.groups.empty() || members.empty()) co_return json{{"error", "no provisioned ONUs on group 0"}};
    auto& g = b.groups[0];
    std::println("protection test {}: {} ONU(s) on group 0x{:x}", olt_name(b.config), members.size(), g.id().raw);
    auto sub = ctx.subscribe({.kinds = pai::EventFilter::mask({pai::EventKind::ProtectionSwitched,
                                                               pai::EventKind::OnuStateChanged,
                                                               pai::EventKind::OnuAlarmChanged})});

    struct Leg {
        bool switched = false;
        std::uint32_t reason = 0;
        std::size_t back = 0;
        std::size_t los = 0;
        std::int64_t switch_ms = -1;
        std::int64_t restored_ms = -1;
    };
    auto leg = [&](pai::ObjectId to, Clock::duration timeout) -> pai::Task<Leg> {
        Leg l;
        std::set<pai::ObjectId> back;
        const auto t0 = Clock::now();
        const auto deadline = t0 + timeout;
        while (Clock::now() < deadline && (!l.switched || back.size() < members.size())) {
            auto ev = co_await sub.next(deadline - Clock::now());
            if (!ev) break;
            if (auto* p = ev->as<pai::ProtectionSwitched>(); p && ev->object == g.id() && ev->pon == to) {
                l.switched = true;
                l.reason = static_cast<std::uint32_t>(p->reason);
                l.switch_ms = ms(Clock::now() - t0);
            } else if (auto* s = ev->as<pai::OnuStateChanged>();
                       s && l.switched && s->to == pai::OnuState::O5 && members.contains(ev->object)) {
                back.insert(ev->object);
            } else if (auto* a = ev->as<pai::OnuAlarmChanged>(); a && a->alarm == pai::OnuAlarm::Los && a->raised) {
                ++l.los;
            }
        }
        l.back = back.size();
        if (l.back == members.size()) l.restored_ms = ms(Clock::now() - t0);
        co_return l;
    };
    auto to_json = [&](const Leg& l) {
        return json{{"switched", l.switched}, {"reason", l.reason},      {"back_in_o5", l.back},
                    {"los", l.los},           {"switch_ms", l.switch_ms}, {"all_o5_ms", l.restored_ms}};
    };

    const auto working = b.pons[0];
    const auto protect = b.protect_ports[0];
    if (auto r = ctx.set(working.id(), pai::ObjectType::PonPort, VPAI_PON_ATTR_TRUNK_FAIL, true); !r)
        co_return json{{"error", r.error().describe()}};
    const auto fail = co_await leg(protect.id(), 15s);
    const bool on_protect = g.active_port() && *g.active_port() == protect.id();
    if (auto r = ctx.set(working.id(), pai::ObjectType::PonPort, VPAI_PON_ATTR_TRUNK_FAIL, false); !r)
        co_return json{{"error", r.error().describe()}};
    const auto revert = co_await leg(working.id(), 20s);
    const bool on_working = g.active_port() && *g.active_port() == working.id();

    const auto ok = [&](const Leg& l, pai::SwitchReason why) {
        return l.switched && l.reason == static_cast<std::uint32_t>(why) && l.back == members.size() && l.los == 0;
    };
    co_return json{{"onus", members.size()},
                   {"working_cut", to_json(fail)},
                   {"revert", to_json(revert)},
                   {"passed", ok(fail, pai::SwitchReason::SignalFail) && on_protect &&
                                  ok(revert, pai::SwitchReason::WtrExpired) && on_working}};
}

pai::Task<int> run_events(pai::Context& ctx, const Options& opt) {
    auto sub = ctx.subscribe();
    for (std::uint32_t i = 0; i < opt.pons; ++i)
        if (auto p = ctx.create_pon_port({.index = i, .tech = opt.tech, .admin_up = true}); !p)
            std::println(stderr, "pon {}: {}", i, p.error().describe());
    const auto deadline = Clock::now() + std::chrono::seconds(opt.duration_s);
    while (Clock::now() < deadline) {
        auto ev = co_await sub.next(deadline - Clock::now());
        if (ev) std::println("{}", pai::describe(*ev));
    }
    co_return 0;
}

int run_info(pai::Context& ctx) {
    std::println("driver: {}", ctx.driver_name());
    for (const auto& m : pai::attrs_of(pai::ObjectType::Olt))
        if (auto v = ctx.olt_attr(m.id)) std::println("  olt.{} = {}", m.name, pai::format_value(*v));
    for (auto t : {pai::ObjectType::PonPort, pai::ObjectType::Onu, pai::ObjectType::Tcont, pai::ObjectType::GemPort,
                   pai::ObjectType::DbaProfile, pai::ObjectType::Transceiver, pai::ObjectType::Flow}) {
        std::println("  {}: {}", pai::to_string(t), ctx.supports(t) ? "supported" : "not supported");
        if (!ctx.supports(t)) continue;
        for (const auto& m : pai::attrs_of(t)) {
            auto cap = ctx.capability(t, m.id);
            if (!cap) continue;
            std::string range = cap->has_range ? std::format(" [{}..{}]", cap->min_value, cap->max_value) : "";
            std::println("    {:<16} create={} set={} get={}{}", m.name, cap->create_implemented ? 'y' : 'n',
                         cap->set_implemented ? 'y' : 'n', cap->get_implemented ? 'y' : 'n', range);
        }
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    auto opt = parse(argc, argv);
    if (!opt || (opt->command != "info" && opt->command != "bringup" && opt->command != "events")) {
        usage();
        return 64;
    }
    // Owned here rather than by a context: it is shared by every OLT and
    // survives a warm restart.
    pai::RunLoop loop;
    std::vector<std::string> ids = opt->olt_ids;
    if (ids.empty()) ids.emplace_back();
    std::vector<pai::Config> configs;
    std::vector<std::unique_ptr<pai::Context>> ctxs;
    for (const auto& id : ids) {
        auto cfg = opt->config;
        if (!id.empty()) cfg.emplace_back("olt_id", id);
        auto ctx = pai::Context::open(opt->driver, cfg, &loop);
        if (!ctx) {
            std::println(stderr, "paictl: {}{}", id.empty() ? "" : id + ": ", ctx.error().describe());
            return 1;
        }
        configs.push_back(std::move(cfg));
        ctxs.push_back(std::move(*ctx));
    }
    auto& c = *ctxs.front();
    if (opt->command == "info") return run_info(c);
    if (opt->command == "events") return loop.block_on(run_events(c, *opt));

    if (ctxs.size() == 1) {
        auto summary = loop.block_on(run_bringup(ctxs.front(), *opt, configs.front()));
        std::println("SUMMARY {}", summary.dump());
        return summary.value("passed", false) ? 0 : 2;
    }
    // Every OLT concurrently on the one loop thread.
    std::vector<json> results(ctxs.size());
    std::size_t done = 0;
    auto one = [&](std::size_t i) -> pai::Task<void> {
        results[i] = co_await run_bringup(ctxs[i], *opt, configs[i]);
        ++done;
    };
    for (std::size_t i = 0; i < ctxs.size(); ++i) loop.spawn(one(i));
    loop.block_on([&]() -> pai::Task<void> {
        while (done < ctxs.size()) co_await loop.sleep_for(50ms);
    }());
    json summary = {{"olts", json::object()}};
    bool ok = true;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        ok = ok && results[i].value("passed", false);
        summary["olts"][ids[i]] = results[i];
    }
    summary["passed"] = ok;
    std::println("SUMMARY {}", summary.dump());
    return ok ? 0 : 2;
}
