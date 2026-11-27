// Driver conformance suite. Runs against vpai's in-process loopback by default;
// set PAI_CONFORMANCE_DRIVER (and PAI_CONFORMANCE_CONFIG="k=v,k=v") to point it
// at another driver whose PON 0 has at least four ONUs connected.
#include <coroutine>
#include <expected>
#include <variant>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <unistd.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <vpai_ext.h>

import pai;

using namespace std::chrono_literals;
using json = nlohmann::json;

namespace {

pai::Config config() {
    if (const char* env = std::getenv("PAI_CONFORMANCE_CONFIG")) {
        pai::Config c;
        std::string s = env;
        for (std::size_t pos = 0; pos <= s.size();) {
            auto end = s.find(',', pos);
            if (end == std::string::npos) end = s.size();
            auto kv = s.substr(pos, end - pos);
            if (auto eq = kv.find('='); eq != std::string::npos) c.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
            pos = end + 1;
        }
        return c;
    }
    return {{"transport", "loopback"},  {"loopback.onus", "4"},      {"loopback.sn_interval_ms", "50"},
            {"beacon_ms", "200"},       {"dba_cycle_ms", "100"},     {"discovery_holdoff_ms", "500"},
            {"step_timeout_ms", "300"}, {"loopback.stagger_ms", "1"}};
}

std::string driver() {
    const char* env = std::getenv("PAI_CONFORMANCE_DRIVER");
    return env ? env : PAI_CONFORMANCE_DEFAULT_DRIVER;
}

class Conformance : public ::testing::Test {
protected:
    void SetUp() override {
        auto c = pai::Context::open(driver(), config());
        ASSERT_TRUE(c) << c.error().describe();
        ctx_ = std::move(*c);
        auto prof = ctx_->create_dba_profile({.assured_bps = 1'000'000, .max_bps = 10'000'000});
        ASSERT_TRUE(prof) << prof.error().describe();
        profile_ = *prof;
    }

    template <class T>
    T run(pai::Task<T> t) {
        return ctx_->loop().block_on(std::move(t));
    }

    pai::PonPort pon(pai::AuthMode auth = pai::AuthMode::SerialNumber) {
        auto p = ctx_->create_pon_port({.index = 0,
                                        .tech = pai::Tech::XgsPon,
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
};

pai::Task<bool> expect_event(pai::Subscription& sub, auto pred, pai::Clock::duration timeout = 10s) {
    const auto deadline = pai::Clock::now() + timeout;
    while (pai::Clock::now() < deadline) {
        auto ev = co_await sub.next(deadline - pai::Clock::now());
        if (!ev) co_return false;
        if (pred(*ev)) co_return true;
    }
    co_return false;
}

TEST_F(Conformance, ReportsIdentityAndCapabilities) {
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

TEST_F(Conformance, DiscoversActivatesAndProvisions) {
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

TEST_F(Conformance, EnforcesIdRangesAndUniqueness) {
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

TEST_F(Conformance, RemoveRespectsDependencies) {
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

TEST_F(Conformance, OmciPassthroughMibUpload) {
    auto p = pon();
    auto onu = run(activate_one(p, 2));
    ASSERT_TRUE(onu);
    auto ch = onu->open_omci();
    auto body = [](pai::OmciChannel& ch) -> pai::Task<int> {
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
    };
    EXPECT_GT(run(body(ch)), 0);
    auto st = onu->stats(std::vector<pai::StatId>{PAI_ONU_STAT_OMCI_TX, PAI_ONU_STAT_OMCI_RX});
    ASSERT_TRUE(st);
    EXPECT_GE((*st)[0], 3u);
    EXPECT_GE((*st)[1], 3u);
}

TEST_F(Conformance, LosRaisedAndClearedOnRecovery) {
    auto p = pon();
    auto onu = run(activate_one(p, 3));
    ASSERT_TRUE(onu);
    auto sub = ctx_->subscribe({.object = onu->id()});
    const json cmd = {{"kind", "inject_los"}, {"pon", 0}, {"onu", 3}};
    const auto s = cmd.dump();
    ASSERT_TRUE(ctx_->set(ctx_->olt(), pai::ObjectType::Olt, VPAI_OLT_ATTR_INJECT_COMMAND,
                          std::vector<std::uint8_t>(s.begin(), s.end())));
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

TEST_F(Conformance, DyingGaspOnPowerOff) {
    auto p = pon();
    auto onu = run(activate_one(p, 4));
    ASSERT_TRUE(onu);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuAlarmChanged), .object = onu->id()});
    const json cmd = {{"kind", "onu_power_off"}, {"pon", 0}, {"onu", 4}};
    const auto s = cmd.dump();
    ASSERT_TRUE(ctx_->set(ctx_->olt(), pai::ObjectType::Olt, VPAI_OLT_ATTR_INJECT_COMMAND,
                          std::vector<std::uint8_t>(s.begin(), s.end())));
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        auto* a = e.as<pai::OnuAlarmChanged>();
        return a->alarm == pai::OnuAlarm::DyingGasp && a->raised;
    })));
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        auto* a = e.as<pai::OnuAlarmChanged>();
        return a->alarm == pai::OnuAlarm::Los && a->raised;
    })));
}

TEST_F(Conformance, PasswordMismatchFailsActivation) {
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

TEST_F(Conformance, PasswordMatchActivates) {
    auto p = pon(pai::AuthMode::Password);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered)});
    auto sns = run(discover(sub, 1));
    ASSERT_EQ(sns.size(), 1u);
    auto onu = p.create_onu({.serial = sns[0], .onu_id = 11, .password = sns[0].to_string()});
    ASSERT_TRUE(onu);
    auto r = run(onu->activate(10s));
    EXPECT_TRUE(r) << r.error().describe();
}

TEST_F(Conformance, AdminDownDeactivates) {
    auto p = pon();
    auto onu = run(activate_one(p, 12));
    ASSERT_TRUE(onu);
    ASSERT_TRUE(onu->deactivate());
    EXPECT_NE(*onu->state(), pai::OnuState::O5);
}

// Type-B protection. Fibre cuts are injected through vpai's TRUNK_FAIL hook,
// so these run against vpai only.
class Protection : public Conformance {
protected:
    void SetUp() override {
        Conformance::SetUp();
        if (ctx_->driver_name() != "vpai") GTEST_SKIP() << "needs vpai's trunk-fail hook";
        if (!ctx_->supports(pai::ObjectType::ProtectionGroup)) GTEST_SKIP() << "no protection support";
    }

    pai::PonPort protect_port() {
        auto p = ctx_->create_pon_port(
            {.index = 1, .tech = pai::Tech::XgsPon, .admin_up = true, .keepalive_ms = 200, .los_threshold = 2});
        EXPECT_TRUE(p) << p.error().describe();
        return p ? *p : pai::PonPort{};
    }

    void cut(const pai::PonPort& p, bool fail) {
        ASSERT_TRUE(ctx_->set(p.id(), pai::ObjectType::PonPort, VPAI_PON_ATTR_TRUNK_FAIL, fail));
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

TEST_F(Conformance, TrunkFailureWithoutProtectionLosesOnus) {
    if (ctx_->driver_name() != "vpai") GTEST_SKIP() << "needs vpai's trunk-fail hook";
    auto p = pon();
    auto onu = run(activate_one(p, 13));
    ASSERT_TRUE(onu);
    auto sub = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuAlarmChanged)});
    ASSERT_TRUE(ctx_->set(p.id(), pai::ObjectType::PonPort, VPAI_PON_ATTR_TRUNK_FAIL, true));
    EXPECT_EQ(*p.oper_status(), pai::OperStatus::Down);
    EXPECT_TRUE(run(expect_event(sub, [](const pai::Event& e) {
        auto* a = e.as<pai::OnuAlarmChanged>();
        return a->alarm == pai::OnuAlarm::Los && a->raised;
    })));
}

TEST_F(Protection, SwitchesOnSignalFailAndReverts) {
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

// Warm restart needs the emulated fibre to survive the driver, which only the
// loopback's persist mode provides in-process.
class WarmRestart : public Conformance {
protected:
    void SetUp() override {
        if (std::getenv("PAI_CONFORMANCE_CONFIG")) GTEST_SKIP() << "needs the loopback transport";
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        olt_id_ = std::string("warm-") + info->name() + "-" + std::to_string(::getpid());
        state_path_ = "/tmp/pai-conformance-" + olt_id_ + ".json";
        std::remove(state_path_.c_str());
        ctx_ = open(false);
        ASSERT_TRUE(ctx_);
        if (!ctx_->supports_warm_restart()) GTEST_SKIP() << "driver has no warm restart";
    }
    void TearDown() override {
        if (!state_path_.empty()) std::remove(state_path_.c_str());
    }

    std::unique_ptr<pai::Context> open(bool warm) {
        auto cfg = config();
        cfg.emplace_back("loopback.persist", "1");
        cfg.emplace_back("olt_id", olt_id_);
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
    auto c = open(true);
    ASSERT_TRUE(c);
    EXPECT_FALSE(c->warm_booted());
    EXPECT_FALSE(c->reconciling());
}

TEST_F(WarmRestart, KeepsOnusOperationalAndObjectIds) {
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
    EXPECT_FALSE(run(expect_event(sub, [](const pai::Event&) { return true; }, 1s)));
    EXPECT_EQ(*kept2->state(), pai::OnuState::O5);
}

}  // namespace
