#include <coroutine>
#include <expected>
#include <optional>
#include <string>
#include <variant>
#include <vector>
#include <cstdint>
#include <gtest/gtest.h>
#include <pai/drv/pai_drv.h>

import pai;

namespace {

TEST(SerialNumber, ParsesVendorPlusHex) {
    auto sn = pai::SerialNumber::parse("ABCD0000002A");
    ASSERT_TRUE(sn);
    EXPECT_EQ(sn->bytes[0], 'A');
    EXPECT_EQ(sn->bytes[3], 'D');
    EXPECT_EQ(sn->bytes[7], 0x2A);
    EXPECT_EQ(sn->to_string(), "ABCD0000002A");
}

TEST(SerialNumber, ParsesSixteenHexDigits) {
    auto sn = pai::SerialNumber::parse("414243440000002A");
    ASSERT_TRUE(sn);
    EXPECT_EQ(sn->to_string(), "ABCD0000002A");
}

TEST(SerialNumber, RejectsMalformed) {
    EXPECT_FALSE(pai::SerialNumber::parse("ABCD"));
    EXPECT_FALSE(pai::SerialNumber::parse("ABCD0000002G"));
    auto bad = pai::SerialNumber::parse("short");
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().status, pai::Status::InvalidParameter);
}

TEST(SerialNumber, RoundTripsThroughC) {
    auto sn = *pai::SerialNumber::parse("SIMS00000400");
    EXPECT_EQ(pai::SerialNumber::from_c(sn.to_c()), sn);
}

TEST(Status, MapsCodes) {
    EXPECT_TRUE(pai::check(PAI_STATUS_SUCCESS, "x"));
    auto e = pai::check(PAI_STATUS_ITEM_NOT_FOUND, "lookup");
    ASSERT_FALSE(e);
    EXPECT_EQ(e.error().status, pai::Status::ItemNotFound);
    EXPECT_NE(e.error().describe().find("lookup"), std::string::npos);
}

TEST(ObjectId, NullAndOrdering) {
    EXPECT_TRUE(pai::ObjectId{}.is_null());
    EXPECT_LT(pai::ObjectId{1}, pai::ObjectId{2});
}

}  // namespace
