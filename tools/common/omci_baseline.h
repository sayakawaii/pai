// Minimal G.988 baseline OMCI framing for PAI clients: 44-octet messages
// (TCI .. SDU length of the trailer); the driver adds and checks the MIC.
#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <vector>

namespace pai_tools::omci {

inline constexpr std::uint8_t kCreate = 0x04, kDelete = 0x06, kSet = 0x08, kGet = 0x09, kMibUpload = 0x0D,
                              kMibUploadNext = 0x0E, kMibReset = 0x0F;

struct Frame {
    std::uint16_t tci = 0;
    std::uint8_t op = 0;
    bool ak = false;
    std::uint16_t cls = 0;
    std::uint16_t instance = 0;
    std::array<std::uint8_t, 32> contents{};

    std::uint16_t u16(std::size_t at) const { return static_cast<std::uint16_t>(contents[at] << 8 | contents[at + 1]); }
};

inline std::vector<std::uint8_t> request(std::uint16_t tci, std::uint8_t op, std::uint16_t cls, std::uint16_t inst,
                                         std::initializer_list<std::uint8_t> contents = {}) {
    std::vector<std::uint8_t> f(44, 0);
    f[0] = static_cast<std::uint8_t>(tci >> 8);
    f[1] = static_cast<std::uint8_t>(tci);
    f[2] = static_cast<std::uint8_t>(0x40 | op);  // AR: a response is expected
    f[3] = 0x0A;
    f[4] = static_cast<std::uint8_t>(cls >> 8);
    f[5] = static_cast<std::uint8_t>(cls);
    f[6] = static_cast<std::uint8_t>(inst >> 8);
    f[7] = static_cast<std::uint8_t>(inst);
    std::size_t i = 8;
    for (auto b : contents) f[i++] = b;
    f[43] = 0x28;
    return f;
}

inline std::optional<Frame> parse(std::span<const std::uint8_t> f) {
    if (f.size() < 40 || f[3] != 0x0A) return std::nullopt;
    Frame r;
    r.tci = static_cast<std::uint16_t>(f[0] << 8 | f[1]);
    r.op = f[2] & 0x1F;
    r.ak = (f[2] & 0x20) != 0;
    r.cls = static_cast<std::uint16_t>(f[4] << 8 | f[5]);
    r.instance = static_cast<std::uint16_t>(f[6] << 8 | f[7]);
    for (std::size_t i = 0; i < 32; ++i) r.contents[i] = f[8 + i];
    return r;
}

}  // namespace pai_tools::omci
