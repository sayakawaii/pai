// pai-onusim: simulated ONUs behind one OLT, on Kafka (docs/simulator.md).
//
//   pai-onusim --brokers redpanda:9092 --olt olt-1 --onus SIMS:1024:16
//              [--unis 1] [--onu-created-qos] [--http 0.0.0.0:7200]
//
// The HTTP interface reads ONU state and frame counters and injects stimuli:
//   GET  /api/onus                        every ONU
//   GET  /api/packets/sn/<sn>             frame counters, last downstream frames
//   POST /api/packets/sn/<sn>             {"frame":"<hex>"[,"gem":n]} upstream
//   POST /api/onus/<sn>/power-off|power-on|los
// Stimuli go out on the command topic, so the OLT driver sees them too.
// SPDX-License-Identifier: Apache-2.0
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "onu_fleet.h"
#include "transport.h"

namespace {

using vpai::json;
using Clock = vpai::OnuFleet::Clock;

std::atomic<bool> g_stop{false};

void usage() {
    std::fprintf(stderr,
                 "usage: pai-onusim [--brokers HOST:PORT] [--olt ID] [--onus PREFIX:COUNT:PONS[:FIRST]]\n"
                 "                  [--stagger-ms N] [--sn-interval-ms N] [--sr-interval-ms N] [--unis N]\n"
                 "                  [--onu-created-qos] [--http ADDR:PORT|off] [--topic-wait-s N]\n");
}

struct Http {
    int status = 200;
    json body;
};

class Server {
public:
    Server(vpai::OnuFleet& fleet, std::mutex& mu, vpai::Transport& tr) : fleet_(fleet), mu_(mu), tr_(tr) {}

    bool listen(const std::string& addr) {
        const auto colon = addr.rfind(':');
        if (colon == std::string::npos) return false;
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(static_cast<std::uint16_t>(std::stoi(addr.substr(colon + 1))));
        if (inet_pton(AF_INET, addr.substr(0, colon).c_str(), &sa.sin_addr) != 1) return false;
        fd_ = socket(AF_INET, SOCK_STREAM, 0);
        const int one = 1;
        setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(fd_, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || ::listen(fd_, 16) != 0) return false;
        thread_ = std::thread([this] { run(); });
        return true;
    }

    ~Server() {
        if (fd_ >= 0) {
            shutdown(fd_, SHUT_RDWR);
            close(fd_);
        }
        if (thread_.joinable()) thread_.join();
    }

private:
    void run() {
        while (!g_stop) {
            const int c = accept(fd_, nullptr, nullptr);
            if (c < 0) break;
            timeval tv{5, 0};
            setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            serve(c);
            close(c);
        }
    }

    void serve(int c) {
        std::string in;
        char buf[4096];
        std::size_t head_end = std::string::npos, length = 0;
        for (;;) {
            const auto n = recv(c, buf, sizeof buf, 0);
            if (n <= 0) return;
            in.append(buf, static_cast<std::size_t>(n));
            if (head_end == std::string::npos && (head_end = in.find("\r\n\r\n")) != std::string::npos) {
                std::string lower = in.substr(0, head_end);
                for (auto& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (const auto p = lower.find("content-length:"); p != std::string::npos)
                    length = std::stoul(lower.substr(p + 15));
            }
            if (head_end != std::string::npos && in.size() >= head_end + 4 + length) break;
            if (in.size() > (1u << 20)) return;
        }
        const auto sp1 = in.find(' '), sp2 = in.find(' ', sp1 + 1);
        const std::string method = in.substr(0, sp1), path = in.substr(sp1 + 1, sp2 - sp1 - 1);
        const Http r = handle(method, path, in.substr(head_end + 4, length));
        const std::string body = r.body.is_null() ? "{}" : r.body.dump();
        const std::string out = "HTTP/1.1 " + std::to_string(r.status) +
                                (r.status < 300 ? " OK" : " Error") +
                                "\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
                                std::to_string(body.size()) + "\r\n\r\n" + body;
        send(c, out.data(), out.size(), MSG_NOSIGNAL);
    }

    Http handle(const std::string& method, const std::string& path, const std::string& body) {
        static const std::string kPackets = "/api/packets/sn/", kOnus = "/api/onus";
        std::lock_guard lk(mu_);
        if (method == "GET" && (path == kOnus || path == kOnus + "/")) return {200, fleet_.onus()};
        if (path.rfind(kPackets, 0) == 0) {
            const std::string sn = path.substr(kPackets.size());
            if (method == "GET") {
                auto p = fleet_.packets(sn);
                return p.is_null() ? Http{404, {{"error", "unknown ONU"}}} : Http{200, p};
            }
            if (method == "POST") {
                const json req = json::parse(body, nullptr, false);
                if (!req.is_object()) return {400, {{"error", "body is not a JSON object"}}};
                std::optional<std::uint16_t> gem;
                if (req.contains("gem")) gem = req.value<std::uint16_t>("gem", 0);
                if (!fleet_.send_upstream(sn, gem, req.value("frame", "")))
                    return {409, {{"error", "ONU unknown, not in O5, or without an upstream GEM port"}}};
                return {202, {{"queued", true}}};
            }
        }
        if (method == "POST" && path.rfind(kOnus + "/", 0) == 0) {
            const std::string rest = path.substr(kOnus.size() + 1);
            const auto slash = rest.find('/');
            const std::string sn = rest.substr(0, slash), action = slash == std::string::npos ? "" : rest.substr(slash + 1);
            const std::string kind = action == "power-off" ? "onu_power_off"
                                     : action == "power-on" ? "onu_power_on"
                                     : action == "los"      ? "inject_los"
                                                            : "";
            if (kind.empty()) return {404, {{"error", "unknown action"}}};
            json cmd = fleet_.command(sn, kind);
            if (cmd.is_null()) return {404, {{"error", "unknown ONU"}}};
            cmd["source"] = "pai-onusim";
            tr_.send(vpai::topic::kCommands, fleet_.olt(), cmd.dump());
            return {202, cmd};
        }
        return {404, {{"error", "not found"}}};
    }

    vpai::OnuFleet& fleet_;
    std::mutex& mu_;
    vpai::Transport& tr_;
    int fd_ = -1;
    std::thread thread_;
};

}  // namespace

int main(int argc, char** argv) {
    vpai::FleetConfig cfg;
    std::string brokers = "localhost:9092", http = "0.0.0.0:7200", onus = "SIMS:4:1", topic_wait = "60";
    auto stagger = std::chrono::milliseconds(5);
    cfg.unis = 1;
    cfg.sn_interval = std::chrono::milliseconds(250);
    cfg.sr_interval = std::chrono::milliseconds(500);
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--brokers") brokers = next();
        else if (a == "--olt") cfg.olt = next();
        else if (a == "--onus") onus = next();
        else if (a == "--stagger-ms") stagger = std::chrono::milliseconds(std::stoi(next()));
        else if (a == "--sn-interval-ms") cfg.sn_interval = std::chrono::milliseconds(std::stoi(next()));
        else if (a == "--sr-interval-ms") cfg.sr_interval = std::chrono::milliseconds(std::stoi(next()));
        else if (a == "--unis") cfg.unis = std::stoi(next());
        else if (a == "--onu-created-qos") cfg.onu_created_qos = true;
        else if (a == "--http") http = next();
        else if (a == "--topic-wait-s") topic_wait = next();
        else {
            usage();
            return a == "--help" || a == "-h" ? 0 : 2;
        }
    }
    auto fleet_spec = vpai::parse_fleet(onus, stagger);
    if (!fleet_spec) {
        std::fprintf(stderr, "pai-onusim: bad --onus %s\n", onus.c_str());
        return 2;
    }
    cfg.onus = std::move(*fleet_spec);

    using namespace vpai::topic;
    std::string error;
    auto tr = vpai::make_kafka_transport(
        {{"brokers", brokers},
         {"olt_id", "onusim-" + cfg.olt},
         {"topic_wait_s", topic_wait},
         {"consume_topics", kPloamDs + "," + kOmciDs + "," + kPacketDs + "," + kCommands}},
        error);
    if (!tr) {
        std::fprintf(stderr, "pai-onusim: %s\n", error.c_str());
        return 1;
    }
    std::signal(SIGINT, [](int) { g_stop = true; });
    std::signal(SIGTERM, [](int) { g_stop = true; });

    std::mutex mu;
    const std::size_t count = cfg.onus.size();
    vpai::OnuFleet fleet(std::move(cfg), Clock::now());
    Server server(fleet, mu, *tr);
    if (http != "off" && !server.listen(http)) {
        std::fprintf(stderr, "pai-onusim: cannot listen on %s\n", http.c_str());
        return 1;
    }
    std::fprintf(stderr, "pai-onusim: %s, %zu ONUs on %s, HTTP %s\n", fleet.olt().c_str(), count,
                 tr->describe().c_str(), http.c_str());

    std::vector<vpai::Message> in;
    Clock::time_point next = Clock::now();
    while (!g_stop) {
        const auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(next - Clock::now()).count();
        in.clear();
        tr->poll(static_cast<int>(std::clamp<long long>(wait, 0, 20)), in);
        std::vector<vpai::Message> out;
        {
            std::lock_guard lk(mu);
            const auto now = Clock::now();
            for (const auto& m : in) fleet.receive(m.topic, m.value, now);
            next = fleet.tick(now);
            out = fleet.drain();
        }
        for (const auto& m : out) tr->send(m.topic, m.key, m.value);
    }
    std::fprintf(stderr, "pai-onusim: stopping\n");
    return 0;
}
