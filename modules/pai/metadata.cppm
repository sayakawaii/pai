// PAI northbound API - attribute values and metadata.
//
// Every standard attribute has a metadata row (value kind + flags). The core
// validates create/set/get requests against it before calling the driver, so
// drivers can rely on well-formed input.
// SPDX-License-Identifier: Apache-2.0
module;

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <pai/drv/pai_drv.h>

export module pai:metadata;

import :base;

export namespace pai {

using AttrId = std::uint32_t;
using StatId = std::uint32_t;

inline constexpr AttrId kCustomAttrStart = PAI_ATTR_CUSTOM_RANGE_START;

// Alternative order matches ValueKind.
using Value = std::variant<bool, std::uint8_t, std::uint16_t, std::uint32_t, std::uint64_t,
                           std::int32_t, ObjectId, SerialNumber, std::string,
                           std::vector<std::uint8_t>>;

enum class ValueKind : std::uint8_t {
    Bool, U8, U16, U32, U64, S32, Oid, Sn, Chardata, U8List,
};

enum AttrFlag : std::uint8_t {
    kMandatoryOnCreate = 1 << 0,
    kCreateOnly = 1 << 1,
    kCreateAndSet = 1 << 2,
    kReadOnly = 1 << 3,
};

struct AttrMeta {
    ObjectType object;
    AttrId id;
    std::string_view name;
    ValueKind kind;
    std::uint8_t flags;

    bool mandatory() const noexcept { return flags & kMandatoryOnCreate; }
    bool settable() const noexcept { return flags & kCreateAndSet; }
    bool creatable() const noexcept { return flags & (kCreateOnly | kCreateAndSet); }
    bool read_only() const noexcept { return flags & kReadOnly; }
};

struct StatMeta {
    ObjectType object;
    StatId id;
    std::string_view name;
};

const AttrMeta* find_attr(ObjectType type, AttrId id) noexcept;
const AttrMeta* find_attr(ObjectType type, std::string_view name) noexcept;
std::span<const AttrMeta> attrs_of(ObjectType type) noexcept;
std::span<const StatMeta> stats_of(ObjectType type) noexcept;
std::string_view to_string(ObjectType type) noexcept;

constexpr ValueKind kind_of(const Value& v) noexcept { return static_cast<ValueKind>(v.index()); }

// Converts to the C union. U8List values point into `v`, which must outlive the result.
pai_attribute_t to_c_attr(AttrId id, const Value& v);
// Builds an empty slot of the right kind for get_attribute().
pai_attribute_t empty_c_attr(AttrId id, ValueKind kind, std::vector<std::uint8_t>* list_buf);
Value from_c_attr(const pai_attribute_t& a, ValueKind kind);

std::string format_value(const Value& v);

}  // namespace pai
