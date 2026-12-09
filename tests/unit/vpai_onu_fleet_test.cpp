// Simulated ONUs shared by the vpai loopback and pai-onusim.
#include <gtest/gtest.h>

#include "omci_codec.h"
#include "onu_fleet.h"

namespace {

using namespace vpai;
using std::chrono::milliseconds;

class Fleet : public ::testing::Test {
protected:
    using Clock = OnuFleet::Clock;
    Clock::time_point now = Clock::now();

    static FleetConfig config(int unis, bool qos) {
        FleetConfig c;
        c.olt = "olt-t";
        c.onus = *parse_fleet("TEST:2:1", milliseconds(0));
        c.unis = unis;
        c.onu_created_qos = qos;
        return c;
    }

    void ploam(OnuFleet& f, std::uint8_t msg, std::uint16_t onu, json data) {
        PloamFrame p;
        p.direction = "ds";
        p.olt = f.olt();
        p.onu = onu;
        p.msg_id = msg;
        p.kind = ds_name(msg);
        p.data = std::move(data);
        f.receive(topic::kPloamDs, encode_ploam(p), now);
    }

    std::vector<Message> of(std::vector<Message> all, const std::string& t) {
        std::vector<Message> out;
        for (auto& m : all)
            if (m.topic == t) out.push_back(std::move(m));
        return out;
    }

    // Burst profile, serial number, ONU-ID and ranging time: O5.
    void activate(OnuFleet& f, const Sn& sn, std::uint16_t id) {
        ploam(f, ds::kBurstProfile, kBroadcastOnuId, json::object());
        f.tick(now);
        ploam(f, ds::kAssignOnuId, kBroadcastOnuId, {{"sn", sn_to_json(sn)}, {"assigned_onu", id}});
        ploam(f, ds::kRangingTime, id, json::object());
        f.drain();
    }

    json omci(OnuFleet& f, std::uint16_t onu, json req) {
        req["olt"] = f.olt();
        req["pon"] = 0;
        req["onu"] = onu;
        f.receive(topic::kOmciDs, req.dump(), now);
        auto out = of(f.drain(), topic::kOmciUs);
        EXPECT_EQ(out.size(), 1u);
        return out.empty() ? json() : json::parse(out[0].value);
    }

    std::map<std::pair<int, int>, json> upload(OnuFleet& f, std::uint16_t onu) {
        const auto n = omci(f, onu, {{"op", omci::kMibUpload}, {"class", 2}, {"instance", 0}})["extra"]["upload_count"]
                           .get<int>();
        std::map<std::pair<int, int>, json> mib;
        for (int i = 0; i < n; ++i) {
            auto r = omci(f, onu, {{"op", omci::kMibUploadNext}, {"class", 2}, {"instance", 0}});
            mib[{r["class"].get<int>(), r["instance"].get<int>()}] = r["attrs"];
        }
        return mib;
    }

    Sn sn(int i) { return *sn_parse("TEST0000000" + std::to_string(i)); }
};

TEST_F(Fleet, ActivatesAndKeysUpstreamWithTheOlt) {
    OnuFleet f(config(0, false), now);
    ploam(f, ds::kBurstProfile, kBroadcastOnuId, json::object());
    f.tick(now);
    auto sns = of(f.drain(), topic::kPloamUs);
    ASSERT_EQ(sns.size(), 2u);
    EXPECT_EQ(sns[0].key, "olt-t");
    ploam(f, ds::kAssignOnuId, kBroadcastOnuId, {{"sn", sn_to_json(sn(1))}, {"assigned_onu", 7}});
    ploam(f, ds::kRangingTime, 7, json::object());
    auto acks = of(f.drain(), topic::kPloamUs);
    ASSERT_EQ(acks.size(), 2u);
    EXPECT_EQ(decode_ploam(acks[1].value)->msg_id, us::kAcknowledge);
    EXPECT_EQ(f.onus()[0]["state"], "O5");
    EXPECT_EQ(f.onus()[0]["onu_id"], 7);
    EXPECT_EQ(f.onus()[1]["state"], "O2");
}

TEST_F(Fleet, MinimalMibWithoutUnis) {
    OnuFleet f(config(0, false), now);
    activate(f, sn(1), 1);
    const auto mib = upload(f, 1);
    EXPECT_EQ(mib.size(), 6u);
    EXPECT_EQ(mib.at({256, 0})["vendor_id"], "TEST");
    EXPECT_EQ(mib.at({256, 0})["traffic_management_option"], 1);
    EXPECT_TRUE(mib.count({263, 0x8001}));
}

// The ME set and pointers an ONU-created QoS model is matched on: T-CONTs,
// a traffic scheduler per T-CONT, upstream queues keyed by T-CONT, and
// downstream queues keyed by slot and UNI.
TEST_F(Fleet, OnuCreatedQosMib) {
    auto cfg = config(2, true);
    cfg.tconts = 4;
    OnuFleet f(cfg, now);
    activate(f, sn(1), 1);
    const auto mib = upload(f, 1);
    EXPECT_EQ(mib.at({256, 0})["traffic_management_option"], 2);
    EXPECT_EQ(mib.at({257, 0})["qos_configuration_flexibility"], 0x3F);
    EXPECT_EQ(mib.at({257, 0})["total_priority_queue_number"], 8 * (4 + 2));
    EXPECT_EQ(mib.at({263, 0x8001})["total_tcont_number"], 4);
    EXPECT_EQ(mib.at({6, 0x0101})["number_of_ports"], 2);
    EXPECT_TRUE(mib.count({11, 0x0102}));
    EXPECT_TRUE(mib.count({264, 0x0102}));
    EXPECT_EQ(mib.at({262, 0x8004})["alloc_id"], 0xFFFF);
    EXPECT_EQ(mib.at({278, 0x8003})["tcont_pointer"], 0x8004);
    EXPECT_EQ(mib.at({277, 0x8000 + 3 * 8 + 5})["related_port"], (0x8004u << 16) | 5);
    EXPECT_EQ(mib.at({277, 1 + 8 + 2})["related_port"], 0x01020002u);
    int queues = 0;
    for (const auto& [k, _] : mib) queues += k.first == 277;
    EXPECT_EQ(queues, 8 * (4 + 2));
}

TEST_F(Fleet, MibDataSyncCountsChanges) {
    OnuFleet f(config(1, false), now);
    activate(f, sn(1), 1);
    auto mds = [&] {
        return omci(f, 1, {{"op", omci::kGet}, {"class", 2}, {"instance", 0}, {"attr_mask", 0x8000}})["attrs"]
                   ["mib_data_sync"]
                       .get<int>();
    };
    EXPECT_EQ(mds(), 0);
    auto r = omci(f, 1, {{"op", omci::kCreate}, {"class", 45}, {"instance", 1}, {"attrs", json::object()}});
    EXPECT_FALSE(r.contains("result"));
    EXPECT_EQ(mds(), 1);
    r = omci(f, 1, {{"op", omci::kCreate}, {"class", 45}, {"instance", 1}, {"attrs", json::object()}});
    EXPECT_EQ(r["result"], 7);
    EXPECT_EQ(mds(), 1);
    omci(f, 1, {{"op", omci::kSet}, {"class", 2}, {"instance", 0}, {"attrs", {{"mib_data_sync", 255}}}});
    omci(f, 1, {{"op", omci::kDelete}, {"class", 45}, {"instance", 1}});
    EXPECT_EQ(mds(), 1);
    r = omci(f, 1, {{"op", omci::kSet}, {"class", 256}, {"instance", 0}, {"attrs", {{"version", "x"}}}});
    EXPECT_EQ(r["result"], omci::kAttributesFailed);
    omci(f, 1, {{"op", omci::kMibReset}, {"class", 2}, {"instance", 0}});
    EXPECT_EQ(mds(), 0);
}

TEST_F(Fleet, OmciRebootDropsTheOnuAfterTheResponse) {
    OnuFleet f(config(0, false), now);
    activate(f, sn(1), 1);
    auto r = omci(f, 1, {{"op", omci::kReboot}, {"class", 256}, {"instance", 0}});
    EXPECT_TRUE(r["ak"].get<bool>());
    EXPECT_EQ(f.onus()[0]["state"], "O5");
    now += milliseconds(300);
    f.tick(now);
    EXPECT_EQ(f.onus()[0]["state"], "O2");
}

TEST_F(Fleet, FramesBothWays) {
    OnuFleet f(config(1, false), now);
    activate(f, sn(1), 1);
    activate(f, sn(2), 2);
    EXPECT_FALSE(f.send_upstream("TEST00000001", std::nullopt, "aa"));
    omci(f, 1, {{"op", omci::kCreate}, {"class", 268}, {"instance", 1}, {"attrs", {{"port_id_value", 1100}, {"direction", 3}}}});
    omci(f, 1, {{"op", omci::kCreate}, {"class", 268}, {"instance", 2}, {"attrs", {{"port_id_value", 4069}, {"direction", 2}}}});
    ASSERT_TRUE(f.send_upstream("TEST00000001", std::nullopt, "aabb"));
    auto up = of(f.drain(), topic::kPacketUs);
    ASSERT_EQ(up.size(), 1u);
    EXPECT_EQ(json::parse(up[0].value)["gem"], 1100);

    auto down = [&](int onu, int gem, bool mc) {
        json p = {{"olt", "olt-t"}, {"pon", 0}, {"onu", onu}, {"gem", gem}, {"frame", "01005e010101"}};
        if (mc) p["multicast"] = true;
        f.receive(topic::kPacketDs, p.dump(), now);
    };
    down(1, 1100, false);
    down(2, 1200, false);
    down(0, 4069, true);
    const auto p1 = f.packets("TEST00000001"), p2 = f.packets("TEST00000002");
    EXPECT_EQ(p1["upstream_frames"], 1);
    EXPECT_EQ(p1["downstream_frames"], 2);
    EXPECT_EQ(p1["last"][1]["gem"], 4069);
    EXPECT_EQ(p2["downstream_frames"], 1);
    EXPECT_TRUE(f.packets("TEST00000009").is_null());
}

TEST_F(Fleet, CommandsCarryTheOnuId) {
    OnuFleet f(config(0, false), now);
    activate(f, sn(2), 5);
    const auto cmd = f.command("TEST00000002", "onu_power_off");
    EXPECT_EQ(cmd["onu"], 5);
    EXPECT_FALSE(f.command("TEST00000001", "inject_los").contains("onu"));
    f.receive(topic::kCommands, cmd.dump(), now);
    EXPECT_EQ(f.onus()[1]["state"], "O1");
    EXPECT_FALSE(f.onus()[1]["powered"].get<bool>());
}

TEST(FleetSpec, Parses) {
    auto onus = parse_fleet("SIMS:5:2:16", milliseconds(10));
    ASSERT_TRUE(onus);
    ASSERT_EQ(onus->size(), 5u);
    EXPECT_EQ(sn_to_string((*onus)[0].sn), "SIMS00000010");
    EXPECT_EQ((*onus)[3].pon, 1);
    EXPECT_EQ((*onus)[4].start_after, milliseconds(40));
    EXPECT_FALSE(parse_fleet("SIM:5:2", milliseconds(0)));
    EXPECT_FALSE(parse_fleet("SIMS:5:0", milliseconds(0)));
}

}  // namespace
