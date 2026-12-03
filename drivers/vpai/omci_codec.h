// G.988 baseline OMCI messages (Annex A) <-> the simulator's JSON envelope.
//
// A baseline message travels between application and driver as 44 octets:
// TCI, message type, device identifier, ME identifier, 32 octets of message
// contents, then CPCS-UU, CPI and SDU length (0x0028) of the trailer. The MIC
// is the driver's (added downstream, checked upstream). The driver also
// accepts 40 octets (no trailer) and 48 (MIC included, ignored).
#ifndef VPAI_OMCI_CODEC_H_
#define VPAI_OMCI_CODEC_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace vpai::omci {

using json = nlohmann::json;

enum class Kind : std::uint8_t { Uint, String, Bytes, Table };

inline constexpr std::uint8_t kR = 1, kW = 2, kSbc = 4;

struct AttrDef {
    std::uint8_t index;  // 1..16; bit (16 - index) of the attribute mask
    const char* name;    // name in the JSON envelope
    Kind kind;
    std::uint8_t length;  // octets on the wire; for tables one row (0: not settable)
    std::uint8_t flags;
};

struct MeDef {
    std::uint16_t cls;
    const char* name;
    std::vector<AttrDef> attrs;
    const AttrDef* attr(std::uint8_t index) const;
    const AttrDef* attr(const std::string& name) const;
};

const MeDef* find_me(std::uint16_t cls);

inline constexpr std::uint8_t kBaselineDevice = 0x0A;
inline constexpr std::uint8_t kExtendedDevice = 0x0B;
inline constexpr std::size_t kHeaderLen = 8;
inline constexpr std::size_t kContentsLen = 32;
inline constexpr std::size_t kMessageLen = kHeaderLen + kContentsLen;  // 40
inline constexpr std::size_t kWireLen = kMessageLen + 4;               // + CPCS-UU, CPI, length

enum Op : std::uint8_t {
    kCreate = 0x04,
    kDelete = 0x06,
    kSet = 0x08,
    kGet = 0x09,
    kMibUpload = 0x0D,
    kMibUploadNext = 0x0E,
    kMibReset = 0x0F,
    kAvc = 0x11,
    kReboot = 0x19,
};

enum Result : std::uint8_t {
    kSuccess = 0x00,
    kProcessingError = 0x01,
    kNotSupported = 0x02,
    kParameterError = 0x03,
    kUnknownEntity = 0x04,
    kUnknownInstance = 0x05,
    kAttributesFailed = 0x09,
};

using Contents = std::array<std::uint8_t, kContentsLen>;

struct Request {
    std::uint16_t tci = 0;
    std::uint8_t op = 0;
    std::uint16_t cls = 0;
    std::uint16_t instance = 0;
    std::uint16_t seq = 0;  // MIB upload next
    json envelope;          // without routing
};

enum class DecodeError { Length, Device, Format };

// Parses a downstream request. Unknown classes pass through with an empty
// attribute map so the ONU can answer "unknown entity".
std::optional<Request> decode_request(const std::uint8_t* data, std::size_t len, DecodeError* err = nullptr);

// Encodes an upstream message (a response, or an autonomous AVC) from the
// simulator's envelope.
std::vector<std::uint8_t> encode_upstream(const json& msg);

// One baseline MIB upload next response body per entry: an instance whose
// attributes exceed 26 octets is split, never an attribute.
std::vector<Contents> upload_chunks(const json& instances);

std::vector<std::uint8_t> response(std::uint16_t tci, std::uint8_t op, std::uint16_t cls, std::uint16_t instance,
                                   const Contents& contents);

}  // namespace vpai::omci

#endif  // VPAI_OMCI_CODEC_H_
