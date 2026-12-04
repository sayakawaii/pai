// PAI northbound API - basic vocabulary types.
// SPDX-License-Identifier: Apache-2.0
module;

#include <array>
#include <compare>
#include <cstdint>
#include <expected>
#include <format>
#include <string>
#include <string_view>

#include <pai/drv/pai_drv.h>

export module pai:base;

export namespace pai {

enum class Status : std::int32_t {
    Success = PAI_STATUS_SUCCESS,
    Failure = PAI_STATUS_FAILURE,
    NotSupported = PAI_STATUS_NOT_SUPPORTED,
    NoMemory = PAI_STATUS_NO_MEMORY,
    InvalidParameter = PAI_STATUS_INVALID_PARAMETER,
    InvalidObjectId = PAI_STATUS_INVALID_OBJECT_ID,
    InvalidAttribute = PAI_STATUS_INVALID_ATTRIBUTE,
    InvalidAttrValue = PAI_STATUS_INVALID_ATTR_VALUE,
    MandatoryAttrMissing = PAI_STATUS_MANDATORY_ATTR_MISSING,
    AttrNotSettable = PAI_STATUS_ATTR_NOT_SETTABLE,
    ItemAlreadyExists = PAI_STATUS_ITEM_ALREADY_EXISTS,
    ItemNotFound = PAI_STATUS_ITEM_NOT_FOUND,
    ObjectInUse = PAI_STATUS_OBJECT_IN_USE,
    TableFull = PAI_STATUS_TABLE_FULL,
    BufferOverflow = PAI_STATUS_BUFFER_OVERFLOW,
    Busy = PAI_STATUS_BUSY,
    Uninitialized = PAI_STATUS_UNINITIALIZED,
    Timeout = PAI_STATUS_TIMEOUT,
    VersionMismatch = PAI_STATUS_VERSION_MISMATCH,
};

constexpr std::string_view to_string(Status s) noexcept {
    switch (s) {
    case Status::Success: return "success";
    case Status::Failure: return "failure";
    case Status::NotSupported: return "not supported";
    case Status::NoMemory: return "no memory";
    case Status::InvalidParameter: return "invalid parameter";
    case Status::InvalidObjectId: return "invalid object id";
    case Status::InvalidAttribute: return "invalid attribute";
    case Status::InvalidAttrValue: return "invalid attribute value";
    case Status::MandatoryAttrMissing: return "mandatory attribute missing";
    case Status::AttrNotSettable: return "attribute not settable";
    case Status::ItemAlreadyExists: return "item already exists";
    case Status::ItemNotFound: return "item not found";
    case Status::ObjectInUse: return "object in use";
    case Status::TableFull: return "table full";
    case Status::BufferOverflow: return "buffer overflow";
    case Status::Busy: return "busy";
    case Status::Uninitialized: return "uninitialized";
    case Status::Timeout: return "timeout";
    case Status::VersionMismatch: return "version mismatch";
    }
    return "unknown status";
}

struct Error {
    Status status = Status::Failure;
    std::string message;

    std::string describe() const {
        return message.empty() ? std::string(to_string(status))
                               : std::format("{}: {}", to_string(status), message);
    }
};

template <class T>
using Expected = std::expected<T, Error>;

inline std::unexpected<Error> fail(Status s, std::string msg = {}) {
    return std::unexpected(Error{s, std::move(msg)});
}

inline Expected<void> check(pai_status_t rc, std::string_view what = {}) {
    if (rc == PAI_STATUS_SUCCESS) return {};
    return fail(static_cast<Status>(rc), std::string(what));
}

struct ObjectId {
    std::uint64_t raw = PAI_NULL_OBJECT_ID;

    constexpr bool is_null() const noexcept { return raw == PAI_NULL_OBJECT_ID; }
    constexpr explicit operator bool() const noexcept { return !is_null(); }
    constexpr auto operator<=>(const ObjectId&) const = default;
};

enum class ObjectType : std::uint32_t {
    Null = PAI_OBJECT_TYPE_NULL,
    Olt = PAI_OBJECT_TYPE_OLT,
    PonPort = PAI_OBJECT_TYPE_PON_PORT,
    Onu = PAI_OBJECT_TYPE_ONU,
    Tcont = PAI_OBJECT_TYPE_TCONT,
    GemPort = PAI_OBJECT_TYPE_GEM_PORT,
    DbaProfile = PAI_OBJECT_TYPE_DBA_PROFILE,
    Transceiver = PAI_OBJECT_TYPE_TRANSCEIVER,
    Flow = PAI_OBJECT_TYPE_FLOW,
    ProtectionGroup = PAI_OBJECT_TYPE_PROTECTION_GROUP,
    ChannelGroup = PAI_OBJECT_TYPE_CHANNEL_GROUP,
    Trap = PAI_OBJECT_TYPE_TRAP,
};

enum class Tech : std::uint32_t {
    Gpon = PAI_PON_TECH_GPON,
    XgPon = PAI_PON_TECH_XGPON,
    XgsPon = PAI_PON_TECH_XGSPON,
    NgPon2 = PAI_PON_TECH_NGPON2,
    Pon50G = PAI_PON_TECH_50GPON,
};

enum class OnuState : std::uint32_t {
    Unknown = PAI_ONU_STATE_UNKNOWN,
    O1 = PAI_ONU_STATE_O1,
    O2 = PAI_ONU_STATE_O2,
    O3 = PAI_ONU_STATE_O3,
    O4 = PAI_ONU_STATE_O4,
    O5 = PAI_ONU_STATE_O5,
    O6 = PAI_ONU_STATE_O6,
    O7 = PAI_ONU_STATE_O7,
    O8 = PAI_ONU_STATE_O8,
    O9 = PAI_ONU_STATE_O9,
};

constexpr std::string_view to_string(OnuState s) noexcept {
    switch (s) {
    case OnuState::O1: return "O1-Initial";
    case OnuState::O2: return "O2-Standby";
    case OnuState::O3: return "O3-SerialNumber";
    case OnuState::O4: return "O4-Ranging";
    case OnuState::O5: return "O5-Operation";
    case OnuState::O6: return "O6-IntermittentLODS";
    case OnuState::O7: return "O7-EmergencyStop";
    case OnuState::O8: return "O8-DsTuning";
    case OnuState::O9: return "O9-UsTuning";
    case OnuState::Unknown: break;
    }
    return "unknown";
}

enum class OperStatus : std::uint32_t {
    Unknown = PAI_OPER_STATUS_UNKNOWN,
    Up = PAI_OPER_STATUS_UP,
    Down = PAI_OPER_STATUS_DOWN,
};

enum class AuthMode : std::uint32_t {
    SerialNumber = PAI_AUTH_MODE_SERIAL_NUMBER,
    Password = PAI_AUTH_MODE_PASSWORD,
};

enum class DbaAdditional : std::uint32_t {
    None = PAI_DBA_ADDITIONAL_NONE,
    NonAssured = PAI_DBA_ADDITIONAL_NON_ASSURED,
    BestEffort = PAI_DBA_ADDITIONAL_BEST_EFFORT,
};

enum class GemDirection : std::uint32_t {
    Bidirectional = PAI_GEM_DIRECTION_BIDIRECTIONAL,
    Downstream = PAI_GEM_DIRECTION_DOWNSTREAM,
};

enum class FlowDirection : std::uint32_t {
    Upstream = PAI_FLOW_DIRECTION_UPSTREAM,
    Downstream = PAI_FLOW_DIRECTION_DOWNSTREAM,
};

enum class VlanAction : std::uint32_t {
    None = PAI_FLOW_VLAN_ACTION_NONE,
    Push = PAI_FLOW_VLAN_ACTION_PUSH,
    Pop = PAI_FLOW_VLAN_ACTION_POP,
    Translate = PAI_FLOW_VLAN_ACTION_TRANSLATE,
};

enum class TrapProtocol : std::uint32_t {
    Eapol = PAI_TRAP_PROTOCOL_EAPOL,
    Dhcpv4 = PAI_TRAP_PROTOCOL_DHCPV4,
    Dhcpv6 = PAI_TRAP_PROTOCOL_DHCPV6,
    Igmp = PAI_TRAP_PROTOCOL_IGMP,
    Mld = PAI_TRAP_PROTOCOL_MLD,
    PppoeDiscovery = PAI_TRAP_PROTOCOL_PPPOE_DISCOVERY,
    Arp = PAI_TRAP_PROTOCOL_ARP,
    Nd = PAI_TRAP_PROTOCOL_ND,
    Cfm = PAI_TRAP_PROTOCOL_CFM,
    Custom = PAI_TRAP_PROTOCOL_CUSTOM,
};

enum class TrapAction : std::uint32_t {
    Trap = PAI_TRAP_ACTION_TRAP,
    Copy = PAI_TRAP_ACTION_COPY,
    Drop = PAI_TRAP_ACTION_DROP,
};

inline constexpr std::uint16_t kVlanAny = PAI_VLAN_ANY;
inline constexpr std::uint16_t kVlanUntagged = PAI_VLAN_UNTAGGED;
inline constexpr std::uint8_t kPcpAny = PAI_PCP_ANY;

enum class TcontState : std::uint32_t {
    Pending = PAI_TCONT_STATE_PENDING,
    Assigned = PAI_TCONT_STATE_ASSIGNED,
};

enum class OmciFormat : std::uint32_t {
    G988Binary = PAI_OMCI_FORMAT_G988_BINARY,
    Json = PAI_OMCI_FORMAT_JSON,
};

enum class OnuAlarm : std::uint32_t {
    Los = PAI_ONU_ALARM_LOS,
    DyingGasp = PAI_ONU_ALARM_DYING_GASP,
    Rogue = PAI_ONU_ALARM_ROGUE,
    StartupFailure = PAI_ONU_ALARM_SUF,
    DeactivationFailure = PAI_ONU_ALARM_DF,
    AuthFailure = PAI_ONU_ALARM_AUTH_FAIL,
    SignalDegrade = PAI_ONU_ALARM_SD,
    SignalFail = PAI_ONU_ALARM_SF,
};

constexpr std::string_view to_string(OnuAlarm a) noexcept {
    switch (a) {
    case OnuAlarm::Los: return "LOS";
    case OnuAlarm::DyingGasp: return "DyingGasp";
    case OnuAlarm::Rogue: return "Rogue";
    case OnuAlarm::StartupFailure: return "SUF";
    case OnuAlarm::DeactivationFailure: return "DF";
    case OnuAlarm::AuthFailure: return "AuthFailure";
    case OnuAlarm::SignalDegrade: return "SD";
    case OnuAlarm::SignalFail: return "SF";
    }
    return "unknown";
}

enum class ActivationFailure : std::uint32_t {
    None = PAI_ACTIVATION_FAIL_NONE,
    Timeout = PAI_ACTIVATION_FAIL_TIMEOUT,
    Auth = PAI_ACTIVATION_FAIL_AUTH,
    AdminDown = PAI_ACTIVATION_FAIL_ADMIN_DOWN,
    IdConflict = PAI_ACTIVATION_FAIL_ID_CONFLICT,
};

// 8-byte ONU serial number: 4 ASCII vendor characters + 4-byte VSSN.
struct SerialNumber {
    std::array<std::uint8_t, 8> bytes{};

    constexpr auto operator<=>(const SerialNumber&) const = default;

    // Accepts "ALCL1234ABCD" (vendor + 8 hex digits) or 16 hex digits.
    static Expected<SerialNumber> parse(std::string_view text);
    std::string to_string() const;

    pai_serial_number_t to_c() const noexcept {
        pai_serial_number_t c{};
        for (int i = 0; i < 4; ++i) {
            c.vendor_id[i] = bytes[i];
            c.vssn[i] = bytes[i + 4];
        }
        return c;
    }
    static SerialNumber from_c(const pai_serial_number_t& c) noexcept {
        SerialNumber s;
        for (int i = 0; i < 4; ++i) {
            s.bytes[i] = c.vendor_id[i];
            s.bytes[i + 4] = c.vssn[i];
        }
        return s;
    }
};

}  // namespace pai

namespace pai::detail {
constexpr int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
}  // namespace pai::detail

export namespace pai {

inline Expected<SerialNumber> SerialNumber::parse(std::string_view text) {
    SerialNumber sn;
    auto hex_into = [&](std::string_view hex, std::size_t offset) -> bool {
        for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
            const int hi = detail::hex_value(hex[i]);
            const int lo = detail::hex_value(hex[i + 1]);
            if (hi < 0 || lo < 0) return false;
            sn.bytes[offset + i / 2] = static_cast<std::uint8_t>(hi << 4 | lo);
        }
        return true;
    };
    if (text.size() == 12) {
        for (std::size_t i = 0; i < 4; ++i) sn.bytes[i] = static_cast<std::uint8_t>(text[i]);
        if (hex_into(text.substr(4), 4)) return sn;
    } else if (text.size() == 16 && hex_into(text, 0)) {
        return sn;
    }
    return fail(Status::InvalidParameter,
                std::format("serial number '{}' must be VVVV+8 hex or 16 hex digits", text));
}

inline std::string SerialNumber::to_string() const {
    std::string out;
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>(bytes[i]));
    for (int i = 4; i < 8; ++i) out += std::format("{:02X}", bytes[i]);
    return out;
}

}  // namespace pai
