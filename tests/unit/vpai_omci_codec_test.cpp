// vpai's G.988 baseline OMCI codec (drivers/vpai/omci_codec.h).
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "omci_codec.h"

using namespace vpai::omci;

namespace {

std::vector<std::uint8_t> frame(std::uint16_t tci, std::uint8_t mt, std::uint16_t cls, std::uint16_t inst,
                                std::vector<std::uint8_t> contents, std::size_t len = kWireLen) {
    std::vector<std::uint8_t> f(len, 0);
    f[0] = tci >> 8;
    f[1] = tci & 0xFF;
    f[2] = mt;
    f[3] = kBaselineDevice;
    f[4] = cls >> 8;
    f[5] = cls & 0xFF;
    f[6] = inst >> 8;
    f[7] = inst & 0xFF;
    std::copy(contents.begin(), contents.end(), f.begin() + kHeaderLen);
    return f;
}

TEST(VpaiOmciCodec, DecodesSetWithMaskOrderedValues) {
    // ONT-G (256): battery_backup (6) = 1, administrative_state (7) = 1.
    auto f = frame(0x8001, 0x40 | kSet, 256, 0, {0x06, 0x00, 0x01, 0x01});
    auto r = decode_request(f.data(), f.size());
    ASSERT_TRUE(r);
    EXPECT_EQ(r->tci, 0x8001);
    EXPECT_EQ(r->op, kSet);
    EXPECT_EQ(r->envelope["attr_mask"], 0x0600);
    EXPECT_EQ(r->envelope["attrs"]["battery_backup"], 1);
    EXPECT_EQ(r->envelope["attrs"]["administrative_state"], 1);
}

TEST(VpaiOmciCodec, DecodesOnu2gCurrentConnectivityMode) {
    // The first Set of a typical initial MIB download (G.988 9.1.2, attribute 12).
    auto f = frame(0x8016, 0x40 | kSet, 257, 0, {0x00, 0x10, 0x05});
    auto r = decode_request(f.data(), f.size());
    ASSERT_TRUE(r);
    EXPECT_EQ(r->envelope["attr_mask"], 0x0010);
    EXPECT_EQ(r->envelope["attrs"]["current_connectivity_mode"], 5);
}

TEST(VpaiOmciCodec, DecodesTableSetAsOneRow) {
    // Extended VLAN tagging operation (171): one 16-octet rule per Set.
    std::vector<std::uint8_t> c{0x04, 0x00};
    for (std::uint8_t i = 0; i < 16; ++i) c.push_back(i);
    auto f = frame(2, 0x40 | kSet, 171, 0x0101, c);
    auto r = decode_request(f.data(), f.size());
    ASSERT_TRUE(r);
    EXPECT_EQ(r->envelope["attrs"]["received_frame_vlan_tagging_operation_table"], "000102030405060708090a0b0c0d0e0f");
}

TEST(VpaiOmciCodec, DecodesDot1pMapperCreate) {
    // IEEE 802.1p mapper (130): TP pointer, eight interworking pointers,
    // unmarked frame option, default p-bit, TP type.
    std::vector<std::uint8_t> c{0xFF, 0xFF};
    for (int p = 0; p < 8; ++p) c.insert(c.end(), {0x00, static_cast<std::uint8_t>(p == 0 ? 0x01 : 0xFF)});
    c.insert(c.end(), {0x00, 0x00, 0x00});
    auto f = frame(3, 0x40 | kCreate, 130, 0x8001, c);
    auto r = decode_request(f.data(), f.size());
    ASSERT_TRUE(r);
    EXPECT_EQ(r->envelope["attrs"].size(), 12u);
    EXPECT_EQ(r->envelope["attrs"]["tp_pointer"], 0xFFFF);
    EXPECT_EQ(r->envelope["attrs"]["interwork_tp_pointer_for_p_bit_priority_0"], 1);
    EXPECT_EQ(r->envelope["attrs"]["interwork_tp_pointer_for_p_bit_priority_7"], 0xFF);
}

TEST(VpaiOmciCodec, DecodesCreateFromSetByCreateAttributes) {
    // T-CONT has no set-by-create attributes; GEM port network CTP (268) does.
    const MeDef* me = find_me(268);
    ASSERT_TRUE(me);
    std::vector<std::uint8_t> c;
    std::size_t expected = 0;
    for (const auto& a : me->attrs)
        if (a.flags & kSbc) {
            for (int i = 0; i < a.length; ++i) c.push_back(static_cast<std::uint8_t>(i == a.length - 1 ? a.index : 0));
            ++expected;
        }
    auto f = frame(1, 0x40 | kCreate, 268, 0x0400, c);
    auto r = decode_request(f.data(), f.size());
    ASSERT_TRUE(r);
    ASSERT_EQ(r->envelope["attrs"].size(), expected);
    for (const auto& a : me->attrs)
        if ((a.flags & kSbc) && a.kind == Kind::Uint) EXPECT_EQ(r->envelope["attrs"][a.name], a.index) << a.name;
}

TEST(VpaiOmciCodec, DecodesMulticastOperationsProfile) {
    // Multicast operations profile (309): eleven set-by-create attributes in
    // 26 octets, then a dynamic access control list row of 24 octets.
    std::vector<std::uint8_t> c{2, 0, 0, 0x00, 0x00, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0,
                                0, 0, 0, 125, 0, 0, 0, 100, 0x00, 0x00, 0x00};
    auto f = frame(4, 0x40 | kCreate, 309, 0x0201, c);
    auto r = decode_request(f.data(), f.size());
    ASSERT_TRUE(r);
    EXPECT_EQ(r->envelope["attrs"].size(), 11u);
    EXPECT_EQ(r->envelope["attrs"]["igmp_version"], 2);
    EXPECT_EQ(r->envelope["attrs"]["robustness"], 2);
    EXPECT_EQ(r->envelope["attrs"]["query_interval"], 125);
    EXPECT_EQ(r->envelope["attrs"]["query_max_response_time"], 100);
    EXPECT_EQ(r->envelope["attrs"]["downstream_igmp_and_multicast_tci"], "000000");

    std::vector<std::uint8_t> s{0x02, 0x00, 0x40, 0x00, 0x0F, 0xE5, 0x0F, 0xA0};
    s.resize(2 + 24, 0);
    f = frame(5, 0x40 | kSet, 309, 0x0201, s);
    r = decode_request(f.data(), f.size());
    ASSERT_TRUE(r);
    EXPECT_EQ(r->envelope["attrs"]["dynamic_access_control_list_table"],
              "40000fe50fa0" + std::string(36, '0'));
}

TEST(VpaiOmciCodec, CarriesEthernetFrameExtendedPm64) {
    // Create carries the 16-octet control block: parent PPTP Ethernet UNI 0x0101, upstream.
    auto f = frame(4, 0x40 | kCreate, 425, 0x0201,
                   {0x00, 0x00, 0x00, 0x0B, 0x01, 0x01, 0x00, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00});
    auto r = decode_request(f.data(), f.size());
    ASSERT_TRUE(r);
    EXPECT_EQ(r->envelope["attr_mask"], 0x4000);
    EXPECT_EQ(r->envelope["attrs"]["control_block"], "0000000b010100004000000100000000");

    // Three 64-bit counters fill 24 of the 25 octets of a Get response.
    json rsp = {{"tci", 5}, {"op", kGet}, {"class", 425}, {"instance", 0x0201}, {"attr_mask", 0x3800},
                {"attrs", {{"drop_events", 0}, {"octets", 0x123456789AULL}, {"frames", 0xFFFFFFFFFFFFFFFFULL}}}};
    auto g = encode_upstream(rsp);
    const auto* c = g.data() + kHeaderLen;
    EXPECT_EQ(c[0], kSuccess);
    EXPECT_EQ(c[1] << 8 | c[2], 0x3800);
    const std::vector<std::uint8_t> octets(c + 11, c + 19);
    EXPECT_EQ(octets, (std::vector<std::uint8_t>{0, 0, 0, 0x12, 0x34, 0x56, 0x78, 0x9A}));
    EXPECT_TRUE(std::all_of(c + 19, c + 27, [](std::uint8_t b) { return b == 0xFF; }));
}

TEST(VpaiOmciCodec, AcceptsTheThreeBaselineLengths) {
    for (std::size_t len : {kMessageLen, kWireLen, kWireLen + 4}) {
        auto f = frame(2, 0x40 | kMibReset, 2, 0, {}, len);
        EXPECT_TRUE(decode_request(f.data(), f.size())) << len;
    }
    auto f = frame(2, 0x40 | kMibReset, 2, 0, {}, 41);
    DecodeError e{};
    EXPECT_FALSE(decode_request(f.data(), f.size(), &e));
    EXPECT_EQ(e, DecodeError::Length);
    f = frame(2, 0x40 | kMibReset, 2, 0, {});
    f[3] = kExtendedDevice;
    EXPECT_FALSE(decode_request(f.data(), f.size(), &e));
    EXPECT_EQ(e, DecodeError::Device);
}

TEST(VpaiOmciCodec, EncodesGetResponse) {
    json rsp = {{"tci", 7},
                {"op", kGet},
                {"ak", true},
                {"class", 256},
                {"instance", 0},
                {"attr_mask", 0xC000},
                {"attrs", {{"vendor_id", "LOOP"}, {"version", "v1"}}}};
    auto f = encode_upstream(rsp);
    ASSERT_EQ(f.size(), kWireLen);
    EXPECT_EQ(f[2], 0x20 | kGet);
    const auto* c = f.data() + kHeaderLen;
    EXPECT_EQ(c[0], kSuccess);
    EXPECT_EQ(c[1] << 8 | c[2], 0xC000);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(c + 3), 4), "LOOP");
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(c + 7), 2), "v1");
    EXPECT_EQ(c[9], 0);  // version is NUL-padded to 14 octets
    EXPECT_EQ(f[kMessageLen + 3], 0x28);
}

TEST(VpaiOmciCodec, GetResponseDropsWhatDoesNotFit) {
    // vendor_id 4 + version 14 + serial 8 = 26 > 25 octets of a Get response.
    json rsp = {{"tci", 1}, {"op", kGet}, {"class", 256}, {"instance", 0}, {"attr_mask", 0xE000},
                {"attrs", {{"vendor_id", "LOOP"}, {"version", "v"}, {"serial_number", "4c4f4f5000000001"}}}};
    auto f = encode_upstream(rsp);
    const auto* c = f.data() + kHeaderLen;
    EXPECT_EQ(c[0], kAttributesFailed);
    EXPECT_EQ(c[1] << 8 | c[2], 0xC000);
    EXPECT_EQ(c[30] << 8 | c[31], 0x2000);
}

TEST(VpaiOmciCodec, UploadSplitsInstancesNotAttributes) {
    json inst = {{"class", 256},
                 {"instance", 0},
                 {"attrs",
                  {{"vendor_id", "LOOP"},
                   {"version", "x"},
                   {"serial_number", "4c4f4f5000000001"},
                   {"battery_backup", 0},
                   {"logical_onu_id", "id"}}}};
    auto chunks = upload_chunks(json::array({inst, {{"class", 2}, {"instance", 0}}}));
    ASSERT_EQ(chunks.size(), 3u);
    const auto mask = [](const Contents& c) { return c[4] << 8 | c[5]; };
    EXPECT_EQ(mask(chunks[0]), 0xE000);  // 26 octets exactly
    EXPECT_EQ(mask(chunks[1]), 0x0400 | 0x0040);  // battery_backup (1) + logical_onu_id (24)
    EXPECT_EQ(chunks[2][0] << 8 | chunks[2][1], 2);
    EXPECT_EQ(mask(chunks[2]), 0);
    EXPECT_EQ(chunks[0][6 + 18], 0x4c);  // serial number after vendor and version
}

TEST(VpaiOmciCodec, EncodesAutonomousAvc) {
    json avc = {{"op", kAvc}, {"class", 7}, {"instance", 1}, {"attrs", {{"is_active", 1}}}};
    auto f = encode_upstream(avc);
    EXPECT_EQ(f[0] << 8 | f[1], 0);
    EXPECT_EQ(f[2], kAvc);
    const auto* c = f.data() + kHeaderLen;
    EXPECT_EQ(c[0] << 8 | c[1], 0x2000);
    EXPECT_EQ(c[2], 1);
}

}  // namespace
