// SPDX-License-Identifier: Apache-2.0
//
// In-process ONUs. The fleet speaks the same JSON topics as pai-onusim over
// Kafka, so the driver code path is the same; only the broker is missing.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "onu_fleet.h"
#include "transport.h"

namespace vpai {
namespace {

using Clock = OnuFleet::Clock;
using std::chrono::milliseconds;

std::string opt(const Options& o, const std::string& k, const std::string& dflt) {
    auto it = o.find(k);
    return it == o.end() ? dflt : it->second;
}

FleetConfig config_of(const Options& o) {
    FleetConfig c;
    c.olt = opt(o, "olt_id", "olt-1");
    const std::string given = opt(o, "loopback.sn_prefix", "LOOP");
    std::string prefix;
    for (std::size_t k = 0; k < 4; ++k) prefix += given.empty() ? 'X' : given[k % given.size()];
    const auto stagger = milliseconds(std::stoi(opt(o, "loopback.stagger_ms", "2")));
    const int pons = std::max(1, std::stoi(opt(o, "loopback.pons", "1")));
    c.onus = parse_fleet(prefix + ":" + opt(o, "loopback.onus", "8") + ":" + std::to_string(pons), stagger)
                 .value_or(std::vector<FleetOnu>{});
    c.sn_interval = milliseconds(std::stoi(opt(o, "loopback.sn_interval_ms", "100")));
    c.sr_interval = milliseconds(std::stoi(opt(o, "loopback.sr_interval_ms", "100")));
    c.unis = std::stoi(opt(o, "loopback.unis", "0"));
    c.version = "vpai-loop-1.0";
    c.equipment_id = "vpai-loopback";
    return c;
}

class LoopbackTransport final : public Transport {
public:
    explicit LoopbackTransport(const Options& o) : fleet_(config_of(o), Clock::now()) {}

    void send(const std::string& t, const std::string&, const std::string& value) override {
        std::lock_guard lk(mu_);
        // Commands are a shared topic: the driver reads back its own.
        if (t == topic::kCommands) inbox_.push_back({t, {}, value});
        fleet_.receive(t, value, Clock::now());
        collect();
        cv_.notify_one();
    }

    void poll(int timeout_ms, std::vector<Message>& out) override {
        std::unique_lock lk(mu_);
        const auto deadline = Clock::now() + milliseconds(timeout_ms);
        for (;;) {
            const auto next = fleet_.tick(Clock::now());
            collect();
            if (!inbox_.empty() || Clock::now() >= deadline) break;
            cv_.wait_until(lk, std::min(deadline, next));
        }
        while (!inbox_.empty()) {
            out.push_back(std::move(inbox_.front()));
            inbox_.pop_front();
        }
    }

    std::string describe() const override { return "loopback"; }

    // Drops traffic queued while no driver was attached, like a broker
    // consumer that starts at the log end.
    void reattach() {
        std::lock_guard lk(mu_);
        collect();
        inbox_.clear();
    }

private:
    void collect() {
        for (auto& m : fleet_.drain()) inbox_.push_back(std::move(m));
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Message> inbox_;
    OnuFleet fleet_;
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
