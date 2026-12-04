// vpai - JSON wire codec compatible with the gopon simulator topics.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace vpai {

using json = nlohmann::json;
using Sn = std::array<std::uint8_t, 8>;

namespace topic {
inline const std::string kPloamDs = "ploam.downstream";
inline const std::string kPloamUs = "ploam.upstream";
inline const std::string kOmciDs = "omci.downstream";
inline const std::string kOmciUs = "omci.upstream";
inline const std::string kDbaSr = "dba.sr";
inline const std::string kDbaGrants = "dba.grants";
inline const std::string kCommands = "commands";
inline const std::string kPacketUs = "pkt.upstream";
inline const std::string kPacketDs = "pkt.downstream";
}  // namespace topic

// PLOAM message type IDs (G.984.3 / G.9807.1 / G.989.3).
namespace ds {
constexpr std::uint8_t kBurstProfile = 0x01;
constexpr std::uint8_t kAssignOnuId = 0x03;
constexpr std::uint8_t kRangingTime = 0x04;
constexpr std::uint8_t kDeactivateOnuId = 0x05;
constexpr std::uint8_t kDisableSerialNumber = 0x06;
constexpr std::uint8_t kRequestRegistration = 0x09;
constexpr std::uint8_t kAssignAllocId = 0x0A;
constexpr std::uint8_t kKeyControl = 0x0D;
constexpr std::uint8_t kTuningControl = 0x15;
constexpr std::uint8_t kPowerInquiry = 0x1B;
constexpr std::uint8_t kRebootOnu = 0x1D;
}  // namespace ds

// Tuning_Control operation codes (G.989.3).
namespace tuning {
constexpr std::uint8_t kRequest = 0x00;
constexpr std::uint8_t kCompleteD = 0x01;
}  // namespace tuning

namespace us {
constexpr std::uint8_t kSerialNumberOnu = 0x01;
constexpr std::uint8_t kRegistration = 0x02;
constexpr std::uint8_t kKeyReport = 0x05;
constexpr std::uint8_t kAcknowledge = 0x09;
constexpr std::uint8_t kPowerConsumptionReport = 0x1B;
}  // namespace us

constexpr std::uint16_t kBroadcastOnuId = 1023;
constexpr std::uint16_t kUnassignedOnuId = 0xFFFF;

struct PloamFrame {
    std::string direction;  // "ds" / "us"
    std::uint8_t pon = 0;
    std::uint16_t onu = 0;
    std::string olt;
    std::string tech;
    std::uint8_t msg_id = 0;
    std::string name;
    std::uint8_t seq = 0;
    std::string kind;   // payload_kind
    json data = json::object();  // payload_data
};

std::string encode_ploam(const PloamFrame& f);
std::optional<PloamFrame> decode_ploam(const std::string& text);

json sn_to_json(const Sn& sn);
std::optional<Sn> sn_from_json(const json& j);
std::string sn_to_string(const Sn& sn);
std::optional<Sn> sn_parse(const std::string& text);

// Minimal views of the other gopon envelopes.
struct Routing {
    std::string olt;
    std::uint8_t pon = 0;
    std::uint16_t onu = 0;
};
std::optional<Routing> routing_of(const json& j);

struct SrEntry {
    std::uint16_t alloc_id = 0;
    std::uint64_t bytes_pending = 0;
};

std::string ds_name(std::uint8_t msg_id);
std::string us_name(std::uint8_t msg_id);
std::string now_rfc3339();

}  // namespace vpai
