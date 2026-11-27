#include <coroutine>
#include <expected>
#include <optional>
#include <variant>
#include <vector>
#include <cstdint>
#include <set>
#include <string>

#include <gtest/gtest.h>
#include <pai/drv/pai_drv.h>

import pai;

namespace {

using pai::ObjectType;

TEST(Metadata, LooksUpByIdAndName) {
    const auto* by_id = pai::find_attr(ObjectType::Onu, PAI_ONU_ATTR_SERIAL_NUMBER);
    const auto* by_name = pai::find_attr(ObjectType::Onu, "serial_number");
    ASSERT_NE(by_id, nullptr);
    EXPECT_EQ(by_id, by_name);
    EXPECT_TRUE(by_id->mandatory());
    EXPECT_FALSE(by_id->settable());
    EXPECT_EQ(by_id->kind, pai::ValueKind::Sn);
    EXPECT_EQ(pai::find_attr(ObjectType::Onu, "nope"), nullptr);
}

TEST(Metadata, TablesAreConsistent) {
    for (auto t : {ObjectType::Olt, ObjectType::PonPort, ObjectType::Onu, ObjectType::Tcont, ObjectType::GemPort,
                   ObjectType::DbaProfile, ObjectType::Transceiver}) {
        std::set<pai::AttrId> ids;
        std::set<std::string> names;
        for (const auto& m : pai::attrs_of(t)) {
            EXPECT_EQ(m.object, t);
            EXPECT_TRUE(ids.insert(m.id).second) << pai::to_string(t) << "." << m.name;
            EXPECT_TRUE(names.insert(std::string(m.name)).second) << m.name;
            EXPECT_LT(m.id, pai::kCustomAttrStart);
            // Read-only attributes cannot be mandatory on create or settable.
            if (m.read_only()) {
                EXPECT_FALSE(m.mandatory()) << m.name;
                EXPECT_FALSE(m.settable()) << m.name;
            }
        }
        EXPECT_FALSE(pai::attrs_of(t).empty()) << pai::to_string(t);
    }
}

TEST(Metadata, ValueConversionRoundTrips) {
    const pai::Value values[] = {
        pai::Value{true},
        pai::Value{std::uint16_t{1020}},
        pai::Value{std::uint64_t{1} << 40},
        pai::Value{pai::ObjectId{42}},
        pai::Value{*pai::SerialNumber::parse("SIMS00000001")},
        pai::Value{std::string("password")},
    };
    for (const auto& v : values) {
        const auto c = pai::to_c_attr(7, v);
        EXPECT_EQ(c.id, 7u);
        EXPECT_EQ(pai::from_c_attr(c, pai::kind_of(v)), v);
    }
}

TEST(Metadata, U8ListPointsIntoValue) {
    pai::Value v{std::vector<std::uint8_t>{1, 2, 3}};
    const auto c = pai::to_c_attr(1, v);
    EXPECT_EQ(c.value.u8list.count, 3u);
    EXPECT_EQ(pai::from_c_attr(c, pai::ValueKind::U8List), v);
}

TEST(Metadata, FormatsValues) {
    EXPECT_EQ(pai::format_value(pai::Value{std::uint32_t{5}}), "5");
    EXPECT_EQ(pai::format_value(pai::Value{*pai::SerialNumber::parse("SIMS00000001")}), "SIMS00000001");
}

}  // namespace
