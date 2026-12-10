// Driver conformance suite; see docs/conformance.md. Runs against vpai's
// in-process loopback by default. PAI_CONFORMANCE_DRIVER (and
// PAI_CONFORMANCE_CONFIG="k=v,k=v") point it at another driver whose PON
// ports 0 and 1 reach the same splitter with at least four ONUs behind it.
#include <coroutine>
#include <expected>
#include <variant>
#include <array>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <unistd.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <pai/test/pai_fixture.h>

#include "omci_baseline.h"
#include "report.h"

import pai;

using namespace std::chrono_literals;
using json = nlohmann::json;

namespace {

pai::Config parse_kv(const char* env) {
    pai::Config c;
    std::string s = env ? env : "";
    for (std::size_t pos = 0; pos < s.size();) {
        auto end = s.find(',', pos);
        if (end == std::string::npos) end = s.size();
        auto kv = s.substr(pos, end - pos);
        if (auto eq = kv.find('='); eq != std::string::npos) c.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        pos = end + 1;
    }
    return c;
}

bool custom_config() { return std::getenv("PAI_CONFORMANCE_CONFIG") != nullptr; }

pai::Config config() {
    if (custom_config()) return parse_kv(std::getenv("PAI_CONFORMANCE_CONFIG"));
    return {{"transport", "loopback"},  {"loopback.onus", "4"},      {"loopback.sn_interval_ms", "50"},
            {"beacon_ms", "200"},       {"dba_cycle_ms", "100"},     {"discovery_holdoff_ms", "500"},
            {"step_timeout_ms", "300"}, {"loopback.stagger_ms", "1"},   {"omci.format", "g988"}};
}

std::string driver() {
    const char* env = std::getenv("PAI_CONFORMANCE_DRIVER");
    return env ? env : "vpai";
}

pai::Tech tech() {
    const std::string t = std::getenv("PAI_CONFORMANCE_TECH") ? std::getenv("PAI_CONFORMANCE_TECH") : "xgspon";
    if (t == "gpon") return pai::Tech::Gpon;
    if (t == "xgpon") return pai::Tech::XgPon;
    if (t == "ngpon2") return pai::Tech::NgPon2;
    if (t == "50gpon") return pai::Tech::Pon50G;
    return pai::Tech::XgsPon;
}

// The fixture library: PAI_CONFORMANCE_FIXTURE (a path, or "none"), else
// libpai_fixture_<driver name>.so next to the driver, on PAI_DRIVER_PATH or in
// the installed driver directory.
const pai_fixture_api_t* fixture_api(std::string_view driver_name) {
    static std::map<std::string, const pai_fixture_api_t*, std::less<>> cache;
    if (auto it = cache.find(driver_name); it != cache.end()) return it->second;
    std::vector<std::string> candidates;
    const std::string file = std::format("libpai_fixture_{}.so", driver_name);
    if (const char* env = std::getenv("PAI_CONFORMANCE_FIXTURE")) {
        if (std::string_view(env) != "none") candidates.emplace_back(env);
    } else {
        if (const auto d = driver(); d.find('/') != std::string::npos)
            candidates.push_back((std::filesystem::path(d).parent_path() / file).string());
        if (const char* env = std::getenv("PAI_DRIVER_PATH")) {
            std::string_view paths(env);
            for (std::size_t pos = 0; pos <= paths.size();) {
                auto end = std::min(paths.find(':', pos), paths.size());
                if (end > pos) candidates.push_back((std::filesystem::path(paths.substr(pos, end - pos)) / file).string());
                pos = end + 1;
            }
        }
        candidates.push_back((std::filesystem::path(PAI_CONFORMANCE_DRIVER_DIR) / file).string());
    }
    const pai_fixture_api_t* api = nullptr;
    for (const auto& path : candidates) {
        void* dl = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!dl) continue;
        auto get = reinterpret_cast<const pai_fixture_api_t* (*)()>(dlsym(dl, "pai_fixture_get_api"));
        if (get && (api = get()) && api->version >= 1 && api->version <= PAI_FIXTURE_VERSION) {
            conformance::driver_info().fixture = path;
            break;
        }
        api = nullptr;
    }
    cache.emplace(std::string(driver_name), api);
    return api;
}

class Conformance : public ::testing::Test {
protected:
    void SetUp() override {
        auto c = pai::Context::open(driver(), config());
        ASSERT_TRUE(c) << c.error().describe();
        ctx_ = std::move(*c);
        record_driver();
        auto prof = ctx_->create_dba_profile({.assured_bps = 1'000'000, .max_bps = 10'000'000});
        ASSERT_TRUE(prof) << prof.error().describe();
        profile_ = *prof;
    }

    void TearDown() override { close_fixture(); }

    void record_driver() {
        auto& info = conformance::driver_info();
        if (!info.driver.empty()) return;
        const auto text = [&](pai::AttrId a) {
            auto v = ctx_->olt_attr(a);
            auto* s = v ? std::get_if<std::string>(&*v) : nullptr;
            return s ? *s : std::string();
        };
        info.driver = std::string(ctx_->driver_name());
        info.vendor = text(PAI_OLT_ATTR_VENDOR);
        info.model = text(PAI_OLT_ATTR_MODEL);
        info.version = text(PAI_OLT_ATTR_DRIVER_VERSION);
    }

    // True if the fixture can perform `action`; opens it on first use.
    bool fixture(pai_fixture_action_t action) {
        if (!fx_) {
            fx_api_ = fixture_api(ctx_->driver_name());
            if (!fx_api_) return false;
            host_ = {.user = this,
                     .olt = ctx_->olt().raw,
                     .set_bool = [](void* u, pai_object_id_t oid, pai_attr_id_t attr, bool v) {
                         return static_cast<Conformance*>(u)->host_set(oid, attr, v);
                     },
                     .set_u8list = [](void* u, pai_object_id_t oid, pai_attr_id_t attr, const uint8_t* d,
                                      uint32_t n) {
                         return static_cast<Conformance*>(u)->host_set(oid, attr, std::vector<std::uint8_t>(d, d + n));
                     }};
            std::vector<pai_kv_t> kv;
            const auto cfg = parse_kv(std::getenv("PAI_CONFORMANCE_FIXTURE_CONFIG"));
            for (const auto& [k, v] : cfg) kv.push_back({k.c_str(), v.c_str()});
            if (fx_api_->open(&host_, static_cast<std::uint32_t>(kv.size()), kv.data(), &fx_) != PAI_STATUS_SUCCESS)
                fx_ = nullptr;
            if (!fx_) return false;
        }
        return fx_api_->supports(fx_, action);
    }

    void stimulate(pai_fixture_action_t action, const pai::PonPort& p, const pai::Onu* onu = nullptr) {
        pai_fixture_target_t t{.pon_index = *p.index(), .pon_port = p.id().raw, .onu_id = 0, .serial = {}};
        if (onu) {
            t.onu_id = *onu->onu_id();
            t.serial = onu->serial_number()->to_c();
        }
        ASSERT_EQ(fx_api_->apply(fx_, action, &t), PAI_STATUS_SUCCESS);
    }

    // Opens the fixture if needed; true if it can make ONUs send frames.
    bool fixture_sends_frames() {
        fixture(PAI_FIXTURE_ONU_LOS);
        return fx_ && fx_api_->version >= 2 && fx_api_->send_upstream &&
               fx_api_->send_upstream(fx_, nullptr, 0, nullptr, 0) != PAI_STATUS_NOT_SUPPORTED;
    }

    void send_upstream(const pai::PonPort& p, const pai::Onu& onu, std::uint16_t gem_id,
                       const std::vector<std::uint8_t>& frame) {
        pai_fixture_target_t t{.pon_index = *p.index(),
                               .pon_port = p.id().raw,
                               .onu_id = *onu.onu_id(),
                               .serial = onu.serial_number()->to_c()};
        ASSERT_EQ(fx_api_->send_upstream(fx_, &t, gem_id, frame.data(), static_cast<std::uint32_t>(frame.size())),
                  PAI_STATUS_SUCCESS);
    }

    void close_fixture() {
        if (fx_) fx_api_->close(fx_);
        fx_ = nullptr;
    }

    pai_status_t host_set(pai_object_id_t oid, pai_attr_id_t attr, pai::Value v) {
        if (!ctx_) return PAI_STATUS_UNINITIALIZED;
        const pai::ObjectId id{oid};
        auto r = ctx_->set(id, ctx_->type_of(id), attr, v);
        return r ? PAI_STATUS_SUCCESS : static_cast<pai_status_t>(r.error().status);
    }

    template <class T>
    T run(pai::Task<T> t) {
        return ctx_->loop().block_on(std::move(t));
    }

    pai::PonPort pon(pai::AuthMode auth = pai::AuthMode::SerialNumber) {
        auto p = ctx_->create_pon_port({.index = 0,
                                        .tech = tech(),
                                        .admin_up = true,
                                        .auth = auth,
                                        .keepalive_ms = 200,
                                        .los_threshold = 2});
        EXPECT_TRUE(p) << p.error().describe();
        return p ? *p : pai::PonPort{};
    }

    // Collects `n` distinct discovered serial numbers.
    pai::Task<std::vector<pai::SerialNumber>> discover(pai::Subscription& sub, std::size_t n) {
        std::vector<pai::SerialNumber> out;
        while (out.size() < n) {
            auto ev = co_await sub.next(10s);
            if (!ev) break;
            const auto& sn = ev->as<pai::OnuDiscovered>()->serial;
            if (std::ranges::find(out, sn) == out.end()) out.push_back(sn);
        }
        co_return out;
    }

    pai::Task<std::optional<pai::Onu>> activate_one(pai::PonPort& p, std::uint16_t id) {
        auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered), .pon = p.id()});
        auto sns = co_await discover(sub, 1);
        if (sns.empty()) co_return std::nullopt;
        auto onu = p.create_onu({.serial = sns[0], .onu_id = id});
        if (!onu) co_return std::nullopt;
        auto r = co_await onu->activate(10s);
        if (!r) co_return std::nullopt;
        co_return *onu;
    }

    std::unique_ptr<pai::Context> ctx_;
    pai::DbaProfile profile_;
    const pai_fixture_api_t* fx_api_ = nullptr;
    pai_fixture_ctx_t* fx_ = nullptr;
    pai_fixture_host_t host_{};
};

// Tiers (see report.cpp): Core, Alarms, Flows, Protection, Twdm, WarmRestart.
using Core = Conformance;

// Spec clauses (docs/spec.md) a test checks; carried into the report.
#define CLAUSES(list) ::testing::Test::RecordProperty("clauses", list)

#define REQUIRE_FIXTURE(action) \
    if (!fixture(action)) GTEST_SKIP() << "fixture cannot perform " #action

class Alarms : public Conformance {};

pai::Task<bool> expect_event(pai::Subscription& sub, auto pred, pai::Clock::duration timeout = 10s) {
    const auto deadline = pai::Clock::now() + timeout;
    while (pai::Clock::now() < deadline) {
        auto ev = co_await sub.next(deadline - pai::Clock::now());
        if (!ev) co_return false;
        if (pred(*ev)) co_return true;
    }
    co_return false;
}

TEST_F(Core, ReportsIdentityAndCapabilities) {
    CLAUSES("S-3.4 S-5.2 S-6.5");
    auto vendor = ctx_->olt_attr(PAI_OLT_ATTR_VENDOR);
    ASSERT_TRUE(vendor);
    EXPECT_FALSE(std::get<std::string>(*vendor).empty());
    EXPECT_TRUE(ctx_->omci_format());
    for (auto t : {pai::ObjectType::PonPort, pai::ObjectType::Onu, pai::ObjectType::Tcont, pai::ObjectType::GemPort,
                   pai::ObjectType::DbaProfile})
        EXPECT_TRUE(ctx_->supports(t)) << pai::to_string(t);
    auto cap = ctx_->capability(pai::ObjectType::Onu, PAI_ONU_ATTR_ONU_ID);
    ASSERT_TRUE(cap);
    EXPECT_TRUE(cap->create_implemented);
    EXPECT_TRUE(cap->has_range);
}

TEST_F(Core, DiscoversActivatesAndProvisions) {
    CLAUSES("S-7.1 S-8.2 S-8.3 S-8.4 S-8.9");
    auto p = pon();
    auto onu = run(activate_one(p, 1));
    ASSERT_TRUE(onu);
    EXPECT_EQ(*onu->state(), pai::OnuState::O5);
    EXPECT_EQ(*onu->onu_id(), 1);

    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::TcontStateChanged)});
    auto tc = onu->create_tcont({.alloc_id = 1025, .dba_profile = profile_.id()});
    ASSERT_TRUE(tc) << tc.error().describe();
    auto gem = tc->create_gem_port({.gem_id = 1025});
    ASSERT_TRUE(gem) << gem.error().describe();
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        return e.as<pai::TcontStateChanged>()->state == pai::TcontState::Assigned;
    })));
    EXPECT_EQ(*tc->state(), pai::TcontState::Assigned);

    auto pon_stats = p.stats(std::vector<pai::StatId>{PAI_PON_PORT_STAT_SN_RX, PAI_PON_PORT_STAT_DS_PLOAM_TX});
    ASSERT_TRUE(pon_stats);
    EXPECT_GT((*pon_stats)[0], 0u);
    EXPECT_GT((*pon_stats)[1], 0u);
}

TEST_F(Core, EnforcesIdRangesAndUniqueness) {
    CLAUSES("S-5.5");
    auto p = pon();
    auto sn = *pai::SerialNumber::parse("TEST00000001");
    auto out_of_range = p.create_onu({.serial = sn, .onu_id = 1021});
    ASSERT_FALSE(out_of_range);
    EXPECT_EQ(out_of_range.error().status, pai::Status::InvalidAttrValue);
    ASSERT_TRUE(p.create_onu({.serial = sn, .onu_id = 5}));
    auto dup_id = p.create_onu({.serial = *pai::SerialNumber::parse("TEST00000002"), .onu_id = 5});
    ASSERT_FALSE(dup_id);
    EXPECT_EQ(dup_id.error().status, pai::Status::ItemAlreadyExists);
    auto dup_sn = p.create_onu({.serial = sn, .onu_id = 6});
    ASSERT_FALSE(dup_sn);
    EXPECT_EQ(dup_sn.error().status, pai::Status::ItemAlreadyExists);
}

TEST_F(Core, RemoveRespectsDependencies) {
    CLAUSES("S-5.1 S-5.4");
    auto p = pon();
    auto onu = p.create_onu({.serial = *pai::SerialNumber::parse("TEST00000003"), .onu_id = 7});
    ASSERT_TRUE(onu);
    auto tc = onu->create_tcont({.alloc_id = 1100, .dba_profile = profile_.id()});
    ASSERT_TRUE(tc) << tc.error().describe();
    auto in_use = onu->remove();
    ASSERT_FALSE(in_use);
    EXPECT_EQ(in_use.error().status, pai::Status::ObjectInUse);
    EXPECT_FALSE(profile_.remove());
    EXPECT_TRUE(tc->remove());
    EXPECT_TRUE(onu->remove());
    EXPECT_EQ(ctx_->type_of(onu->id()), pai::ObjectType::Null);
}

// MIB upload in vpai's JSON envelope (OmciFormat::Json).
pai::Task<int> json_mib_upload(pai::OmciChannel& ch) {
    auto req = [&](json j) -> pai::Task<std::optional<json>> {
        const auto s = j.dump();
        if (!ch.send(std::vector<std::uint8_t>(s.begin(), s.end()))) co_return std::nullopt;
        for (;;) {
            auto raw = co_await ch.receive(5s);
            if (!raw) co_return std::nullopt;
            auto rsp = json::parse(raw->begin(), raw->end(), nullptr, false);
            if (rsp.value("tci", -1) == j["tci"]) co_return rsp;
        }
    };
    auto reset = co_await req({{"tci", 1}, {"op", 0x0F}, {"class", 2}, {"instance", 0}});
    if (!reset) co_return -1;
    auto up = co_await req({{"tci", 2}, {"op", 0x0D}, {"class", 2}, {"instance", 0}});
    if (!up) co_return -2;
    const int count = (*up)["extra"].value("upload_count", 0);
    for (int i = 0; i < count; ++i)
        if (!co_await req({{"tci", 3 + i}, {"op", 0x0E}, {"class", 2}, {"instance", 0}})) co_return -3;
    co_return count;
}

TEST_F(Core, OmciPassthroughMibUpload) {
    CLAUSES("S-10.1 S-10.2");
    auto p = pon();
    auto onu = run(activate_one(p, 2));
    ASSERT_TRUE(onu);
    auto ch = onu->open_omci();
    if (ctx_->omci_format() == pai::OmciFormat::G988Binary) {
        namespace o = pai_tools::omci;
        auto req = [&](std::vector<std::uint8_t> f) -> pai::Task<std::optional<o::Frame>> {
            const std::uint16_t tci = static_cast<std::uint16_t>(f[0] << 8 | f[1]);
            if (!ch.send(f)) co_return std::nullopt;
            for (;;) {
                auto raw = co_await ch.receive(5s);
                if (!raw) co_return std::nullopt;
                if (auto r = o::parse(*raw); r && r->ak && r->tci == tci) co_return r;
            }
        };
        auto body = [&]() -> pai::Task<std::string> {
            auto reset = co_await req(o::request(1, o::kMibReset, 2, 0));
            if (!reset || reset->contents[0] != 0) co_return "MIB reset";
            auto up = co_await req(o::request(2, o::kMibUpload, 2, 0));
            if (!up || up->u16(0) == 0) co_return "MIB upload";
            bool ont_g = false;
            for (std::uint16_t i = 0; i < up->u16(0); ++i) {
                auto nx = co_await req(o::request(static_cast<std::uint16_t>(3 + i), o::kMibUploadNext, 2, 0,
                                                  {static_cast<std::uint8_t>(i >> 8), static_cast<std::uint8_t>(i)}));
                if (!nx) co_return std::format("MIB upload next {}", i);
                ont_g |= nx->u16(0) == 256 || nx->u16(0) == 257;
            }
            if (!ont_g) co_return "no ONU-G or ONU2-G (class 256, 257) in the MIB upload";
            // ONU-G vendor ID (attribute 1).
            auto get = co_await req(o::request(0x7000, o::kGet, 256, 0, {0x80, 0x00}));
            if (!get || get->contents[0] != 0 || get->u16(1) != 0x8000) co_return "Get ONU-G vendor ID";
            co_return "";
        };
        EXPECT_EQ(run(body()), "");
    } else {
        EXPECT_GT(run(json_mib_upload(ch)), 0);
    }
    auto st = onu->stats(std::vector<pai::StatId>{PAI_ONU_STAT_OMCI_TX, PAI_ONU_STAT_OMCI_RX});
    ASSERT_TRUE(st);
    EXPECT_GE((*st)[0], 3u);
    EXPECT_GE((*st)[1], 3u);
}

TEST_F(Alarms, LosRaisedAndClearedOnRecovery) {
    CLAUSES("S-8.7 S-9.3");
    REQUIRE_FIXTURE(PAI_FIXTURE_ONU_LOS);
    auto p = pon();
    auto onu = run(activate_one(p, 3));
    ASSERT_TRUE(onu);
    auto sub = ctx_->subscribe({.object = onu->id()});
    stimulate(PAI_FIXTURE_ONU_LOS, p, &*onu);
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        auto* a = e.as<pai::OnuAlarmChanged>();
        return a && a->alarm == pai::OnuAlarm::Los && a->raised;
    })));
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        auto* a = e.as<pai::OnuAlarmChanged>();
        return a && a->alarm == pai::OnuAlarm::Los && !a->raised;
    })));
    EXPECT_EQ(*onu->state(), pai::OnuState::O5);
}

TEST_F(Alarms, DyingGaspOnPowerOffAndRecoveryOnPowerOn) {
    CLAUSES("S-8.7 S-9.3");
    REQUIRE_FIXTURE(PAI_FIXTURE_ONU_POWER_OFF);
    auto p = pon();
    auto onu = run(activate_one(p, 4));
    ASSERT_TRUE(onu);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::mask({pai::EventKind::OnuAlarmChanged,
                                                                 pai::EventKind::OnuStateChanged}),
                                .object = onu->id()});
    stimulate(PAI_FIXTURE_ONU_POWER_OFF, p, &*onu);
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        auto* a = e.as<pai::OnuAlarmChanged>();
        return a && a->alarm == pai::OnuAlarm::DyingGasp && a->raised;
    })));
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        auto* a = e.as<pai::OnuAlarmChanged>();
        return a && a->alarm == pai::OnuAlarm::Los && a->raised;
    })));
    if (!fixture(PAI_FIXTURE_ONU_POWER_ON)) return;
    stimulate(PAI_FIXTURE_ONU_POWER_ON, p, &*onu);
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        auto* s = e.as<pai::OnuStateChanged>();
        return s && s->to == pai::OnuState::O5;
    }, 15s))) << "the ONU object is kept and re-activated once the ONU is back";
}

TEST_F(Core, PasswordMismatchFailsActivation) {
    CLAUSES("S-8.5");
    auto p = pon(pai::AuthMode::Password);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered)});
    auto sns = run(discover(sub, 1));
    ASSERT_EQ(sns.size(), 1u);
    auto onu = p.create_onu({.serial = sns[0], .onu_id = 9, .password = "wrong-password"});
    ASSERT_TRUE(onu);
    auto r = run(onu->activate(10s));
    ASSERT_FALSE(r);
    EXPECT_EQ(*onu->get_as<std::uint32_t>(PAI_ONU_ATTR_LAST_FAIL), std::uint32_t{PAI_ACTIVATION_FAIL_AUTH});

    auto good = p.create_onu({.serial = sns[0], .onu_id = 10});
    EXPECT_FALSE(good) << "serial number must stay registered to the first ONU object";
}

TEST_F(Core, PasswordMatchActivates) {
    CLAUSES("S-8.4");
    auto p = pon(pai::AuthMode::Password);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered)});
    auto sns = run(discover(sub, 1));
    ASSERT_EQ(sns.size(), 1u);
    auto onu = p.create_onu({.serial = sns[0], .onu_id = 11, .password = sns[0].to_string()});
    ASSERT_TRUE(onu);
    auto r = run(onu->activate(10s));
    EXPECT_TRUE(r) << r.error().describe();
}

TEST_F(Core, AdminDownDeactivates) {
    CLAUSES("S-8.6");
    auto p = pon();
    auto onu = run(activate_one(p, 12));
    ASSERT_TRUE(onu);
    ASSERT_TRUE(onu->deactivate());
    EXPECT_NE(*onu->state(), pai::OnuState::O5);
}

TEST_F(Core, DisabledOnuStopsInO7UntilEnabled) {
    CLAUSES("S-8.30");
    auto cap = ctx_->capability(pai::ObjectType::Onu, PAI_ONU_ATTR_DISABLED);
    if (!cap || !cap->set_implemented) GTEST_SKIP() << "driver has no disabled ONUs (API 0.6)";
    auto p = pon();
    auto onu = run(activate_one(p, 15));
    ASSERT_TRUE(onu);
    auto sub = ctx_->subscribe(
        {.kinds = pai::EventFilter::mask({pai::EventKind::OnuStateChanged, pai::EventKind::OnuAlarmChanged}),
         .object = onu->id()});
    ASSERT_TRUE(onu->set_disabled(true));
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        auto* s = e.as<pai::OnuStateChanged>();
        return s && s->to == pai::OnuState::O7;
    })));
    EXPECT_EQ(*onu->state(), pai::OnuState::O7);
    EXPECT_TRUE(*onu->disabled());
    std::string unexpected;
    EXPECT_FALSE(run(expect_event(sub, [&](const pai::Event& e) {
        unexpected = pai::describe(e);
        return true;
    }, 2s))) << "a disabled ONU stays in O7 without LOS: " << unexpected;

    ASSERT_TRUE(onu->set_disabled(false));
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        auto* s = e.as<pai::OnuStateChanged>();
        return s && s->to == pai::OnuState::O5;
    }, 15s))) << "an enabled ONU activates again";
}

TEST_F(Core, CountsUpstreamBits) {
    CLAUSES("S-7.1 S-7.2");
    auto p = pon();
    auto onu = run(activate_one(p, 14));
    ASSERT_TRUE(onu);
    auto quiet = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered), .object = onu->id()});
    const std::vector<pai::StatId> ids{PAI_ONU_STAT_US_BITS};
    run(expect_event(quiet, [](const pai::Event&) { return false; }, 1500ms));
    auto first = onu->stats(ids);
    ASSERT_TRUE(first) << first.error().describe();
    EXPECT_GT((*first)[0], 0u);
    run(expect_event(quiet, [](const pai::Event&) { return false; }, 1000ms));
    auto second = onu->stats(ids);
    ASSERT_TRUE(second);
    EXPECT_GT((*second)[0], (*first)[0]);
    auto port = p.stats(std::vector<pai::StatId>{PAI_PON_PORT_STAT_US_BITS});
    ASSERT_TRUE(port);
    EXPECT_GE((*port)[0], (*second)[0]);
}

TEST_F(Core, ValidatesSignalThresholds) {
    CLAUSES("S-8.19");
    auto p = pon();
    EXPECT_EQ(*p.get_as<std::uint32_t>(PAI_PON_PORT_ATTR_SF_THRESHOLD), 5u);
    EXPECT_EQ(*p.get_as<std::uint32_t>(PAI_PON_PORT_ATTR_SD_THRESHOLD), 9u);
    EXPECT_FALSE(p.set(PAI_PON_PORT_ATTR_SF_THRESHOLD, std::uint32_t{2}));
    EXPECT_FALSE(p.set(PAI_PON_PORT_ATTR_SD_THRESHOLD, std::uint32_t{5}));  // must exceed SF
    EXPECT_TRUE(p.set(PAI_PON_PORT_ATTR_SD_THRESHOLD, std::uint32_t{7}));
    EXPECT_EQ(*p.get_as<std::uint32_t>(PAI_PON_PORT_ATTR_SD_THRESHOLD), 7u);
}

// Waits until every (alarm, raised) pair has been reported, in any order.
pai::Task<bool> expect_alarms(pai::Subscription& sub, std::vector<std::pair<pai::OnuAlarm, bool>> want,
                              pai::Clock::duration timeout = 10s) {
    const auto deadline = pai::Clock::now() + timeout;
    while (!want.empty() && pai::Clock::now() < deadline) {
        auto ev = co_await sub.next(deadline - pai::Clock::now());
        if (!ev) break;
        if (auto* a = ev->as<pai::OnuAlarmChanged>())
            std::erase(want, std::pair{a->alarm, a->raised});
    }
    co_return want.empty();
}

TEST_F(Alarms, SignalDegradeAndFailFollowBitErrorRate) {
    CLAUSES("S-7.2 S-8.19 S-9.3");
    REQUIRE_FIXTURE(PAI_FIXTURE_ONU_SIGNAL_DEGRADE);
    REQUIRE_FIXTURE(PAI_FIXTURE_ONU_SIGNAL_FAIL);
    REQUIRE_FIXTURE(PAI_FIXTURE_ONU_SIGNAL_RESTORE);
    auto p = pon();
    auto onu = run(activate_one(p, 15));
    ASSERT_TRUE(onu);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuAlarmChanged), .object = onu->id()});
    // A 10^-9 window is 10^10 bits: about 8 s on a 1.25 Gbit/s G-PON
    // upstream, and clearing can take two windows.
    constexpr auto kSdTime = 30s;
    stimulate(PAI_FIXTURE_ONU_SIGNAL_DEGRADE, p, &*onu);
    EXPECT_TRUE(run(expect_alarms(sub, {{pai::OnuAlarm::SignalDegrade, true}}, kSdTime)));
    if (auto fec = onu->stats(std::vector<pai::StatId>{PAI_ONU_STAT_FEC_CORRECTED_CODEWORDS}); fec)
        EXPECT_GT((*fec)[0], 0u);
    stimulate(PAI_FIXTURE_ONU_SIGNAL_FAIL, p, &*onu);
    EXPECT_TRUE(run(expect_alarms(sub, {{pai::OnuAlarm::SignalFail, true}})));
    stimulate(PAI_FIXTURE_ONU_SIGNAL_RESTORE, p, &*onu);
    EXPECT_TRUE(run(expect_alarms(sub, {{pai::OnuAlarm::SignalFail, false}, {pai::OnuAlarm::SignalDegrade, false}},
                                  kSdTime)));
    EXPECT_EQ(*onu->state(), pai::OnuState::O5);
}

TEST_F(Alarms, RogueOnuRaisedAndCleared) {
    CLAUSES("S-8.20 S-9.3");
    REQUIRE_FIXTURE(PAI_FIXTURE_ONU_ROGUE_START);
    REQUIRE_FIXTURE(PAI_FIXTURE_ONU_ROGUE_STOP);
    auto p = pon();
    auto onu = run(activate_one(p, 16));
    ASSERT_TRUE(onu);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuAlarmChanged), .object = onu->id()});
    stimulate(PAI_FIXTURE_ONU_ROGUE_START, p, &*onu);
    EXPECT_TRUE(run(expect_alarms(sub, {{pai::OnuAlarm::Rogue, true}})));
    stimulate(PAI_FIXTURE_ONU_ROGUE_STOP, p, &*onu);
    EXPECT_TRUE(run(expect_alarms(sub, {{pai::OnuAlarm::Rogue, false}})));
}

TEST_F(Alarms, DeactivationFailureWhenOnuIgnoresDeactivate) {
    CLAUSES("S-8.6 S-8.21 S-9.3");
    REQUIRE_FIXTURE(PAI_FIXTURE_ONU_IGNORE_DEACTIVATE);
    REQUIRE_FIXTURE(PAI_FIXTURE_ONU_OBEY_DEACTIVATE);
    auto p = pon();
    auto onu = run(activate_one(p, 17));
    ASSERT_TRUE(onu);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuAlarmChanged), .object = onu->id()});
    stimulate(PAI_FIXTURE_ONU_IGNORE_DEACTIVATE, p, &*onu);
    ASSERT_TRUE(onu->deactivate());
    EXPECT_TRUE(run(expect_alarms(sub, {{pai::OnuAlarm::DeactivationFailure, true}})));
    stimulate(PAI_FIXTURE_ONU_OBEY_DEACTIVATE, p, &*onu);
    EXPECT_TRUE(run(expect_alarms(sub, {{pai::OnuAlarm::DeactivationFailure, false}})));
}

TEST_F(Alarms, FeederCutWithoutProtectionLosesOnus) {
    CLAUSES("S-8.1 S-9.3");
    REQUIRE_FIXTURE(PAI_FIXTURE_FEEDER_CUT);
    auto p = pon();
    auto onu = run(activate_one(p, 13));
    ASSERT_TRUE(onu);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuAlarmChanged)});
    stimulate(PAI_FIXTURE_FEEDER_CUT, p);
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        auto* a = e.as<pai::OnuAlarmChanged>();
        return a->alarm == pai::OnuAlarm::Los && a->raised;
    })));
    EXPECT_EQ(*p.oper_status(), pai::OperStatus::Down);
}

// Type-B protection: PON ports 0 and 1 reach the same splitter.
class Protection : public Conformance {
protected:
    void SetUp() override {
        Conformance::SetUp();
        if (!ctx_->supports(pai::ObjectType::ProtectionGroup)) GTEST_SKIP() << "no protection support";
    }

    pai::PonPort protect_port() {
        auto p = ctx_->create_pon_port(
            {.index = 1, .tech = tech(), .admin_up = true, .keepalive_ms = 200, .los_threshold = 2});
        EXPECT_TRUE(p) << p.error().describe();
        return p ? *p : pai::PonPort{};
    }

    void cut(const pai::PonPort& p, bool fail) {
        stimulate(fail ? PAI_FIXTURE_FEEDER_CUT : PAI_FIXTURE_FEEDER_RESTORE, p);
    }

    // Waits for a switchover to `to`, then for every ONU to be back in O5.
    pai::Task<std::optional<pai::ProtectionSwitched>> switched(pai::Subscription& sub, pai::ObjectId to,
                                                               std::vector<pai::Onu> onus) {
        std::optional<pai::ProtectionSwitched> sw;
        std::set<pai::ObjectId> back;
        const auto deadline = pai::Clock::now() + 10s;
        while (pai::Clock::now() < deadline && (!sw || back.size() < onus.size())) {
            auto ev = co_await sub.next(deadline - pai::Clock::now());
            if (!ev) break;
            if (auto* p = ev->as<pai::ProtectionSwitched>(); p && ev->pon == to) sw = *p;
            if (auto* s = ev->as<pai::OnuStateChanged>(); s && sw && s->to == pai::OnuState::O5) back.insert(ev->object);
            if (auto* a = ev->as<pai::OnuAlarmChanged>(); a && a->alarm == pai::OnuAlarm::Los && a->raised)
                co_return std::nullopt;
        }
        if (back.size() < onus.size()) co_return std::nullopt;
        co_return sw;
    }
};

TEST_F(Protection, SwitchesOnSignalFailAndReverts) {
    CLAUSES("S-8.15 S-8.16 S-8.17");
    REQUIRE_FIXTURE(PAI_FIXTURE_FEEDER_CUT);
    REQUIRE_FIXTURE(PAI_FIXTURE_FEEDER_RESTORE);
    auto w = pon();
    auto p = protect_port();
    auto g = ctx_->create_protection_group(
        {.working = w.id(), .protect = p.id(), .revertive = true, .wtr_sec = 1, .hold_off_ms = 50});
    ASSERT_TRUE(g) << g.error().describe();
    EXPECT_EQ(*g->active_port(), w.id());

    auto disc = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered), .pon = w.id()});
    auto sns = run(discover(disc, 3));
    ASSERT_EQ(sns.size(), 3u);
    EXPECT_FALSE(w.create_onu({.serial = sns[2], .onu_id = 3})) << "ONUs of a grouped port belong to the group";
    std::vector<pai::Onu> onus;
    for (std::uint16_t i = 0; i < 2; ++i) {
        auto onu = g->create_onu({.serial = sns[i], .onu_id = static_cast<std::uint16_t>(i + 1)});
        ASSERT_TRUE(onu) << onu.error().describe();
        ASSERT_TRUE(run(onu->activate(10s)));
        EXPECT_EQ(*onu->get_as<pai::ObjectId>(PAI_ONU_ATTR_PON_PORT), g->id());
        onus.push_back(*onu);
    }
    auto tc = onus[0].create_tcont({.alloc_id = 1030, .dba_profile = profile_.id()});
    ASSERT_TRUE(tc);
    auto tsub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::TcontStateChanged)});
    ASSERT_TRUE(run(expect_event(tsub, [](const pai::Event&) { return true; })));

    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::mask({pai::EventKind::ProtectionSwitched,
                                                                 pai::EventKind::OnuStateChanged,
                                                                 pai::EventKind::OnuAlarmChanged})});
    cut(w, true);
    auto sw = run(switched(sub, p.id(), onus));
    ASSERT_TRUE(sw) << "no switchover to protect, or an ONU went LOS";
    EXPECT_EQ(sw->from, w.id());
    EXPECT_EQ(sw->reason, pai::SwitchReason::SignalFail);
    EXPECT_EQ(*g->active_port(), p.id());
    EXPECT_EQ(*g->switch_count(), 1u);
    EXPECT_EQ(*tc->state(), pai::TcontState::Assigned);
    EXPECT_EQ(*onus[0].onu_id(), 1);

    // Revertive: back to working once it has been healthy for WTR.
    cut(w, false);
    const auto repaired = pai::Clock::now();
    sw = run(switched(sub, w.id(), onus));
    ASSERT_TRUE(sw);
    EXPECT_EQ(sw->reason, pai::SwitchReason::WtrExpired);
    EXPECT_GE(pai::Clock::now() - repaired, 1s);
    EXPECT_EQ(*g->active_port(), w.id());
}

TEST_F(Protection, OperatorCommands) {
    CLAUSES("S-5.4 S-8.15 S-8.17");
    auto w = pon();
    auto p = protect_port();
    auto g = ctx_->create_protection_group({.working = w.id(), .protect = p.id(), .revertive = false});
    ASSERT_TRUE(g);
    auto onu = run(activate_one(w, 1));
    ASSERT_FALSE(onu) << "the working port no longer takes ONUs directly";

    auto disc = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered)});
    auto sns = run(discover(disc, 1));
    ASSERT_EQ(sns.size(), 1u);
    auto o = g->create_onu({.serial = sns[0], .onu_id = 1});
    ASSERT_TRUE(o);
    ASSERT_TRUE(run(o->activate(10s)));
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::mask({pai::EventKind::ProtectionSwitched,
                                                                 pai::EventKind::OnuStateChanged,
                                                                 pai::EventKind::OnuAlarmChanged})});

    ASSERT_TRUE(g->command(pai::ProtectionCommand::ForcedSwitch));
    auto sw = run(switched(sub, p.id(), {*o}));
    ASSERT_TRUE(sw);
    EXPECT_EQ(sw->reason, pai::SwitchReason::Command);

    // Non-revertive: clearing the command leaves traffic on protect.
    ASSERT_TRUE(g->command(pai::ProtectionCommand::Clear));
    EXPECT_FALSE(run(expect_event(sub, [](const pai::Event& e) { return e.kind == pai::EventKind::ProtectionSwitched; },
                                  500ms)));
    EXPECT_EQ(*g->active_port(), p.id());

    // Lockout pulls traffic back to working and holds it there under SF.
    ASSERT_TRUE(g->command(pai::ProtectionCommand::Lockout));
    sw = run(switched(sub, w.id(), {*o}));
    ASSERT_TRUE(sw);
    EXPECT_EQ(*g->active_port(), w.id());
    EXPECT_FALSE(g->remove()) << "a group with ONUs cannot be removed";
    EXPECT_FALSE(w.remove()) << "a grouped port cannot be removed";
}

// NG-PON2 TWDM: channel terminations on PON ports 0 and 1 share one ODN.
class Twdm : public Conformance {
protected:
    void SetUp() override {
        Conformance::SetUp();
        if (!ctx_->supports(pai::ObjectType::ChannelGroup)) GTEST_SKIP() << "no channel group support";
    }

    pai::Expected<pai::PonPort> ct(const pai::ChannelGroup& g, std::uint32_t index, std::uint32_t channel,
                                   pai::Tech t = pai::Tech::NgPon2) {
        return ctx_->create_pon_port({.index = index,
                                      .tech = t,
                                      .admin_up = true,
                                      .keepalive_ms = 200,
                                      .los_threshold = 2,
                                      .channel_group = g.id(),
                                      .channel_id = channel});
    }

    // Waits for the ONU_TUNED notification of `onu`.
    pai::Task<std::optional<pai::Event>> tuned(pai::Subscription& sub, pai::ObjectId onu) {
        const auto deadline = pai::Clock::now() + 10s;
        while (pai::Clock::now() < deadline) {
            auto ev = co_await sub.next(deadline - pai::Clock::now());
            if (!ev) break;
            if (ev->kind == pai::EventKind::OnuTuned && ev->object == onu) co_return *ev;
        }
        co_return std::nullopt;
    }
};

TEST_F(Twdm, ValidatesChannelGroups) {
    CLAUSES("S-5.5 S-8.22");
    auto g = ctx_->create_channel_group();
    ASSERT_TRUE(g) << g.error().describe();
    auto ct0 = ct(*g, 0, 0);
    ASSERT_TRUE(ct0) << ct0.error().describe();
    EXPECT_EQ(ct(*g, 1, 0).error().status, pai::Status::ItemAlreadyExists) << "channel IDs are unique in a group";
    EXPECT_EQ(ct(*g, 1, 16).error().status, pai::Status::InvalidAttrValue);
    EXPECT_EQ(ct(*g, 1, 1, pai::Tech::XgsPon).error().status, pai::Status::InvalidAttrValue)
        << "channel groups are NG-PON2";
    auto no_channel = ctx_->create_pon_port({.index = 1, .tech = pai::Tech::NgPon2, .channel_group = g->id()});
    ASSERT_FALSE(no_channel);
    EXPECT_EQ(no_channel.error().status, pai::Status::MandatoryAttrMissing);
    auto ct1 = ct(*g, 1, 1);
    ASSERT_TRUE(ct1);
    EXPECT_EQ(*g->get_as<std::uint32_t>(PAI_CHANNEL_GROUP_ATTR_PORT_COUNT), 2u);
    EXPECT_EQ(*ct1->get_as<pai::ObjectId>(PAI_PON_PORT_ATTR_CHANNEL_GROUP), g->id());

    const auto sn1 = *pai::SerialNumber::parse("TEST00000011");
    const auto sn2 = *pai::SerialNumber::parse("TEST00000012");
    EXPECT_FALSE(ct0->create_onu({.serial = sn1, .onu_id = 1})) << "ONUs of a channel termination belong to the group";
    auto onu = g->create_onu({.serial = sn1, .onu_id = 1});
    ASSERT_TRUE(onu) << onu.error().describe();
    EXPECT_EQ(*onu->get_as<pai::ObjectId>(PAI_ONU_ATTR_PON_PORT), g->id());
    EXPECT_EQ(g->create_onu({.serial = sn2, .onu_id = 1}).error().status, pai::Status::ItemAlreadyExists);
    ASSERT_TRUE(onu->create_tcont({.alloc_id = 1030, .dba_profile = profile_.id()}));
    auto onu2 = g->create_onu({.serial = sn2, .onu_id = 2});
    ASSERT_TRUE(onu2);
    EXPECT_EQ(onu2->create_tcont({.alloc_id = 1030}).error().status, pai::Status::ItemAlreadyExists);
    EXPECT_EQ(*g->get_as<std::uint32_t>(PAI_CHANNEL_GROUP_ATTR_ONU_COUNT), 2u);

    auto other = ctx_->create_pon_port({.index = 3, .tech = pai::Tech::NgPon2});
    ASSERT_TRUE(other);
    EXPECT_FALSE(onu->set(PAI_ONU_ATTR_CHANNEL_TERMINATION, other->id())) << "not a member of the ONU's group";
    EXPECT_TRUE(onu->set(PAI_ONU_ATTR_CHANNEL_TERMINATION, ct1->id()));
    EXPECT_EQ(g->create_onu({.serial = *pai::SerialNumber::parse("TEST00000013"), .onu_id = 3,
                             .channel_termination = other->id()})
                  .error()
                  .status,
              pai::Status::InvalidAttrValue);
    EXPECT_EQ(ctx_->create_protection_group({.working = ct1->id(), .protect = other->id()}).error().status,
              pai::Status::ObjectInUse);
    EXPECT_FALSE(g->remove()) << "a group with members cannot be removed";
    EXPECT_FALSE(ct0->remove()) << "the first member addresses the ODN";
}

TEST_F(Twdm, TunesOnuBetweenChannelTerminations) {
    CLAUSES("S-8.22 S-8.23 S-9.3");
    auto g = ctx_->create_channel_group();
    ASSERT_TRUE(g);
    auto ct0 = ct(*g, 0, 0);
    auto ct1 = ct(*g, 1, 1);
    ASSERT_TRUE(ct0 && ct1);

    auto disc = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered)});
    auto sns = run(discover(disc, 2));
    ASSERT_EQ(sns.size(), 2u);
    auto onu = g->create_onu({.serial = sns[0], .onu_id = 1});
    ASSERT_TRUE(onu);
    ASSERT_TRUE(run(onu->activate(10s)));
    EXPECT_EQ(*onu->active_channel_termination(), ct0->id()) << "found on the lowest channel ID";
    auto tsub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::TcontStateChanged)});
    auto tc = onu->create_tcont({.alloc_id = 1030, .dba_profile = profile_.id()});
    ASSERT_TRUE(tc);
    ASSERT_TRUE(tc->create_gem_port({.gem_id = 1030}));
    ASSERT_TRUE(run(expect_event(tsub, [](const pai::Event&) { return true; })));

    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::mask({pai::EventKind::OnuTuned,
                                                                 pai::EventKind::OnuStateChanged,
                                                                 pai::EventKind::OnuAlarmChanged}),
                                .object = onu->id()});
    auto r = run(onu->tune(ct1->id(), 10s));
    ASSERT_TRUE(r) << r.error().describe();
    EXPECT_EQ(*onu->active_channel_termination(), ct1->id());
    EXPECT_EQ(*onu->state(), pai::OnuState::O5);
    EXPECT_EQ(*onu->onu_id(), 1);
    EXPECT_EQ(*tc->state(), pai::TcontState::Assigned);
    EXPECT_EQ(*ct1->get_as<std::uint32_t>(PAI_PON_PORT_ATTR_ONU_COUNT), 1u);
    EXPECT_EQ(*ct0->get_as<std::uint32_t>(PAI_PON_PORT_ATTR_ONU_COUNT), 0u);
    std::vector<pai::OnuState> states;
    std::optional<pai::Event> ev;
    while ((ev = sub.try_next())) {
        if (auto* s = ev->as<pai::OnuStateChanged>()) states.push_back(s->to);
        if (auto* t = ev->as<pai::OnuTuned>()) {
            EXPECT_TRUE(t->success);
            EXPECT_EQ(t->from, ct0->id());
            EXPECT_EQ(ev->pon, ct1->id());
        }
        EXPECT_FALSE(ev->as<pai::OnuAlarmChanged>()) << "tuning raised an alarm";
    }
    EXPECT_EQ(states, (std::vector{pai::OnuState::O8, pai::OnuState::O9, pai::OnuState::O5}));

    // Operational on the new channel: keepalive answered past the LOS threshold.
    EXPECT_FALSE(run(expect_event(sub, [](const pai::Event& e) { return e.kind == pai::EventKind::OnuAlarmChanged; },
                                  1s)));
    ASSERT_TRUE(run(onu->tune(ct0->id(), 10s)));
    EXPECT_EQ(*onu->active_channel_termination(), ct0->id());

    // A preferred channel at creation: the ONU is tuned there once operational.
    auto onu2 = g->create_onu({.serial = sns[1], .onu_id = 2, .channel_termination = ct1->id()});
    ASSERT_TRUE(onu2);
    auto sub2 = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuTuned), .object = onu2->id()});
    ASSERT_TRUE(run(onu2->activate(10s)));
    auto t2 = run(tuned(sub2, onu2->id()));
    ASSERT_TRUE(t2);
    EXPECT_TRUE(t2->as<pai::OnuTuned>()->success);
    EXPECT_EQ(*onu2->active_channel_termination(), ct1->id());

    // Shutting a channel: its ONUs come back on another one.
    auto back = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuStateChanged), .object = onu2->id()});
    ASSERT_TRUE(ct1->set(PAI_PON_PORT_ATTR_ADMIN_STATE, false));
    EXPECT_TRUE(run(expect_event(back, [](const pai::Event& e) {
        return e.as<pai::OnuStateChanged>()->to == pai::OnuState::O5;
    })));
    EXPECT_EQ(*onu2->active_channel_termination(), ct0->id());
    auto down = run(onu->tune(ct1->id(), 2s));
    ASSERT_FALSE(down);
    EXPECT_EQ(down.error().status, pai::Status::Failure) << "the target channel is down";
}

// One context per chip; several chips driven from one RunLoop thread.
pai::Task<std::size_t> bring_up(pai::Context& c, std::size_t n, std::set<pai::ObjectId>& seen_by_others,
                                std::size_t& done) {
    std::size_t active = 0;
    auto p = c.create_pon_port({.index = 0, .tech = pai::Tech::XgsPon, .admin_up = true});
    if (!p) co_return 0;
    auto sub = c.subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered)});
    std::vector<pai::SerialNumber> sns;
    while (sns.size() < n) {
        auto ev = co_await sub.next(10s);
        if (!ev) break;
        if (ev->pon != p->id()) seen_by_others.insert(ev->pon);
        const auto& sn = ev->as<pai::OnuDiscovered>()->serial;
        if (std::ranges::find(sns, sn) == sns.end()) sns.push_back(sn);
    }
    for (std::size_t i = 0; i < sns.size(); ++i) {
        auto onu = p->create_onu({.serial = sns[i], .onu_id = static_cast<std::uint16_t>(i + 1)});
        if (onu && co_await onu->activate(10s)) ++active;
    }
    ++done;
    co_return active;
}

TEST(MultiOlt, ContextsShareOneRunLoop) {
    CLAUSES("S-2.5");
    if (std::getenv("PAI_CONFORMANCE_CONFIG")) GTEST_SKIP() << "needs two loopback instances";
    pai::RunLoop loop;
    std::vector<std::unique_ptr<pai::Context>> olts;
    for (const char* id : {"olt-a", "olt-b", "olt-c"}) {
        auto cfg = config();
        cfg.emplace_back("olt_id", id);
        auto c = pai::Context::open(driver(), cfg, &loop);
        ASSERT_TRUE(c) << c.error().describe();
        EXPECT_EQ(&(*c)->loop(), &loop);
        olts.push_back(std::move(*c));
    }
    std::set<pai::ObjectId> leaked;
    std::size_t done = 0;
    std::vector<std::size_t> active(olts.size());
    auto run_one = [&](std::size_t i) -> pai::Task<void> { active[i] = co_await bring_up(*olts[i], 4, leaked, done); };
    for (std::size_t i = 0; i < olts.size(); ++i) loop.spawn(run_one(i));
    loop.block_on([&]() -> pai::Task<void> {
        const auto deadline = pai::Clock::now() + 30s;
        while (done < olts.size() && pai::Clock::now() < deadline) co_await loop.sleep_for(20ms);
    }());
    EXPECT_TRUE(leaked.empty()) << "a context saw another chip's events";
    for (std::size_t i = 0; i < olts.size(); ++i) EXPECT_EQ(active[i], 4u) << "olt " << i;
}

class Flows : public Conformance {
protected:
    void SetUp() override {
        Conformance::SetUp();
        if (!ctx_->supports(pai::ObjectType::Flow)) GTEST_SKIP() << "driver has no flows";
        pon_ = pon();
    }

    // A provisioned GEM port on ONU `onu_id` (created on first use).
    pai::GemPort gem(std::uint16_t onu_id, std::uint16_t gem_id,
                     pai::GemDirection dir = pai::GemDirection::Bidirectional) {
        auto& onu = onus_[onu_id];
        if (!onu) {
            auto o = pon_.create_onu({.serial = *pai::SerialNumber::parse(std::format("FLOW{:08X}", onu_id)),
                                      .onu_id = onu_id});
            EXPECT_TRUE(o) << o.error().describe();
            if (!o) return {};
            onu = *o;
        }
        auto tc = onu.create_tcont({.alloc_id = gem_id, .dba_profile = profile_.id()});
        EXPECT_TRUE(tc) << tc.error().describe();
        if (!tc) return {};
        auto g = tc->create_gem_port({.gem_id = gem_id, .direction = dir});
        EXPECT_TRUE(g) << g.error().describe();
        return g ? *g : pai::GemPort{};
    }

    static pai::FlowSpec upstream(std::uint16_t c_vid) {
        return {.direction = pai::FlowDirection::Upstream,
                .match_outer_vid = c_vid,
                .action = pai::VlanAction::Translate,
                .action_vid = static_cast<std::uint16_t>(c_vid + 1000)};
    }

    pai::PonPort pon_;
    std::map<std::uint16_t, pai::Onu> onus_;
};

TEST_F(Flows, CreateAndReadBack) {
    CLAUSES("S-6.2 S-6.3 S-6.5");
    auto g = gem(1, 1025);
    auto f = g.create_flow({.direction = pai::FlowDirection::Upstream,
                            .match_outer_vid = 10,
                            .match_outer_pcp = 5,
                            .match_ethertype = 0x0800,
                            .action = pai::VlanAction::Push,
                            .action_vid = 100,
                            .action_pcp = 5,
                            .priority = 7});
    ASSERT_TRUE(f) << f.error().describe();
    EXPECT_EQ(ctx_->type_of(f->id()), pai::ObjectType::Flow);
    EXPECT_EQ(*f->get_as<pai::ObjectId>(PAI_FLOW_ATTR_GEM_PORT), g.id());
    EXPECT_EQ(*f->get_as<std::uint16_t>(PAI_FLOW_ATTR_MATCH_OUTER_VID), 10);
    EXPECT_EQ(*f->get_as<std::uint16_t>(PAI_FLOW_ATTR_MATCH_INNER_VID), pai::kVlanAny);
    EXPECT_EQ(*f->get_as<std::uint8_t>(PAI_FLOW_ATTR_MATCH_OUTER_PCP), 5);
    EXPECT_EQ(*f->get_as<std::uint16_t>(PAI_FLOW_ATTR_MATCH_ETHERTYPE), 0x0800);
    EXPECT_EQ(*f->get_as<std::uint32_t>(PAI_FLOW_ATTR_VLAN_ACTION), PAI_FLOW_VLAN_ACTION_PUSH);
    EXPECT_EQ(*f->get_as<std::uint16_t>(PAI_FLOW_ATTR_ACTION_VID), 100);
    EXPECT_EQ(*f->get_as<std::uint32_t>(PAI_FLOW_ATTR_PRIORITY), 7u);
    EXPECT_TRUE(*f->get_as<bool>(PAI_FLOW_ATTR_ADMIN_STATE));

    ASSERT_TRUE(f->set_admin_state(false));
    EXPECT_FALSE(*f->get_as<bool>(PAI_FLOW_ATTR_ADMIN_STATE));
    auto co = f->set(PAI_FLOW_ATTR_PRIORITY, std::uint32_t{1});
    ASSERT_FALSE(co);
    EXPECT_EQ(co.error().status, pai::Status::AttrNotSettable);

    auto cap = ctx_->capability(pai::ObjectType::Flow, PAI_FLOW_ATTR_VLAN_ACTION);
    ASSERT_TRUE(cap);
    EXPECT_TRUE(cap->create_implemented);
    EXPECT_FALSE(cap->set_implemented);
}

TEST_F(Flows, RejectsInvalidRules) {
    CLAUSES("S-8.12");
    auto g = gem(1, 1025);
    auto mc = gem(1, 1026, pai::GemDirection::Downstream);
    const auto status = [](const pai::Expected<pai::Flow>& r) { return r ? pai::Status::Success : r.error().status; };
    using enum pai::Status;
    // Push and translate need the new VID.
    EXPECT_EQ(status(g.create_flow({.action = pai::VlanAction::Push})), MandatoryAttrMissing);
    EXPECT_EQ(status(g.create_flow({.match_outer_vid = 4095})), InvalidAttrValue);
    EXPECT_EQ(status(g.create_flow({.match_outer_pcp = 8})), InvalidAttrValue);
    EXPECT_EQ(status(g.create_flow({.match_ethertype = 0x0100})), InvalidAttrValue);
    // Nothing to translate or pop on an untagged frame, and it has no inner tag.
    EXPECT_EQ(status(g.create_flow({.match_outer_vid = pai::kVlanUntagged,
                                    .action = pai::VlanAction::Translate,
                                    .action_vid = 5})),
              InvalidAttrValue);
    EXPECT_EQ(status(g.create_flow({.match_outer_vid = pai::kVlanUntagged, .action = pai::VlanAction::Pop})),
              InvalidAttrValue);
    EXPECT_EQ(status(g.create_flow({.match_outer_vid = pai::kVlanUntagged, .match_inner_vid = 5})), InvalidAttrValue);
    EXPECT_EQ(status(g.create_flow({.action = pai::VlanAction::Pop, .action_vid = 5})), InvalidAttrValue);
    // A downstream-only GEM port carries no upstream.
    EXPECT_EQ(status(mc.create_flow({.direction = pai::FlowDirection::Upstream})), InvalidAttrValue);
    EXPECT_EQ(status(mc.create_flow({.direction = pai::FlowDirection::Downstream})), Success);
    // Direction is mandatory at the ABI.
    auto bare = ctx_->create(pai::ObjectType::Flow, g.id(), {});
    ASSERT_FALSE(bare);
    EXPECT_EQ(bare.error().status, MandatoryAttrMissing);
    // Untagged push is fine.
    EXPECT_EQ(status(g.create_flow({.match_outer_vid = pai::kVlanUntagged,
                                    .action = pai::VlanAction::Push,
                                    .action_vid = 20})),
              Success);
}

TEST_F(Flows, ClassifiersAreUniquePerScope) {
    CLAUSES("S-8.14");
    auto a1 = gem(1, 1025), a2 = gem(1, 1026), b1 = gem(2, 1027);
    ASSERT_TRUE(a1.create_flow(upstream(10)));
    // Upstream scope is the ONU: another GEM port of ONU 1 cannot take the same frames ...
    auto dup = a2.create_flow(upstream(10));
    ASSERT_FALSE(dup);
    EXPECT_EQ(dup.error().status, pai::Status::ItemAlreadyExists);
    // ... unless it ranks differently, and another ONU's frames are its own.
    auto ranked = upstream(10);
    ranked.priority = 1;
    EXPECT_TRUE(a2.create_flow(ranked));
    EXPECT_TRUE(b1.create_flow(upstream(10)));

    // Downstream scope is the PON port.
    const pai::FlowSpec ds{.direction = pai::FlowDirection::Downstream,
                           .match_outer_vid = 1010,
                           .action = pai::VlanAction::Translate,
                           .action_vid = 10};
    ASSERT_TRUE(a1.create_flow(ds));
    auto ds_dup = b1.create_flow(ds);
    ASSERT_FALSE(ds_dup);
    EXPECT_EQ(ds_dup.error().status, pai::Status::ItemAlreadyExists);
}

TEST_F(Flows, InternalTagScopesDownstreamFlowsToTheGemPort) {
    CLAUSES("S-8.14 S-8.28");
    auto cap = ctx_->capability(pai::ObjectType::GemPort, PAI_GEM_PORT_ATTR_INTERNAL_TAG);
    ASSERT_TRUE(cap);
    if (!cap->set_implemented) GTEST_SKIP() << "driver has no internal tag";
    // N:1: three subscribers share S-tag 11 and C-tag 100 downstream.
    auto a = gem(1, 1025), b = gem(2, 1026), c = gem(3, 1027);
    const pai::FlowSpec ds{.direction = pai::FlowDirection::Downstream,
                           .match_outer_vid = 11,
                           .match_inner_vid = 100,
                           .action = pai::VlanAction::Pop};
    ASSERT_TRUE(a.set(PAI_GEM_PORT_ATTR_INTERNAL_TAG, std::uint16_t{1}));
    ASSERT_TRUE(b.set(PAI_GEM_PORT_ATTR_INTERNAL_TAG, std::uint16_t{2}));
    ASSERT_TRUE(a.create_flow(ds));
    ASSERT_TRUE(b.create_flow(ds)) << "the internal tag selects the GEM port first";
    ASSERT_TRUE(c.create_flow(ds)) << "the only one on the PON port without a tag";
    // Within one tagged GEM port the classifier is still unique.
    auto same = a.create_flow(ds);
    ASSERT_FALSE(same);
    EXPECT_EQ(same.error().status, pai::Status::ItemAlreadyExists);
    // Without its tag b's flow would compete with c's.
    auto clear = b.set(PAI_GEM_PORT_ATTR_INTERNAL_TAG, std::uint16_t{0});
    ASSERT_FALSE(clear);
    EXPECT_EQ(clear.error().status, pai::Status::ItemAlreadyExists);
    EXPECT_EQ(*b.get_as<std::uint16_t>(PAI_GEM_PORT_ATTR_INTERNAL_TAG), 2);
}

TEST_F(Flows, GemPortDependenciesAndBridgePort) {
    CLAUSES("S-5.4 S-5.5 S-8.11");
    auto g = gem(1, 1025), other = gem(1, 1026);
    constexpr std::uint64_t kBridgePort = 0x3a000000000001;
    ASSERT_TRUE(g.set_sai_bridge_port(kBridgePort));
    EXPECT_EQ(*g.sai_bridge_port(), kBridgePort);
    auto shared = other.set_sai_bridge_port(kBridgePort);
    ASSERT_FALSE(shared);
    EXPECT_EQ(shared.error().status, pai::Status::ItemAlreadyExists);
    EXPECT_EQ(*other.sai_bridge_port(), 0u);

    auto f = g.create_flow(upstream(10));
    ASSERT_TRUE(f);
    auto in_use = g.remove();
    ASSERT_FALSE(in_use);
    EXPECT_EQ(in_use.error().status, pai::Status::ObjectInUse);
    ASSERT_TRUE(f->remove());
    ASSERT_TRUE(g.remove());
    // The binding went with the GEM port.
    EXPECT_TRUE(other.set_sai_bridge_port(kBridgePort));
}

// Subscriber frames, built per the IEEE 802.1Q / RFC 791 / RFC 768 layouts.
namespace frames {

using Bytes = std::vector<std::uint8_t>;

Bytes ethernet(std::array<std::uint8_t, 6> dst, std::optional<std::uint16_t> vid, std::uint16_t ethertype,
               const Bytes& payload) {
    Bytes f(dst.begin(), dst.end());
    f.insert(f.end(), {0x02, 0x00, 0x5e, 0x00, 0x00, 0x01});
    if (vid) f.insert(f.end(), {0x81, 0x00, static_cast<std::uint8_t>(*vid >> 8), static_cast<std::uint8_t>(*vid)});
    f.push_back(static_cast<std::uint8_t>(ethertype >> 8));
    f.push_back(static_cast<std::uint8_t>(ethertype));
    f.insert(f.end(), payload.begin(), payload.end());
    if (f.size() < 60) f.resize(60);
    return f;
}

Bytes ipv4(std::uint8_t protocol, const Bytes& l4) {
    const auto len = static_cast<std::uint16_t>(20 + l4.size());
    Bytes ip = {0x45, 0, static_cast<std::uint8_t>(len >> 8), static_cast<std::uint8_t>(len), 0, 0, 0, 0, 64,
                protocol, 0, 0, 0, 0, 0, 0, 255, 255, 255, 255};
    ip.insert(ip.end(), l4.begin(), l4.end());
    return ip;
}

// EAPOL-Start to the PAE group address.
Bytes eapol(std::optional<std::uint16_t> vid = std::nullopt) {
    return ethernet({0x01, 0x80, 0xc2, 0x00, 0x00, 0x03}, vid, 0x888E, {0x01, 0x01, 0x00, 0x00});
}

// DHCPDISCOVER, client port 68 to server port 67 (RFC 2131): BOOTP header,
// magic cookie, message type option, end.
Bytes dhcp(std::optional<std::uint16_t> vid = std::nullopt) {
    Bytes bootp(236);
    bootp[0] = 1;  // BOOTREQUEST
    bootp[1] = 1;  // Ethernet
    bootp[2] = 6;
    bootp[4] = 0x50;  // xid
    const std::uint8_t chaddr[] = {0x02, 0x00, 0x5e, 0x00, 0x00, 0x01};
    std::ranges::copy(chaddr, bootp.begin() + 28);
    bootp.insert(bootp.end(), {0x63, 0x82, 0x53, 0x63, 53, 1, 1, 255});
    const auto len = static_cast<std::uint16_t>(8 + bootp.size());
    Bytes udp = {0x00, 68, 0x00, 67, static_cast<std::uint8_t>(len >> 8), static_cast<std::uint8_t>(len), 0x00, 0x00};
    udp.insert(udp.end(), bootp.begin(), bootp.end());
    return ethernet({0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, vid, 0x0800, ipv4(17, udp));
}

// IGMPv2 membership report.
Bytes igmp(std::optional<std::uint16_t> vid = std::nullopt) {
    return ethernet({0x01, 0x00, 0x5e, 0x01, 0x01, 0x01}, vid, 0x0800, ipv4(2, {0x16, 0, 0, 0, 239, 1, 1, 1}));
}

}  // namespace frames

class HostPath : public Conformance {
protected:
    void SetUp() override {
        Conformance::SetUp();
        if (!ctx_->supports_host_path()) GTEST_SKIP() << "driver has no host path";
        pon_ = pon();
    }

    // A GEM port on a provisioned, not activated ONU.
    pai::GemPort idle_gem(std::uint16_t onu_id, std::uint16_t gem_id) {
        auto o = pon_.create_onu({.serial = *pai::SerialNumber::parse(std::format("TRAP{:08X}", onu_id)),
                                  .onu_id = onu_id});
        EXPECT_TRUE(o) << o.error().describe();
        if (!o) return {};
        auto tc = o->create_tcont({.alloc_id = gem_id, .dba_profile = profile_.id()});
        EXPECT_TRUE(tc) << tc.error().describe();
        if (!tc) return {};
        auto g = tc->create_gem_port({.gem_id = gem_id});
        EXPECT_TRUE(g) << g.error().describe();
        return g ? *g : pai::GemPort{};
    }

    // ONU 1 in O5 with GEM port 1025 on an assigned T-CONT.
    bool activate() {
        auto o = run(activate_one(pon_, 1));
        if (!o) return false;
        onu_ = *o;
        auto tc = onu_.create_tcont({.alloc_id = 1025, .dba_profile = profile_.id()});
        if (!tc) return false;
        auto g = tc->create_gem_port({.gem_id = 1025});
        if (!g) return false;
        gem_ = *g;
        for (int i = 0; i < 100 && *tc->state() != pai::TcontState::Assigned; ++i)
            wait(50ms);
        return *tc->state() == pai::TcontState::Assigned;
    }

    void wait(pai::Clock::duration d) {
        run([](pai::RunLoop& loop, pai::Clock::duration d) -> pai::Task<void> { co_await loop.sleep_for(d); }(
            ctx_->loop(), d));
    }

    pai::Task<std::optional<pai::Event>> next_packet(pai::Subscription& sub, pai::Clock::duration timeout = 5s) {
        co_return co_await sub.next(timeout);
    }

    std::uint64_t stat(const pai::ObjectHandle& h, pai::StatId id) {
        const pai::StatId ids[] = {id};
        auto v = h.stats(ids);
        return v ? (*v)[0] : ~0ull;
    }

    pai::PonPort pon_;
    pai::Onu onu_;
    pai::GemPort gem_;
};

#define REQUIRE_FRAMES() \
    if (!fixture_sends_frames()) GTEST_SKIP() << "fixture cannot send upstream frames"

TEST_F(HostPath, CreateValidateAndReadBack) {
    CLAUSES("S-5.3 S-5.5 S-6.2 S-6.5 S-8.25 S-8.26");
    auto g = idle_gem(1, 1025);
    using enum pai::Status;
    const auto status = [](const pai::Expected<pai::Trap>& r) { return r ? Success : r.error().status; };

    auto t = ctx_->create_trap({.protocol = pai::TrapProtocol::Dhcpv4, .match_outer_vid = 10, .rate_pps = 100});
    ASSERT_TRUE(t) << t.error().describe();
    EXPECT_EQ(ctx_->type_of(t->id()), pai::ObjectType::Trap);
    EXPECT_EQ(*t->get_as<pai::ObjectId>(PAI_TRAP_ATTR_SCOPE), ctx_->olt());
    EXPECT_EQ(*t->get_as<std::uint32_t>(PAI_TRAP_ATTR_PROTOCOL), PAI_TRAP_PROTOCOL_DHCPV4);
    EXPECT_EQ(*t->get_as<std::uint16_t>(PAI_TRAP_ATTR_MATCH_OUTER_VID), 10);
    EXPECT_EQ(*t->get_as<std::uint32_t>(PAI_TRAP_ATTR_ACTION), PAI_TRAP_ACTION_TRAP);
    EXPECT_EQ(*t->get_as<std::uint32_t>(PAI_TRAP_ATTR_RATE_PPS), 100u);
    EXPECT_TRUE(*t->get_as<bool>(PAI_TRAP_ATTR_ADMIN_STATE));
    ASSERT_TRUE(t->set_rate_pps(5));
    EXPECT_EQ(*t->get_as<std::uint32_t>(PAI_TRAP_ATTR_RATE_PPS), 5u);
    ASSERT_TRUE(t->set(PAI_TRAP_ATTR_ACTION, std::uint32_t{PAI_TRAP_ACTION_COPY}));
    auto co = t->set(PAI_TRAP_ATTR_MATCH_OUTER_VID, std::uint16_t{11});
    ASSERT_FALSE(co);
    EXPECT_EQ(co.error().status, AttrNotSettable);

    // Unique per scope; the same match in another scope is a different trap.
    EXPECT_EQ(status(ctx_->create_trap({.protocol = pai::TrapProtocol::Dhcpv4, .match_outer_vid = 10})),
              ItemAlreadyExists);
    EXPECT_EQ(status(g.create_trap({.protocol = pai::TrapProtocol::Dhcpv4, .match_outer_vid = 10})), Success);

    EXPECT_EQ(status(g.create_trap({.protocol = pai::TrapProtocol::Custom})), MandatoryAttrMissing);
    EXPECT_EQ(status(g.create_trap({.protocol = pai::TrapProtocol::Eapol, .match_ethertype = 0x888E})),
              InvalidAttrValue);
    EXPECT_EQ(status(g.create_trap({.protocol = pai::TrapProtocol::Custom, .match_ethertype = 0x0800,
                                    .match_l4_port = 53})),
              InvalidAttrValue);
    EXPECT_EQ(status(g.create_trap({.protocol = pai::TrapProtocol::Arp, .match_outer_vid = 4095})),
              InvalidAttrValue);
    EXPECT_EQ(status(g.create_trap({.protocol = pai::TrapProtocol::Custom, .match_ethertype = 0x0800,
                                    .match_ip_protocol = 17, .match_l4_port = 53})),
              Success);
    auto tc = ctx_->create_trap(*g.get_as<pai::ObjectId>(PAI_GEM_PORT_ATTR_TCONT),
                                {.protocol = pai::TrapProtocol::Igmp});
    ASSERT_FALSE(tc);
    EXPECT_EQ(tc.error().status, InvalidObjectId);

    // A scope with traps stays until they are gone.
    auto in_use = g.remove();
    ASSERT_FALSE(in_use);
    EXPECT_EQ(in_use.error().status, ObjectInUse);

    auto cap = ctx_->capability(pai::ObjectType::Trap, PAI_TRAP_ATTR_PROTOCOL);
    ASSERT_TRUE(cap);
    EXPECT_TRUE(cap->create_implemented);
    EXPECT_FALSE(cap->set_implemented);
}

TEST_F(HostPath, LiftsFramesWithTheirIdentity) {
    CLAUSES("S-8.25 S-8.26 S-9.6");
    REQUIRE_FRAMES();
    ASSERT_TRUE(activate());
    auto dhcp = onu_.create_trap({.protocol = pai::TrapProtocol::Dhcpv4});
    auto eapol = ctx_->create_trap({.protocol = pai::TrapProtocol::Eapol});
    ASSERT_TRUE(dhcp && eapol);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::PacketReceived)});

    const auto d = frames::dhcp(101);
    send_upstream(pon_, onu_, 1025, d);
    auto ev = run(next_packet(sub));
    ASSERT_TRUE(ev);
    const auto* p = ev->as<pai::PacketReceived>();
    EXPECT_EQ(ev->object, gem_.id());
    EXPECT_EQ(ev->pon, pon_.id());
    EXPECT_EQ(p->onu, onu_.id());
    EXPECT_EQ(p->trap, dhcp->id());
    EXPECT_EQ(p->data, d);

    send_upstream(pon_, onu_, 1025, frames::eapol());
    ev = run(next_packet(sub));
    ASSERT_TRUE(ev);
    EXPECT_EQ(ev->as<pai::PacketReceived>()->trap, eapol->id());

    // No trap for IGMP.
    send_upstream(pon_, onu_, 1025, frames::igmp());
    EXPECT_FALSE(run(next_packet(sub, 500ms)));
    EXPECT_EQ(stat(*dhcp, PAI_TRAP_STAT_PACKETS), 1u);
    EXPECT_EQ(stat(*eapol, PAI_TRAP_STAT_PACKETS), 1u);
}

TEST_F(HostPath, MostSpecificScopeWins) {
    CLAUSES("S-8.25 S-8.26");
    REQUIRE_FRAMES();
    ASSERT_TRUE(activate());
    auto all = ctx_->create_trap({.protocol = pai::TrapProtocol::Eapol});
    auto here = gem_.create_trap({.protocol = pai::TrapProtocol::Eapol, .action = pai::TrapAction::Drop});
    auto vid = pon_.create_trap({.protocol = pai::TrapProtocol::Igmp, .match_outer_vid = 200});
    auto any = pon_.create_trap({.protocol = pai::TrapProtocol::Igmp});
    ASSERT_TRUE(all && here && vid && any);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::PacketReceived)});

    send_upstream(pon_, onu_, 1025, frames::eapol());
    EXPECT_FALSE(run(next_packet(sub, 500ms)));
    EXPECT_EQ(stat(*here, PAI_TRAP_STAT_DROPS), 1u);

    ASSERT_TRUE(here->set_admin_state(false));
    send_upstream(pon_, onu_, 1025, frames::eapol());
    auto ev = run(next_packet(sub));
    ASSERT_TRUE(ev);
    EXPECT_EQ(ev->as<pai::PacketReceived>()->trap, all->id());

    send_upstream(pon_, onu_, 1025, frames::igmp(200));
    ev = run(next_packet(sub));
    ASSERT_TRUE(ev);
    EXPECT_EQ(ev->as<pai::PacketReceived>()->trap, vid->id());
    send_upstream(pon_, onu_, 1025, frames::igmp(300));
    ev = run(next_packet(sub));
    ASSERT_TRUE(ev);
    EXPECT_EQ(ev->as<pai::PacketReceived>()->trap, any->id());
}

TEST_F(HostPath, RateLimitsFramesToTheHost) {
    CLAUSES("S-8.26");
    REQUIRE_FRAMES();
    ASSERT_TRUE(activate());
    auto t = onu_.create_trap({.protocol = pai::TrapProtocol::Eapol, .rate_pps = 2});
    ASSERT_TRUE(t);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::PacketReceived)});
    for (int i = 0; i < 10; ++i) send_upstream(pon_, onu_, 1025, frames::eapol());
    for (int i = 0; i < 50 && stat(*t, PAI_TRAP_STAT_PACKETS) + stat(*t, PAI_TRAP_STAT_RATE_DROPS) < 10; ++i)
        wait(20ms);
    const auto lifted = stat(*t, PAI_TRAP_STAT_PACKETS);
    EXPECT_EQ(lifted + stat(*t, PAI_TRAP_STAT_RATE_DROPS), 10u);
    EXPECT_GE(lifted, 1u);
    EXPECT_LE(lifted, 4u);
}

TEST_F(HostPath, SendsFramesDownstream) {
    CLAUSES("S-8.27 S-7.3");
    auto idle = idle_gem(9, 1100);
    const auto f = frames::dhcp(101);
    auto r = idle.send_packet(f);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().status, pai::Status::Uninitialized);
    ASSERT_TRUE(activate());
    ASSERT_TRUE(gem_.send_packet(f)) << "active ONU";
    auto shortf = gem_.send_packet(std::vector<std::uint8_t>(10));
    ASSERT_FALSE(shortf);
    EXPECT_EQ(shortf.error().status, pai::Status::InvalidParameter);
    const pai::StatId ids[] = {PAI_GEM_PORT_STAT_DS_FRAMES, PAI_GEM_PORT_STAT_DS_BYTES};
    if (auto v = gem_.stats(ids)) {
        EXPECT_EQ((*v)[0], 1u);
        EXPECT_EQ((*v)[1], f.size());
    }
}

TEST_F(HostPath, InternalTagIsUniquePerPonPort) {
    CLAUSES("S-5.5 S-6.5 S-8.28");
    auto cap = ctx_->capability(pai::ObjectType::GemPort, PAI_GEM_PORT_ATTR_INTERNAL_TAG);
    ASSERT_TRUE(cap);
    if (!cap->set_implemented) GTEST_SKIP() << "driver has no internal tag";
    auto a = idle_gem(1, 1025), b = idle_gem(2, 1026);
    ASSERT_TRUE(a.set(PAI_GEM_PORT_ATTR_INTERNAL_TAG, std::uint16_t{100}));
    EXPECT_EQ(*a.get_as<std::uint16_t>(PAI_GEM_PORT_ATTR_INTERNAL_TAG), 100);
    auto dup = b.set(PAI_GEM_PORT_ATTR_INTERNAL_TAG, std::uint16_t{100});
    ASSERT_FALSE(dup);
    EXPECT_EQ(dup.error().status, pai::Status::ItemAlreadyExists);
    auto big = b.set(PAI_GEM_PORT_ATTR_INTERNAL_TAG, std::uint16_t{4095});
    ASSERT_FALSE(big);
    EXPECT_EQ(big.error().status, pai::Status::InvalidAttrValue);
    ASSERT_TRUE(a.set(PAI_GEM_PORT_ATTR_INTERNAL_TAG, std::uint16_t{0}));
    EXPECT_TRUE(b.set(PAI_GEM_PORT_ATTR_INTERNAL_TAG, std::uint16_t{100}));
}

class Multicast : public Conformance {
protected:
    void SetUp() override {
        Conformance::SetUp();
        if (!ctx_->supports_multicast_gem()) GTEST_SKIP() << "driver has no multicast GEM ports";
        pon_ = pon();
    }

    pai::GemPort unicast_gem(std::uint16_t onu_id, std::uint16_t gem_id) {
        auto o = pon_.create_onu({.serial = *pai::SerialNumber::parse(std::format("MCST{:08X}", onu_id)),
                                  .onu_id = onu_id});
        EXPECT_TRUE(o) << o.error().describe();
        if (!o) return {};
        auto tc = o->create_tcont({.alloc_id = gem_id, .dba_profile = profile_.id()});
        EXPECT_TRUE(tc) << tc.error().describe();
        if (!tc) return {};
        auto g = tc->create_gem_port({.gem_id = gem_id});
        EXPECT_TRUE(g) << g.error().describe();
        return g ? *g : pai::GemPort{};
    }

    pai::Status create_status(const pai::AttrList& attrs) {
        auto r = ctx_->create(pai::ObjectType::GemPort, pon_.id(), attrs);
        return r ? pai::Status::Success : r.error().status;
    }

    pai::PonPort pon_;
};

TEST_F(Multicast, CreateValidateAndSend) {
    CLAUSES("S-5.3 S-5.5 S-8.29");
    using enum pai::Status;
    auto mc = pon_.create_multicast_gem_port({.gem_id = 4000});
    ASSERT_TRUE(mc) << mc.error().describe();
    EXPECT_EQ(ctx_->type_of(mc->id()), pai::ObjectType::GemPort);
    EXPECT_TRUE(mc->get_as<pai::ObjectId>(PAI_GEM_PORT_ATTR_TCONT)->is_null());
    EXPECT_EQ(*mc->get_as<std::uint32_t>(PAI_GEM_PORT_ATTR_DIRECTION), PAI_GEM_DIRECTION_DOWNSTREAM);
    EXPECT_FALSE(*mc->get_as<bool>(PAI_GEM_PORT_ATTR_ENCRYPTED));

    EXPECT_EQ(create_status({{PAI_GEM_PORT_ATTR_GEM_ID, std::uint16_t{4001}},
                             {PAI_GEM_PORT_ATTR_DIRECTION, std::uint32_t{PAI_GEM_DIRECTION_BIDIRECTIONAL}}}),
              InvalidAttrValue);
    EXPECT_EQ(create_status({{PAI_GEM_PORT_ATTR_GEM_ID, std::uint16_t{4001}}, {PAI_GEM_PORT_ATTR_ENCRYPTED, true}}),
              InvalidAttrValue);
    auto enc = mc->set(PAI_GEM_PORT_ATTR_ENCRYPTED, true);
    ASSERT_FALSE(enc);
    EXPECT_EQ(enc.error().status, InvalidAttrValue);

    // One GEM port ID space per PON port, multicast or not.
    EXPECT_EQ(create_status({{PAI_GEM_PORT_ATTR_GEM_ID, std::uint16_t{4000}}}), ItemAlreadyExists);
    auto onu = pon_.create_onu({.serial = *pai::SerialNumber::parse("MCST00000001"), .onu_id = 1});
    ASSERT_TRUE(onu) << onu.error().describe();
    auto tc = onu->create_tcont({.alloc_id = 1100, .dba_profile = profile_.id()});
    ASSERT_TRUE(tc) << tc.error().describe();
    auto dup = tc->create_gem_port({.gem_id = 4000});
    ASSERT_FALSE(dup);
    EXPECT_EQ(dup.error().status, ItemAlreadyExists);

    // No ONU has to be up: the frame goes onto the PON.
    if (ctx_->supports_host_path()) {
        const auto f = frames::dhcp(4000);
        ASSERT_TRUE(mc->send_packet(f)) << "PON port enabled, no ONU in O5";
        const pai::StatId ids[] = {PAI_GEM_PORT_STAT_DS_FRAMES};
        if (auto v = mc->stats(ids)) EXPECT_EQ((*v)[0], 1u);
    }

    ASSERT_TRUE(tc->remove());
    ASSERT_TRUE(onu->remove());
    auto in_use = pon_.remove();
    ASSERT_FALSE(in_use);
    EXPECT_EQ(in_use.error().status, ObjectInUse);
    ASSERT_TRUE(mc->remove());
    EXPECT_TRUE(pon_.remove());
}

TEST_F(Multicast, FlowsAreDownstreamAndCompeteOnThePonPort) {
    CLAUSES("S-8.12 S-8.14 S-8.29");
    if (!ctx_->supports(pai::ObjectType::Flow)) GTEST_SKIP() << "driver has no flows";
    using enum pai::Status;
    const auto status = [](const pai::Expected<pai::Flow>& r) { return r ? Success : r.error().status; };
    auto mc = pon_.create_multicast_gem_port({.gem_id = 4000});
    ASSERT_TRUE(mc) << mc.error().describe();
    const pai::FlowSpec down{.direction = pai::FlowDirection::Downstream,
                             .match_outer_vid = 4000,
                             .action = pai::VlanAction::Pop};
    EXPECT_EQ(status(mc->create_flow({.direction = pai::FlowDirection::Upstream})), InvalidAttrValue);
    auto f = mc->create_flow(down);
    ASSERT_TRUE(f) << f.error().describe();
    auto g = unicast_gem(1, 1025);
    EXPECT_EQ(status(g.create_flow(down)), ItemAlreadyExists);

    auto in_use = mc->remove();
    ASSERT_FALSE(in_use);
    EXPECT_EQ(in_use.error().status, ObjectInUse);
    ASSERT_TRUE(f->remove());
    ASSERT_TRUE(mc->remove());
    EXPECT_EQ(status(g.create_flow(down)), Success);
}

// The PON has to outlive the driver instance. Hardware does that by itself;
// vpai's in-process loopback needs its persist mode.
class WarmRestart : public Conformance {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        olt_id_ = std::string("warm-") + info->name() + "-" + std::to_string(::getpid());
        state_path_ = "/tmp/pai-conformance-" + olt_id_ + ".json";
        std::remove(state_path_.c_str());
        ctx_ = open(false);
        ASSERT_TRUE(ctx_);
        record_driver();
        if (!ctx_->supports_warm_restart()) GTEST_SKIP() << "driver has no warm restart";
    }
    void TearDown() override {
        Conformance::TearDown();
        if (!state_path_.empty()) std::remove(state_path_.c_str());
    }

    std::unique_ptr<pai::Context> open(bool warm) {
        auto cfg = config();
        if (!custom_config()) {
            cfg.emplace_back("loopback.persist", "1");
            cfg.emplace_back("olt_id", olt_id_);
        }
        cfg.emplace_back(PAI_CONFIG_STATE_PATH, state_path_);
        cfg.emplace_back(PAI_CONFIG_RECONCILE_WINDOW_MS, "0");
        if (warm) cfg.emplace_back(PAI_CONFIG_WARM_BOOT, "1");
        auto c = pai::Context::open(driver(), cfg);
        EXPECT_TRUE(c) << c.error().describe();
        return c ? std::move(*c) : nullptr;
    }

    std::string olt_id_;
    std::string state_path_;
};

TEST_F(WarmRestart, ColdStartWithoutSavedState) {
    CLAUSES("S-3.8");
    auto c = open(true);
    ASSERT_TRUE(c);
    EXPECT_FALSE(c->warm_booted());
    EXPECT_FALSE(c->reconciling());
}

TEST_F(WarmRestart, KeepsOnusOperationalAndObjectIds) {
    CLAUSES("S-3.7 S-3.8 S-3.9 S-3.10 S-3.11");
    auto prof = ctx_->create_dba_profile({.assured_bps = 1'000'000, .max_bps = 10'000'000});
    ASSERT_TRUE(prof);
    auto p = pon();
    auto kept = run(activate_one(p, 1));
    auto dropped = run(activate_one(p, 2));
    ASSERT_TRUE(kept && dropped);
    auto tc = kept->create_tcont({.alloc_id = 1025, .dba_profile = prof->id()});
    ASSERT_TRUE(tc);
    auto gem = tc->create_gem_port({.gem_id = 1025});
    ASSERT_TRUE(gem);
    const auto serial = *kept->get_as<pai::SerialNumber>(PAI_ONU_ATTR_SERIAL_NUMBER);
    // The saved state holds the T-CONT as the ONU last acknowledged it.
    for (int i = 0; i < 100 && *tc->state() != pai::TcontState::Assigned; ++i)
        std::this_thread::sleep_for(50ms);
    ASSERT_EQ(*tc->state(), pai::TcontState::Assigned);

    ASSERT_TRUE(ctx_->shutdown_warm());
    EXPECT_EQ(ctx_->olt_attr(PAI_OLT_ATTR_VENDOR).error().status, pai::Status::Uninitialized);

    // Keep the old context (and with it the driver library) until the new one is open.
    auto next = open(true);
    ASSERT_TRUE(next);
    ctx_ = std::move(next);
    ASSERT_TRUE(ctx_->warm_booted());
    ASSERT_TRUE(ctx_->reconciling());
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::mask({pai::EventKind::OnuStateChanged,
                                                                 pai::EventKind::PonStateChanged})});

    auto prof2 = ctx_->create_dba_profile({.assured_bps = 1'000'000, .max_bps = 10'000'000});
    ASSERT_TRUE(prof2);
    EXPECT_EQ(prof2->id(), prof->id());
    auto p2 = pon();
    EXPECT_EQ(p2.id(), p.id());
    auto kept2 = p2.create_onu({.serial = serial, .onu_id = 1});
    ASSERT_TRUE(kept2) << kept2.error().describe();
    EXPECT_EQ(kept2->id(), kept->id());
    EXPECT_EQ(*kept2->state(), pai::OnuState::O5);
    auto tc2 = kept2->create_tcont({.alloc_id = 1025, .dba_profile = prof2->id()});
    ASSERT_TRUE(tc2);
    EXPECT_EQ(tc2->id(), tc->id());
    EXPECT_EQ(*tc2->state(), pai::TcontState::Assigned);
    auto gem2 = tc2->create_gem_port({.gem_id = 1025});
    ASSERT_TRUE(gem2);
    EXPECT_EQ(gem2->id(), gem->id());

    auto removed = ctx_->end_reconcile();
    ASSERT_TRUE(removed);
    EXPECT_EQ(*removed, 1u) << "the ONU that was not replayed";
    EXPECT_FALSE(ctx_->reconciling());
    EXPECT_EQ(ctx_->type_of(dropped->id()), pai::ObjectType::Null);

    // Keepalive keeps running across the restart without any state change.
    std::string unexpected;
    EXPECT_FALSE(run(expect_event(sub, [&](const pai::Event& e) {
        unexpected = pai::describe(e);
        return true;
    }, 1s))) << unexpected;
    EXPECT_EQ(*kept2->state(), pai::OnuState::O5);
}

TEST_F(WarmRestart, ReconcilesChannelGroups) {
    CLAUSES("S-3.9 S-8.22");
    if (!ctx_->supports(pai::ObjectType::ChannelGroup)) GTEST_SKIP() << "no channel group support";
    auto make = [&](const pai::ChannelGroup& g, std::uint32_t index) {
        return ctx_->create_pon_port({.index = index,
                                      .tech = pai::Tech::NgPon2,
                                      .admin_up = true,
                                      .keepalive_ms = 200,
                                      .los_threshold = 2,
                                      .channel_group = g.id(),
                                      .channel_id = index});
    };
    auto g = ctx_->create_channel_group();
    ASSERT_TRUE(g);
    auto ct0 = make(*g, 0);
    auto ct1 = make(*g, 1);
    ASSERT_TRUE(ct0 && ct1);
    auto disc = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered)});
    auto sns = run(discover(disc, 1));
    ASSERT_EQ(sns.size(), 1u);
    auto onu = g->create_onu({.serial = sns[0], .onu_id = 1, .channel_termination = ct1->id()});
    ASSERT_TRUE(onu);
    auto tsub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuTuned)});
    ASSERT_TRUE(run(onu->activate(10s)));
    ASSERT_TRUE(run(expect_event(tsub, [](const pai::Event& e) { return e.as<pai::OnuTuned>()->success; })));

    ASSERT_TRUE(ctx_->shutdown_warm());
    auto next = open(true);
    ASSERT_TRUE(next);
    ctx_ = std::move(next);
    ASSERT_TRUE(ctx_->reconciling());
    auto g2 = ctx_->create_channel_group();
    ASSERT_TRUE(g2);
    EXPECT_EQ(g2->id(), g->id());
    auto ct0b = make(*g2, 0);
    auto ct1b = make(*g2, 1);
    ASSERT_TRUE(ct0b && ct1b);
    EXPECT_EQ(ct0b->id(), ct0->id());
    EXPECT_EQ(ct1b->id(), ct1->id());
    auto onu2 = g2->create_onu({.serial = sns[0], .onu_id = 1, .channel_termination = ct1->id()});
    ASSERT_TRUE(onu2) << onu2.error().describe();
    EXPECT_EQ(onu2->id(), onu->id());
    EXPECT_EQ(*onu2->state(), pai::OnuState::O5);
    EXPECT_EQ(*onu2->active_channel_termination(), ct1->id());
    auto removed = ctx_->end_reconcile();
    ASSERT_TRUE(removed);
    EXPECT_EQ(*removed, 0u);
    EXPECT_TRUE(run(onu2->tune(ct0->id(), 10s)));
}

TEST_F(WarmRestart, ReconcilesMulticastGemPorts) {
    CLAUSES("S-3.9 S-3.10 S-8.29");
    if (!ctx_->supports_multicast_gem()) GTEST_SKIP() << "driver has no multicast GEM ports";
    auto p = pon();
    auto kept = p.create_multicast_gem_port({.gem_id = 4000});
    auto dropped = p.create_multicast_gem_port({.gem_id = 4001});
    ASSERT_TRUE(kept && dropped);

    ASSERT_TRUE(ctx_->shutdown_warm());
    auto next = open(true);
    ASSERT_TRUE(next);
    ctx_ = std::move(next);
    auto p2 = pon();
    EXPECT_EQ(p2.id(), p.id());
    auto kept2 = p2.create_multicast_gem_port({.gem_id = 4000});
    ASSERT_TRUE(kept2) << kept2.error().describe();
    EXPECT_EQ(kept2->id(), kept->id());
    auto removed = ctx_->end_reconcile();
    ASSERT_TRUE(removed);
    EXPECT_EQ(*removed, 1u);
    EXPECT_EQ(ctx_->type_of(dropped->id()), pai::ObjectType::Null);
    EXPECT_EQ(*kept2->get_as<std::uint32_t>(PAI_GEM_PORT_ATTR_DIRECTION), PAI_GEM_DIRECTION_DOWNSTREAM);
    auto in_use = p2.remove();
    ASSERT_FALSE(in_use);
    EXPECT_EQ(in_use.error().status, pai::Status::ObjectInUse);
}

TEST_F(WarmRestart, ReconcilesFlowsAndBridgePorts) {
    CLAUSES("S-3.9 S-3.10");
    auto prof = ctx_->create_dba_profile({.max_bps = 10'000'000});
    ASSERT_TRUE(prof);
    auto p = pon();
    const auto sn = *pai::SerialNumber::parse("WARM00000001");
    auto onu = p.create_onu({.serial = sn, .onu_id = 1});
    ASSERT_TRUE(onu);
    auto tc = onu->create_tcont({.alloc_id = 1025, .dba_profile = prof->id()});
    ASSERT_TRUE(tc);
    constexpr std::uint64_t kBridgePort = 0x3a000000000401;
    auto gem = tc->create_gem_port({.gem_id = 1025, .sai_bridge_port = kBridgePort});
    ASSERT_TRUE(gem);
    const pai::FlowSpec us{.match_outer_vid = 10, .action = pai::VlanAction::Translate, .action_vid = 1001};
    pai::FlowSpec ds{.direction = pai::FlowDirection::Downstream,
                     .match_outer_vid = 1001,
                     .action = pai::VlanAction::Translate,
                     .action_vid = 10};
    auto f_us = gem->create_flow(us);
    auto f_ds = gem->create_flow(ds);
    auto f_gone = gem->create_flow({.match_outer_vid = 20});
    ASSERT_TRUE(f_us && f_ds && f_gone);

    ASSERT_TRUE(ctx_->shutdown_warm());
    auto next = open(true);
    ASSERT_TRUE(next && next->warm_booted());
    ctx_ = std::move(next);

    auto prof2 = ctx_->create_dba_profile({.max_bps = 10'000'000});
    auto p2 = pon();
    auto onu2 = p2.create_onu({.serial = sn, .onu_id = 1});
    ASSERT_TRUE(prof2 && onu2);
    auto tc2 = onu2->create_tcont({.alloc_id = 1025, .dba_profile = prof2->id()});
    ASSERT_TRUE(tc2);
    // Without the binding in the replay the restored one stays.
    auto gem2 = tc2->create_gem_port({.gem_id = 1025});
    ASSERT_TRUE(gem2);
    EXPECT_EQ(gem2->id(), gem->id());
    EXPECT_EQ(*gem2->sai_bridge_port(), kBridgePort);
    // Same rule: same ID. Same frames with another action: a new flow replaces it.
    auto us2 = gem2->create_flow(us);
    ASSERT_TRUE(us2) << us2.error().describe();
    EXPECT_EQ(us2->id(), f_us->id());
    ds.action = pai::VlanAction::Pop;
    ds.action_vid.reset();
    auto ds2 = gem2->create_flow(ds);
    ASSERT_TRUE(ds2) << ds2.error().describe();
    EXPECT_NE(ds2->id(), f_ds->id());
    EXPECT_EQ(ctx_->type_of(f_ds->id()), pai::ObjectType::Null);

    auto removed = ctx_->end_reconcile();
    ASSERT_TRUE(removed);
    EXPECT_EQ(*removed, 1u) << "the flow that was not replayed";
    EXPECT_EQ(ctx_->type_of(f_gone->id()), pai::ObjectType::Null);
    EXPECT_EQ(ctx_->type_of(us2->id()), pai::ObjectType::Flow);
}

TEST_F(WarmRestart, ReconcilesTrapsAndInternalTags) {
    CLAUSES("S-3.9 S-3.10");
    if (!ctx_->supports_host_path()) GTEST_SKIP() << "driver has no host path";
    auto prof = ctx_->create_dba_profile({.max_bps = 10'000'000});
    auto p = pon();
    const auto sn = *pai::SerialNumber::parse("WARM00000002");
    auto onu = p.create_onu({.serial = sn, .onu_id = 1});
    ASSERT_TRUE(prof && onu);
    auto tc = onu->create_tcont({.alloc_id = 1025, .dba_profile = prof->id()});
    ASSERT_TRUE(tc);
    const bool tags = ctx_->capability(pai::ObjectType::GemPort, PAI_GEM_PORT_ATTR_INTERNAL_TAG)->set_implemented;
    pai::GemPortSpec gs{.gem_id = 1025};
    if (tags) gs.internal_tag = 300;
    auto gem = tc->create_gem_port(gs);
    ASSERT_TRUE(gem);
    auto kept = gem->create_trap({.protocol = pai::TrapProtocol::Dhcpv4, .rate_pps = 10});
    auto gone = ctx_->create_trap({.protocol = pai::TrapProtocol::Eapol});
    ASSERT_TRUE(kept && gone);

    ASSERT_TRUE(ctx_->shutdown_warm());
    auto next = open(true);
    ASSERT_TRUE(next && next->warm_booted());
    ctx_ = std::move(next);
    auto prof2 = ctx_->create_dba_profile({.max_bps = 10'000'000});
    auto p2 = pon();
    auto onu2 = p2.create_onu({.serial = sn, .onu_id = 1});
    ASSERT_TRUE(prof2 && onu2);
    auto tc2 = onu2->create_tcont({.alloc_id = 1025, .dba_profile = prof2->id()});
    ASSERT_TRUE(tc2);
    auto gem2 = tc2->create_gem_port({.gem_id = 1025});
    ASSERT_TRUE(gem2);
    if (tags) EXPECT_EQ(*gem2->get_as<std::uint16_t>(PAI_GEM_PORT_ATTR_INTERNAL_TAG), 300);
    // Same match: same ID, with the replayed rate.
    auto kept2 = gem2->create_trap({.protocol = pai::TrapProtocol::Dhcpv4, .rate_pps = 20});
    ASSERT_TRUE(kept2) << kept2.error().describe();
    EXPECT_EQ(kept2->id(), kept->id());
    EXPECT_EQ(*kept2->get_as<std::uint32_t>(PAI_TRAP_ATTR_RATE_PPS), 20u);
    auto removed = ctx_->end_reconcile();
    ASSERT_TRUE(removed);
    EXPECT_EQ(*removed, 1u) << "the trap that was not replayed";
    EXPECT_EQ(ctx_->type_of(gone->id()), pai::ObjectType::Null);
}

}  // namespace
