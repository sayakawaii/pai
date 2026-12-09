// vpai - simulated ONUs behind one OLT, speaking the JSON topics of
// docs/simulator.md. Used in process by the loopback transport and over
// Kafka by pai-onusim. Not thread-safe; callers serialise access.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "codec.h"
#include "transport.h"

namespace vpai {

struct FleetOnu {
    Sn sn{};
    std::uint8_t pon = 0;
    std::chrono::milliseconds start_after{0};
};

struct FleetConfig {
    std::string olt = "olt-1";
    std::vector<FleetOnu> onus;
    std::chrono::milliseconds sn_interval{100};
    std::chrono::milliseconds sr_interval{100};
    // Ethernet UNIs per ONU (PPTP Ethernet UNI, UNI-G, a circuit pack).
    int unis = 0;
    // T-CONTs, priority queues and traffic schedulers the ONU creates itself
    // (G.988 9.2.2, 9.11.1, 9.11.2), as management systems that Set rather
    // than create them expect.
    bool onu_created_qos = false;
    int tconts = 8;
    std::string version = "vpai-sim-1.0";
    std::string equipment_id = "vpai-sim";
    std::size_t frames_kept = 32;
};

class OnuFleet {
public:
    using Clock = std::chrono::steady_clock;

    OnuFleet(FleetConfig cfg, Clock::time_point now);

    const std::string& olt() const { return cfg_.olt; }

    // A message on a downstream topic or on the command topic.
    void receive(const std::string& topic, const std::string& value, Clock::time_point now);
    // Periodic behaviour (serial numbers, status reports); returns when to
    // call again.
    Clock::time_point tick(Clock::time_point now);
    // Upstream messages produced since the last call.
    std::vector<Message> drain();

    // Every ONU: serial number, PON, state, ONU-ID.
    json onus() const;
    // Frame counters and the last downstream frames of an ONU; null if unknown.
    json packets(const std::string& sn) const;
    // Sends a frame upstream from an ONU in O5, on `gem` or else the lowest
    // GEM port that carries upstream traffic. False if there is none.
    bool send_upstream(const std::string& sn, std::optional<std::uint16_t> gem, const std::string& hex);
    // A command-topic envelope of `kind` for an ONU, addressed by serial
    // number and, once it has one, PON and ONU-ID; null if unknown.
    json command(const std::string& sn, const std::string& kind) const;

private:
    using Key = std::pair<std::uint16_t, std::uint16_t>;  // (class, instance)
    struct Frame {
        std::uint16_t gem;
        std::string frame;
        std::string ts;
    };
    struct Onu {
        FleetOnu spec;
        int state = 1;  // O1..O7
        std::uint16_t onu_id = kUnassignedOnuId;
        bool powered = true;
        bool started = false;
        std::uint8_t seq = 0;
        Clock::time_point start_at{};
        Clock::time_point next_sn{};
        Clock::time_point reboot_at{};
        std::set<std::uint16_t> allocs;
        std::map<Key, json> mib;
        std::vector<Key> upload;
        std::size_t upload_cursor = 0;
        std::uint64_t up_frames = 0, down_frames = 0, down_bytes = 0;
        std::deque<Frame> last;
    };

    void mib_reset(Onu& u);
    void bump_mds(Onu& u);
    void downstream_seen(Onu& u, Clock::time_point now);
    void deactivate(Onu& u);
    Onu* by_sn(const Sn& sn);
    Onu* by_id(std::uint8_t pon, std::uint16_t id);
    const Onu* by_text(const std::string& sn) const;
    void emit(const std::string& topic, const json& j);
    void emit_ploam(Onu& u, std::uint8_t msg, std::uint16_t onu, const std::string& kind, json data);
    void ack(Onu& u, const PloamFrame& f);
    void on_ploam(const std::string& text, Clock::time_point now);
    void on_omci(const std::string& text, Clock::time_point now);
    void on_command(const std::string& text, Clock::time_point now);
    void on_packet(const std::string& text);
    void deliver(Onu& u, std::uint16_t gem, const std::string& frame);
    void upstream(Onu& u, std::uint16_t gem, const std::string& frame);
    static bool has_gem(const Onu& u, std::uint16_t gem);

    FleetConfig cfg_;
    std::vector<Onu> onus_;
    std::vector<Message> out_;
    Clock::time_point next_sr_{};
    std::uint64_t cycle_ = 0;
};

// Parses "PREFIX:COUNT:PONS[:FIRST]" or a list of "SN@PON" separated by commas.
std::optional<std::vector<FleetOnu>> parse_fleet(const std::string& text, std::chrono::milliseconds stagger);

}  // namespace vpai
