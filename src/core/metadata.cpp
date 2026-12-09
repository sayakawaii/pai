// SPDX-License-Identifier: Apache-2.0
module;

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <pai/drv/pai_drv.h>

module pai;

namespace pai {
namespace {

using enum ValueKind;
constexpr std::uint8_t MC = kMandatoryOnCreate;
constexpr std::uint8_t CO = kCreateOnly;
constexpr std::uint8_t CS = kCreateAndSet;
constexpr std::uint8_t RO = kReadOnly;

constexpr AttrMeta kAttrs[] = {
    {ObjectType::Olt, PAI_OLT_ATTR_VENDOR, "vendor", Chardata, RO},
    {ObjectType::Olt, PAI_OLT_ATTR_MODEL, "model", Chardata, RO},
    {ObjectType::Olt, PAI_OLT_ATTR_MAX_PON_PORTS, "max_pon_ports", U32, RO},
    {ObjectType::Olt, PAI_OLT_ATTR_OMCI_FORMAT, "omci_format", U32, RO},
    {ObjectType::Olt, PAI_OLT_ATTR_DRIVER_VERSION, "driver_version", Chardata, RO},
    {ObjectType::Olt, PAI_OLT_ATTR_WARM_BOOT, "warm_boot", Bool, RO},
    {ObjectType::Olt, PAI_OLT_ATTR_RECONCILING, "reconciling", Bool, RO},
    {ObjectType::Olt, PAI_OLT_ATTR_MULTICAST_GEM, "multicast_gem", Bool, RO},

    {ObjectType::PonPort, PAI_PON_PORT_ATTR_INDEX, "index", U32, MC | CO},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_TECH, "tech", U32, MC | CO},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_ADMIN_STATE, "admin_state", Bool, CS},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_OPER_STATUS, "oper_status", U32, RO},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_AUTH_MODE, "auth_mode", U32, CS},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_ENCRYPTION, "encryption", Bool, CS},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_KEY_ROTATE_SEC, "key_rotate_sec", U32, CS},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_KEEPALIVE_MS, "keepalive_ms", U32, CS},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_LOS_THRESHOLD, "los_threshold", U32, CS},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_ONU_COUNT, "onu_count", U32, RO},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_MIN_ONU_ID, "min_onu_id", U16, RO},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_MAX_ONU_ID, "max_onu_id", U16, RO},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_MIN_ALLOC_ID, "min_alloc_id", U16, RO},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_MAX_ALLOC_ID, "max_alloc_id", U16, RO},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_MIN_GEM_ID, "min_gem_id", U16, RO},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_MAX_GEM_ID, "max_gem_id", U16, RO},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_SF_THRESHOLD, "sf_threshold", U32, CS},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_SD_THRESHOLD, "sd_threshold", U32, CS},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_CHANNEL_GROUP, "channel_group", Oid, CO},
    {ObjectType::PonPort, PAI_PON_PORT_ATTR_CHANNEL_ID, "channel_id", U32, CO},

    {ObjectType::Onu, PAI_ONU_ATTR_PON_PORT, "pon_port", Oid, RO},
    {ObjectType::Onu, PAI_ONU_ATTR_SERIAL_NUMBER, "serial_number", Sn, MC | CO},
    {ObjectType::Onu, PAI_ONU_ATTR_ONU_ID, "onu_id", U16, MC | CO},
    {ObjectType::Onu, PAI_ONU_ATTR_PASSWORD, "password", Chardata, CS},
    {ObjectType::Onu, PAI_ONU_ATTR_ADMIN_STATE, "admin_state", Bool, CS},
    {ObjectType::Onu, PAI_ONU_ATTR_STATE, "state", U32, RO},
    {ObjectType::Onu, PAI_ONU_ATTR_EQD, "eqd", U32, RO},
    {ObjectType::Onu, PAI_ONU_ATTR_OMCC_GEM_ID, "omcc_gem_id", U16, RO},
    {ObjectType::Onu, PAI_ONU_ATTR_POWER_MW, "power_mw", U32, RO},
    {ObjectType::Onu, PAI_ONU_ATTR_LAST_FAIL, "last_fail", U32, RO},
    {ObjectType::Onu, PAI_ONU_ATTR_CHANNEL_TERMINATION, "channel_termination", Oid, CS},
    {ObjectType::Onu, PAI_ONU_ATTR_ACTIVE_CHANNEL_TERMINATION, "active_channel_termination", Oid, RO},
    {ObjectType::Onu, PAI_ONU_ATTR_DISABLED, "disabled", Bool, CS},

    {ObjectType::Tcont, PAI_TCONT_ATTR_ONU, "onu", Oid, RO},
    {ObjectType::Tcont, PAI_TCONT_ATTR_ALLOC_ID, "alloc_id", U16, MC | CO},
    {ObjectType::Tcont, PAI_TCONT_ATTR_DBA_PROFILE, "dba_profile", Oid, CS},
    {ObjectType::Tcont, PAI_TCONT_ATTR_STATE, "state", U32, RO},

    {ObjectType::GemPort, PAI_GEM_PORT_ATTR_TCONT, "tcont", Oid, RO},
    {ObjectType::GemPort, PAI_GEM_PORT_ATTR_GEM_ID, "gem_id", U16, MC | CO},
    {ObjectType::GemPort, PAI_GEM_PORT_ATTR_DIRECTION, "direction", U32, CO},
    {ObjectType::GemPort, PAI_GEM_PORT_ATTR_ENCRYPTED, "encrypted", Bool, CS},
    {ObjectType::GemPort, PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT, "sai_bridge_port", U64, CS},
    {ObjectType::GemPort, PAI_GEM_PORT_ATTR_INTERNAL_TAG, "internal_tag", U16, CS},

    {ObjectType::DbaProfile, PAI_DBA_PROFILE_ATTR_FIXED_BPS, "fixed_bps", U64, CS},
    {ObjectType::DbaProfile, PAI_DBA_PROFILE_ATTR_ASSURED_BPS, "assured_bps", U64, CS},
    {ObjectType::DbaProfile, PAI_DBA_PROFILE_ATTR_MAX_BPS, "max_bps", U64, MC | CS},
    {ObjectType::DbaProfile, PAI_DBA_PROFILE_ATTR_ADDITIONAL, "additional", U32, CS},

    {ObjectType::Transceiver, PAI_TRANSCEIVER_ATTR_PON_PORT, "pon_port", Oid, MC | CO},
    {ObjectType::Transceiver, PAI_TRANSCEIVER_ATTR_TEMPERATURE, "temperature", S32, RO},
    {ObjectType::Transceiver, PAI_TRANSCEIVER_ATTR_VOLTAGE, "voltage", U32, RO},
    {ObjectType::Transceiver, PAI_TRANSCEIVER_ATTR_TX_BIAS, "tx_bias", U32, RO},
    {ObjectType::Transceiver, PAI_TRANSCEIVER_ATTR_TX_POWER, "tx_power", S32, RO},

    {ObjectType::Flow, PAI_FLOW_ATTR_GEM_PORT, "gem_port", Oid, RO},
    {ObjectType::Flow, PAI_FLOW_ATTR_DIRECTION, "direction", U32, MC | CO},
    {ObjectType::Flow, PAI_FLOW_ATTR_MATCH_OUTER_VID, "match_outer_vid", U16, CO},
    {ObjectType::Flow, PAI_FLOW_ATTR_MATCH_INNER_VID, "match_inner_vid", U16, CO},
    {ObjectType::Flow, PAI_FLOW_ATTR_MATCH_OUTER_PCP, "match_outer_pcp", U8, CO},
    {ObjectType::Flow, PAI_FLOW_ATTR_MATCH_ETHERTYPE, "match_ethertype", U16, CO},
    {ObjectType::Flow, PAI_FLOW_ATTR_VLAN_ACTION, "vlan_action", U32, CO},
    {ObjectType::Flow, PAI_FLOW_ATTR_ACTION_VID, "action_vid", U16, CO},
    {ObjectType::Flow, PAI_FLOW_ATTR_ACTION_PCP, "action_pcp", U8, CO},
    {ObjectType::Flow, PAI_FLOW_ATTR_PRIORITY, "priority", U32, CO},
    {ObjectType::Flow, PAI_FLOW_ATTR_ADMIN_STATE, "admin_state", Bool, CS},

    {ObjectType::ProtectionGroup, PAI_PROTECTION_GROUP_ATTR_WORKING_PORT, "working_port", Oid, MC | CO},
    {ObjectType::ProtectionGroup, PAI_PROTECTION_GROUP_ATTR_PROTECT_PORT, "protect_port", Oid, MC | CO},
    {ObjectType::ProtectionGroup, PAI_PROTECTION_GROUP_ATTR_REVERTIVE, "revertive", Bool, CS},
    {ObjectType::ProtectionGroup, PAI_PROTECTION_GROUP_ATTR_WTR_SEC, "wtr_sec", U32, CS},
    {ObjectType::ProtectionGroup, PAI_PROTECTION_GROUP_ATTR_HOLD_OFF_MS, "hold_off_ms", U32, CS},
    {ObjectType::ProtectionGroup, PAI_PROTECTION_GROUP_ATTR_ACTIVE_PORT, "active_port", Oid, RO},
    {ObjectType::ProtectionGroup, PAI_PROTECTION_GROUP_ATTR_COMMAND, "command", U32, CS},
    {ObjectType::ProtectionGroup, PAI_PROTECTION_GROUP_ATTR_SWITCH_COUNT, "switch_count", U32, RO},

    {ObjectType::ChannelGroup, PAI_CHANNEL_GROUP_ATTR_PORT_COUNT, "port_count", U32, RO},
    {ObjectType::ChannelGroup, PAI_CHANNEL_GROUP_ATTR_ONU_COUNT, "onu_count", U32, RO},

    {ObjectType::Trap, PAI_TRAP_ATTR_SCOPE, "scope", Oid, RO},
    {ObjectType::Trap, PAI_TRAP_ATTR_PROTOCOL, "protocol", U32, MC | CO},
    {ObjectType::Trap, PAI_TRAP_ATTR_MATCH_OUTER_VID, "match_outer_vid", U16, CO},
    {ObjectType::Trap, PAI_TRAP_ATTR_MATCH_ETHERTYPE, "match_ethertype", U16, CO},
    {ObjectType::Trap, PAI_TRAP_ATTR_MATCH_IP_PROTOCOL, "match_ip_protocol", U8, CO},
    {ObjectType::Trap, PAI_TRAP_ATTR_MATCH_L4_PORT, "match_l4_port", U16, CO},
    {ObjectType::Trap, PAI_TRAP_ATTR_ACTION, "action", U32, CS},
    {ObjectType::Trap, PAI_TRAP_ATTR_RATE_PPS, "rate_pps", U32, CS},
    {ObjectType::Trap, PAI_TRAP_ATTR_ADMIN_STATE, "admin_state", Bool, CS},
};

constexpr StatMeta kStats[] = {
    {ObjectType::PonPort, PAI_PON_PORT_STAT_DS_PLOAM_TX, "ds_ploam_tx"},
    {ObjectType::PonPort, PAI_PON_PORT_STAT_US_PLOAM_RX, "us_ploam_rx"},
    {ObjectType::PonPort, PAI_PON_PORT_STAT_SN_RX, "sn_rx"},
    {ObjectType::PonPort, PAI_PON_PORT_STAT_OMCI_TX, "omci_tx"},
    {ObjectType::PonPort, PAI_PON_PORT_STAT_OMCI_RX, "omci_rx"},
    {ObjectType::PonPort, PAI_PON_PORT_STAT_DBA_CYCLES, "dba_cycles"},
    {ObjectType::PonPort, PAI_PON_PORT_STAT_US_BITS, "us_bits"},
    {ObjectType::PonPort, PAI_PON_PORT_STAT_US_FEC_CODEWORDS, "us_fec_codewords"},
    {ObjectType::PonPort, PAI_PON_PORT_STAT_US_FEC_CORRECTED_CODEWORDS, "us_fec_corrected_codewords"},
    {ObjectType::PonPort, PAI_PON_PORT_STAT_US_FEC_UNCORRECTABLE_CODEWORDS, "us_fec_uncorrectable_codewords"},
    {ObjectType::PonPort, PAI_PON_PORT_STAT_US_BIP_ERRORS, "us_bip_errors"},
    {ObjectType::PonPort, PAI_PON_PORT_STAT_US_HEC_ERRORS, "us_hec_errors"},
    {ObjectType::Onu, PAI_ONU_STAT_ACTIVATIONS, "activations"},
    {ObjectType::Onu, PAI_ONU_STAT_LOS_EVENTS, "los_events"},
    {ObjectType::Onu, PAI_ONU_STAT_OMCI_TX, "omci_tx"},
    {ObjectType::Onu, PAI_ONU_STAT_OMCI_RX, "omci_rx"},
    {ObjectType::Onu, PAI_ONU_STAT_PLOAM_RX, "ploam_rx"},
    {ObjectType::Onu, PAI_ONU_STAT_KEY_ROTATIONS, "key_rotations"},
    {ObjectType::Onu, PAI_ONU_STAT_US_BITS, "us_bits"},
    {ObjectType::Onu, PAI_ONU_STAT_FEC_CODEWORDS, "fec_codewords"},
    {ObjectType::Onu, PAI_ONU_STAT_FEC_CORRECTED_CODEWORDS, "fec_corrected_codewords"},
    {ObjectType::Onu, PAI_ONU_STAT_FEC_UNCORRECTABLE_CODEWORDS, "fec_uncorrectable_codewords"},
    {ObjectType::Onu, PAI_ONU_STAT_FEC_CORRECTED_SYMBOLS, "fec_corrected_symbols"},
    {ObjectType::Onu, PAI_ONU_STAT_BIP_ERRORS, "bip_errors"},
    {ObjectType::Onu, PAI_ONU_STAT_HEC_ERRORS, "hec_errors"},
    {ObjectType::Tcont, PAI_TCONT_STAT_GRANTED_BYTES, "granted_bytes"},
    {ObjectType::Tcont, PAI_TCONT_STAT_REPORTED_BYTES, "reported_bytes"},
    {ObjectType::GemPort, PAI_GEM_PORT_STAT_US_FRAMES, "us_frames"},
    {ObjectType::GemPort, PAI_GEM_PORT_STAT_US_BYTES, "us_bytes"},
    {ObjectType::GemPort, PAI_GEM_PORT_STAT_DS_FRAMES, "ds_frames"},
    {ObjectType::GemPort, PAI_GEM_PORT_STAT_DS_BYTES, "ds_bytes"},
    {ObjectType::GemPort, PAI_GEM_PORT_STAT_KEY_ERRORS, "key_errors"},
    {ObjectType::Trap, PAI_TRAP_STAT_PACKETS, "packets"},
    {ObjectType::Trap, PAI_TRAP_STAT_RATE_DROPS, "rate_drops"},
    {ObjectType::Trap, PAI_TRAP_STAT_DROPS, "drops"},
};

template <class Row>
std::span<const Row> rows_of(std::span<const Row> all, ObjectType type) {
    auto first = std::find_if(all.begin(), all.end(), [&](const Row& r) { return r.object == type; });
    auto last = std::find_if(first, all.end(), [&](const Row& r) { return r.object != type; });
    return {first, last};
}

}  // namespace

const AttrMeta* find_attr(ObjectType type, AttrId id) noexcept {
    for (const auto& m : attrs_of(type))
        if (m.id == id) return &m;
    return nullptr;
}

const AttrMeta* find_attr(ObjectType type, std::string_view name) noexcept {
    for (const auto& m : attrs_of(type))
        if (m.name == name) return &m;
    return nullptr;
}

std::span<const AttrMeta> attrs_of(ObjectType type) noexcept {
    return rows_of<AttrMeta>(kAttrs, type);
}

std::span<const StatMeta> stats_of(ObjectType type) noexcept {
    return rows_of<StatMeta>(kStats, type);
}

std::string_view to_string(ObjectType type) noexcept {
    switch (type) {
    case ObjectType::Null: return "null";
    case ObjectType::Olt: return "olt";
    case ObjectType::PonPort: return "pon_port";
    case ObjectType::Onu: return "onu";
    case ObjectType::Tcont: return "tcont";
    case ObjectType::GemPort: return "gem_port";
    case ObjectType::DbaProfile: return "dba_profile";
    case ObjectType::Transceiver: return "transceiver";
    case ObjectType::Flow: return "flow";
    case ObjectType::ProtectionGroup: return "protection_group";
    case ObjectType::ChannelGroup: return "channel_group";
    case ObjectType::Trap: return "trap";
    }
    return "unknown";
}

pai_attribute_t to_c_attr(AttrId id, const Value& v) {
    pai_attribute_t a{};
    a.id = id;
    auto& u = a.value;
    std::visit(
        [&]<class T>(const T& x) {
            if constexpr (std::is_same_v<T, bool>) u.booldata = x;
            else if constexpr (std::is_same_v<T, std::uint8_t>) u.u8 = x;
            else if constexpr (std::is_same_v<T, std::uint16_t>) u.u16 = x;
            else if constexpr (std::is_same_v<T, std::uint32_t>) u.u32 = x;
            else if constexpr (std::is_same_v<T, std::uint64_t>) u.u64 = x;
            else if constexpr (std::is_same_v<T, std::int32_t>) u.s32 = x;
            else if constexpr (std::is_same_v<T, ObjectId>) u.oid = x.raw;
            else if constexpr (std::is_same_v<T, SerialNumber>) u.sn = x.to_c();
            else if constexpr (std::is_same_v<T, std::string>) {
                const auto n = std::min(x.size(), std::size_t{PAI_CHARDATA_LEN - 1});
                std::memcpy(u.chardata, x.data(), n);
                u.chardata[n] = '\0';
            } else {
                u.u8list.count = static_cast<std::uint32_t>(x.size());
                u.u8list.list = const_cast<std::uint8_t*>(x.data());
            }
        },
        v);
    return a;
}

pai_attribute_t empty_c_attr(AttrId id, ValueKind kind, std::vector<std::uint8_t>* list_buf) {
    pai_attribute_t a{};
    a.id = id;
    if (kind == U8List && list_buf) {
        a.value.u8list.count = static_cast<std::uint32_t>(list_buf->size());
        a.value.u8list.list = list_buf->data();
    }
    return a;
}

Value from_c_attr(const pai_attribute_t& a, ValueKind kind) {
    const auto& u = a.value;
    switch (kind) {
    case Bool: return u.booldata;
    case U8: return u.u8;
    case U16: return u.u16;
    case U32: return u.u32;
    case U64: return u.u64;
    case S32: return u.s32;
    case Oid: return ObjectId{u.oid};
    case Sn: return SerialNumber::from_c(u.sn);
    case Chardata: return std::string(u.chardata, strnlen(u.chardata, PAI_CHARDATA_LEN));
    case U8List: return std::vector<std::uint8_t>(u.u8list.list, u.u8list.list + u.u8list.count);
    }
    return false;
}

std::string format_value(const Value& v) {
    return std::visit(
        []<class T>(const T& x) -> std::string {
            if constexpr (std::is_same_v<T, bool>) return x ? "true" : "false";
            else if constexpr (std::is_same_v<T, ObjectId>) return std::format("oid:0x{:x}", x.raw);
            else if constexpr (std::is_same_v<T, SerialNumber>) return x.to_string();
            else if constexpr (std::is_same_v<T, std::string>) return x;
            else if constexpr (std::is_same_v<T, std::vector<std::uint8_t>>)
                return std::format("[{} bytes]", x.size());
            else return std::format("{}", x);
        },
        v);
}

}  // namespace pai
