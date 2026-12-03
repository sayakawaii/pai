// SPDX-License-Identifier: Apache-2.0
#include "codec.h"

#include <chrono>
#include <cstdio>
#include <ctime>

namespace vpai {

std::string encode_ploam(const PloamFrame& f) {
    json j = {
        {"direction", f.direction}, {"pon", f.pon},       {"onu", f.onu},         {"olt", f.olt},
        {"tech", f.tech},           {"msg_id", f.msg_id}, {"seq_num", f.seq},
    };
    if (!f.name.empty()) j["name"] = f.name;
    if (!f.kind.empty()) {
        j["payload_kind"] = f.kind;
        j["payload_data"] = f.data;
    }
    return j.dump();
}

std::optional<PloamFrame> decode_ploam(const std::string& text) {
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return std::nullopt;
    PloamFrame f;
    try {
        f.direction = j.value("direction", "");
        f.pon = j.value("pon", 0);
        f.onu = j.value("onu", 0);
        f.olt = j.value("olt", "");
        f.tech = j.value("tech", "");
        f.msg_id = j.value("msg_id", 0);
        f.name = j.value("name", "");
        f.seq = j.value("seq_num", 0);
        f.kind = j.value("payload_kind", "");
        if (auto it = j.find("payload_data"); it != j.end() && it->is_object()) f.data = *it;
    } catch (const json::exception&) {
        return std::nullopt;
    }
    return f;
}

// Go encodes fixed-size byte arrays ([8]byte) as JSON arrays of numbers.
json sn_to_json(const Sn& sn) {
    json a = json::array();
    for (auto b : sn) a.push_back(b);
    return a;
}

std::optional<Sn> sn_from_json(const json& j) {
    if (!j.is_array() || j.size() != 8) return std::nullopt;
    Sn sn{};
    for (std::size_t i = 0; i < 8; ++i) {
        if (!j[i].is_number_unsigned() && !j[i].is_number_integer()) return std::nullopt;
        sn[i] = static_cast<std::uint8_t>(j[i].get<int>());
    }
    return sn;
}

std::string sn_to_string(const Sn& sn) {
    char buf[13];
    std::snprintf(buf, sizeof buf, "%c%c%c%c%02X%02X%02X%02X", sn[0], sn[1], sn[2], sn[3], sn[4], sn[5],
                  sn[6], sn[7]);
    std::string s(buf);
    for (int i = 0; i < 4; ++i)
        if (s[i] >= 'a' && s[i] <= 'z') s[i] = static_cast<char>(s[i] - 'a' + 'A');
    return s;
}

std::optional<Sn> sn_parse(const std::string& text) {
    if (text.size() != 12) return std::nullopt;
    Sn sn{};
    for (int i = 0; i < 4; ++i) sn[i] = static_cast<std::uint8_t>(text[i]);
    for (int i = 0; i < 4; ++i) {
        unsigned v = 0;
        if (std::sscanf(text.c_str() + 4 + 2 * i, "%2x", &v) != 1) return std::nullopt;
        sn[4 + i] = static_cast<std::uint8_t>(v);
    }
    return sn;
}

std::optional<Routing> routing_of(const json& j) {
    if (!j.is_object()) return std::nullopt;
    try {
        return Routing{j.value("olt", ""), j.value<std::uint8_t>("pon", 0), j.value<std::uint16_t>("onu", 0)};
    } catch (const json::exception&) {
        return std::nullopt;
    }
}

std::string ds_name(std::uint8_t id) {
    switch (id) {
    case ds::kBurstProfile: return "Burst_Profile";
    case ds::kAssignOnuId: return "Assign_ONU_ID";
    case ds::kRangingTime: return "Ranging_Time";
    case ds::kDeactivateOnuId: return "Deactivate_ONU_ID";
    case ds::kDisableSerialNumber: return "Disable_Serial_Number";
    case ds::kRequestRegistration: return "Request_Registration";
    case ds::kAssignAllocId: return "Assign_Alloc_ID";
    case ds::kKeyControl: return "Key_Control";
    case ds::kTuningControl: return "Tuning_Control";
    case ds::kPowerInquiry: return "Power_Consumption_Inquiry";
    case ds::kRebootOnu: return "Reboot_ONU";
    }
    return "Unknown_DS";
}

std::string us_name(std::uint8_t id) {
    switch (id) {
    case us::kSerialNumberOnu: return "Serial_Number_ONU";
    case us::kRegistration: return "Registration";
    case us::kKeyReport: return "Key_Report";
    case us::kAcknowledge: return "Acknowledge";
    case us::kPowerConsumptionReport: return "Power_Consumption_Report";
    }
    return "Unknown_US";
}

std::string now_rfc3339() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto t = system_clock::to_time_t(now);
    const auto us = duration_cast<microseconds>(now.time_since_epoch()).count() % 1000000;
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[40];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d.%06lldZ", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, static_cast<long long>(us));
    return buf;
}

}  // namespace vpai
