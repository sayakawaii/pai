// Conformance report: groups results into tiers and prints a summary, plus a
// JSON report when PAI_CONFORMANCE_REPORT names a file.
#include "report.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <pai/drv/pai_drv.h>

namespace conformance {

DriverInfo& driver_info() {
    static DriverInfo info;
    return info;
}

namespace {

struct Tier {
    const char* name;
    const char* requires_;
};

// Test suite -> tier. A driver claims a tier when every test in it passes.
const std::map<std::string, Tier>& tiers() {
    static const std::map<std::string, Tier> t = {
        {"Core", {"core", "objects, activation, ID rules, OMCI passthrough, authentication"}},
        {"MultiOlt", {"core", "objects, activation, ID rules, OMCI passthrough, authentication"}},
        {"Alarms", {"alarms", "fixture: ONU LOS, ONU power, feeder cut"}},
        {"Flows", {"flow", "PAI_OBJECT_TYPE_FLOW"}},
        {"Protection", {"protection", "PAI_OBJECT_TYPE_PROTECTION_GROUP, fixture: feeder cut"}},
        {"WarmRestart", {"warm-restart", "shutdown_warm, reconcile_end"}},
        {"Twdm", {"twdm", "PAI_OBJECT_TYPE_CHANNEL_GROUP, NG-PON2 tuning"}},
        {"HostPath", {"host-path", "PAI_OBJECT_TYPE_TRAP, packet_send, fixture: send_upstream"}},
        {"Multicast", {"multicast", "PAI_OLT_ATTR_MULTICAST_GEM"}},
    };
    return t;
}

const char* order[] = {"core", "alarms", "flow", "protection", "twdm", "host-path", "multicast", "warm-restart"};

class Report : public ::testing::EmptyTestEventListener {
    void OnTestProgramEnd(const ::testing::UnitTest& unit) override {
        struct Result {
            std::string requires_;
            int passed = 0, failed = 0, skipped = 0;
            nlohmann::json tests = nlohmann::json::array();
        };
        std::map<std::string, Result> by_tier;
        for (int i = 0; i < unit.total_test_suite_count(); ++i) {
            const auto* suite = unit.GetTestSuite(i);
            auto t = tiers().find(suite->name());
            if (t == tiers().end()) continue;
            auto& r = by_tier[t->second.name];
            r.requires_ = t->second.requires_;
            for (int j = 0; j < suite->total_test_count(); ++j) {
                const auto* info = suite->GetTestInfo(j);
                if (!info->should_run()) continue;
                const auto* res = info->result();
                std::string status = res->Skipped() ? "skipped" : res->Passed() ? "passed" : "failed";
                std::string note;
                for (int k = 0; k < res->total_part_count(); ++k)
                    if (const char* m = res->GetTestPartResult(k).message(); m && *m) {
                        note = m;
                        break;
                    }
                (status == "passed" ? r.passed : status == "failed" ? r.failed : r.skipped)++;
                nlohmann::json tj = {{"name", std::string(suite->name()) + "." + info->name()}, {"status", status}};
                for (int k = 0; k < res->test_property_count(); ++k)
                    if (const auto& p = res->GetTestProperty(k); std::string(p.key()) == "clauses")
                        tj["clauses"] = p.value();
                if (!note.empty() && status != "passed") tj["note"] = note;
                r.tests.push_back(std::move(tj));
            }
        }

        const auto& d = driver_info();
        nlohmann::json report = {{"pai_api_version", std::to_string(PAI_API_VERSION_MAJOR) + "." +
                                                         std::to_string(PAI_API_VERSION_MINOR)},
                                 {"driver", {{"name", d.driver},
                                             {"vendor", d.vendor},
                                             {"model", d.model},
                                             {"version", d.version}}},
                                 {"fixture", d.fixture.empty() ? nlohmann::json() : nlohmann::json(d.fixture)},
                                 {"tiers", nlohmann::json::object()}};
        std::printf("\nPAI conformance: %s %s (driver %s %s)\n", d.vendor.c_str(), d.model.c_str(), d.driver.c_str(),
                    d.version.c_str());
        for (const char* name : order) {
            auto it = by_tier.find(name);
            if (it == by_tier.end()) continue;
            const auto& r = it->second;
            const char* verdict = r.failed           ? "FAIL"
                                  : r.passed == 0    ? "NOT TESTED"
                                  : r.skipped        ? "PARTIAL"
                                                     : "PASS";
            std::printf("  %-13s %-10s %d passed, %d failed, %d skipped\n", name, verdict, r.passed, r.failed,
                        r.skipped);
            report["tiers"][name] = {{"verdict", verdict},
                                     {"requires", r.requires_},
                                     {"passed", r.passed},
                                     {"failed", r.failed},
                                     {"skipped", r.skipped},
                                     {"tests", r.tests}};
        }
        if (const char* path = std::getenv("PAI_CONFORMANCE_REPORT")) {
            std::ofstream(path) << report.dump(2) << '\n';
            std::printf("  report written to %s\n", path);
        }
    }
};

}  // namespace
}  // namespace conformance

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    ::testing::UnitTest::GetInstance()->listeners().Append(new conformance::Report);
    return RUN_ALL_TESTS();
}
