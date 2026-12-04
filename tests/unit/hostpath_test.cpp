// hostpath: rule routing, all-or-nothing installation and identity
// resolution against fake backends, and backend A over vpai's loopback.
//
// SPDX-License-Identifier: Apache-2.0
#include <pai/hostpath/hostpath.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <string>

#include <vpai_ext.h>

namespace {

using namespace pai::hostpath;

std::vector<uint8_t> frame(uint16_t vid, uint16_t ethertype) {
    std::vector<uint8_t> f = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0, 0, 0, 0, 1};
    if (vid != PAI_VLAN_UNTAGGED) {
        f.insert(f.end(), {0x81, 0x00, static_cast<uint8_t>(vid >> 8), static_cast<uint8_t>(vid)});
    }
    f.insert(f.end(), {static_cast<uint8_t>(ethertype >> 8), static_cast<uint8_t>(ethertype)});
    f.resize(f.size() + 46);
    return f;
}

class FakeBackend final : public Backend {
public:
    FakeBackend(const char* name, bool subscriber, bool uplink) : name_(name), sub_(subscriber), up_(uplink) {}
    const char* name() const override { return name_; }
    bool lifts(Side s) const override { return s == Side::Subscriber ? sub_ : up_; }
    bool lifts_in_switch() const override { return in_switch; }
    pai_status_t add(const Rule& r, uint64_t* h) override {
        if (fail_next) return std::exchange(fail_next, PAI_STATUS_SUCCESS);
        if (r.match.protocol == Protocol::Custom && !custom) return PAI_STATUS_NOT_SUPPORTED;
        if (in_switch && r.scope && !r.in_switch) return PAI_STATUS_NOT_SUPPORTED;
        *h = next_++;
        installed.push_back(*h);
        placed[*h] = r.in_switch;
        return PAI_STATUS_SUCCESS;
    }
    pai_status_t remove(uint64_t h) override {
        std::erase(installed, h);
        placed.erase(h);
        return PAI_STATUS_SUCCESS;
    }
    pai_status_t send_to_subscriber(const Downstream& to, std::span<const uint8_t>) override {
        if (!sub_) return PAI_STATUS_NOT_SUPPORTED;
        sent_to.push_back(to.gem_port);
        downstream.push_back(to);
        return PAI_STATUS_SUCCESS;
    }
    pai_status_t send_to_uplink(uint32_t port, std::span<const uint8_t>) override {
        if (!up_) return PAI_STATUS_NOT_SUPPORTED;
        sent_to.push_back(port);
        return PAI_STATUS_SUCCESS;
    }
    void lift(Lifted l) { lifted(std::move(l)); }

    bool custom = true;
    bool in_switch = false;  // GEM port rules only with Rule::in_switch
    std::map<uint64_t, std::optional<InSwitch>> placed;
    pai_status_t fail_next = PAI_STATUS_SUCCESS;
    std::vector<uint64_t> installed;
    std::vector<uint64_t> sent_to;
    std::vector<Downstream> downstream;

private:
    const char* name_;
    bool sub_, up_;
    uint64_t next_ = 100;
};

TEST(HostPathRouting, SubscriberRulesPreferThePonUplinkRulesTheSwitch) {
    FakeBackend pon("pon", true, false), sw("switch", true, true);
    HostPath hp({&pon, &sw});
    RuleId a = 0, b = 0, c = 0;
    ASSERT_EQ(hp.add(Rule{.match = {.protocol = Protocol::Dhcpv4}}, &a), PAI_STATUS_SUCCESS);
    EXPECT_EQ(pon.installed.size(), 1u);
    ASSERT_EQ(hp.add(Rule{.side = Side::Uplink, .match = {.protocol = Protocol::Dhcpv4}}, &b), PAI_STATUS_SUCCESS);
    EXPECT_EQ(sw.installed.size(), 1u);
    // What the PON cannot match goes to the switch, as asked.
    pon.custom = false;
    ASSERT_EQ(hp.add(Rule{.match = {.protocol = Protocol::Custom, .ethertype = 0x8863}}, &c), PAI_STATUS_SUCCESS);
    EXPECT_EQ(sw.installed.size(), 2u);
    EXPECT_NE(a, b);
    EXPECT_EQ(hp.remove(c), PAI_STATUS_SUCCESS);
    EXPECT_EQ(sw.installed.size(), 1u);
    EXPECT_EQ(hp.remove(c), PAI_STATUS_ITEM_NOT_FOUND);
}

TEST(HostPathRouting, NoBackendForASideIsNotSupported) {
    FakeBackend pon("pon", true, false);
    HostPath hp({&pon});
    RuleId id = 0;
    EXPECT_EQ(hp.add(Rule{.side = Side::Uplink, .match = {.protocol = Protocol::Igmp}}, &id),
              PAI_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(hp.send_to_uplink(0, frame(PAI_VLAN_UNTAGGED, 0x0800)), PAI_STATUS_NOT_SUPPORTED);
    pon.custom = false;
    EXPECT_EQ(hp.add(Rule{.match = {.protocol = Protocol::Custom, .ethertype = 0x8863}}, &id),
              PAI_STATUS_NOT_SUPPORTED);
}

TEST(HostPathRouting, ARuleSetIsAllOrNothing) {
    FakeBackend pon("pon", true, false), sw("switch", false, true);
    HostPath hp({&pon, &sw});
    const Rule rules[] = {
        {.match = {.protocol = Protocol::Dhcpv4}},
        {.side = Side::Uplink, .match = {.protocol = Protocol::Dhcpv4}},
    };
    sw.fail_next = PAI_STATUS_TABLE_FULL;
    std::vector<RuleId> ids;
    EXPECT_EQ(hp.add(rules, &ids), PAI_STATUS_TABLE_FULL);
    EXPECT_TRUE(pon.installed.empty());
    EXPECT_TRUE(ids.empty());
    ASSERT_EQ(hp.add(rules, &ids), PAI_STATUS_SUCCESS);
    EXPECT_EQ(ids.size(), 2u);
    EXPECT_EQ(pon.installed.size(), 1u);
    EXPECT_EQ(sw.installed.size(), 1u);
}

TEST(HostPathIdentity, GemPortAndVidNameTheUni) {
    FakeBackend pon("pon", true, false);
    HostPath hp({&pon});
    std::vector<Packet> got;
    hp.on_packet([&](const Packet& p) { got.push_back(p); });
    RuleId id = 0;
    ASSERT_EQ(hp.add(Rule{.match = {.protocol = Protocol::Dhcpv4}}, &id), PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp.bind_uni({.pon_port = 1, .onu = 2, .gem_port = 3, .gem_id = 1024, .uni = 0, .vid = 10}),
              PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp.bind_uni({.pon_port = 1, .onu = 2, .gem_port = 3, .gem_id = 1024, .uni = 1}), PAI_STATUS_SUCCESS);
    EXPECT_EQ(hp.bind_uni({.pon_port = 1, .onu = 2, .gem_port = 3, .uni = 2, .vid = 10}),
              PAI_STATUS_ITEM_ALREADY_EXISTS);

    pon.lift({.handle = pon.installed[0], .frame = frame(10, 0x0800), .pon_port = 1, .onu = 2, .gem_port = 3,
              .gem_id = 1024});
    pon.lift({.handle = pon.installed[0], .frame = frame(20, 0x0800), .pon_port = 1, .onu = 2, .gem_port = 3,
              .gem_id = 1024});
    pon.lift({.handle = pon.installed[0], .frame = frame(10, 0x0800), .pon_port = 1, .onu = 2, .gem_port = 4,
              .gem_id = 1025});
    pon.lift({.handle = 999, .frame = frame(10, 0x0800), .gem_port = 3});
    ASSERT_EQ(got.size(), 3u);
    EXPECT_EQ(got[0].rule, id);
    EXPECT_EQ(got[0].outer_vid, 10);
    EXPECT_EQ(got[0].subscriber.uni, 0u);
    EXPECT_EQ(got[0].subscriber.gem_id, 1024);
    EXPECT_EQ(got[1].subscriber.uni, 1u);    // VID 20: the any-VID binding
    EXPECT_FALSE(got[2].subscriber.uni);     // unbound GEM port: no UNI, still delivered
    EXPECT_EQ(hp.counters().delivered, 3u);
    EXPECT_EQ(hp.counters().unresolved, 1u);  // no such rule

    EXPECT_EQ(hp.send_to_subscriber(2, 0, 10, frame(10, 0x0800)), PAI_STATUS_SUCCESS);
    EXPECT_EQ(hp.send_to_subscriber(2, 5, 10, frame(10, 0x0800)), PAI_STATUS_ITEM_NOT_FOUND);
    EXPECT_EQ(pon.sent_to, std::vector<uint64_t>{3});
    hp.unbind_gem_port(3);
    EXPECT_EQ(hp.send_to_subscriber(2, 0, 10, frame(10, 0x0800)), PAI_STATUS_ITEM_NOT_FOUND);
}

// A switch-side backend sees the PON port and a VID, not the GEM port.
TEST(HostPathIdentity, SwitchFramesResolveByInternalTagOrUniqueLineVid) {
    FakeBackend sw("switch", true, true);
    HostPath hp({&sw});
    std::vector<Packet> got;
    hp.on_packet([&](const Packet& p) { got.push_back(p); });
    RuleId id = 0;
    ASSERT_EQ(hp.add(Rule{.match = {.protocol = Protocol::PppoeDiscovery}}, &id), PAI_STATUS_SUCCESS);
    // 1:1: line VID 101 for GEM 3 only. N:1: GEM 4 and 5 share line VID 200,
    // told apart by internal tags 4001 and 4002.
    ASSERT_EQ(hp.bind_uni({.pon_port = 1, .onu = 2, .gem_port = 3, .gem_id = 1024, .uni = 0, .line_vid = 101}),
              PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp.bind_uni({.pon_port = 1, .onu = 6, .gem_port = 4, .gem_id = 1030, .uni = 0, .line_vid = 200,
                           .internal_tag = 4001}),
              PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp.bind_uni({.pon_port = 1, .onu = 7, .gem_port = 5, .gem_id = 1040, .uni = 1, .line_vid = 200,
                           .internal_tag = 4002}),
              PAI_STATUS_SUCCESS);
    EXPECT_EQ(hp.bind_uni({.pon_port = 1, .onu = 8, .gem_port = 9, .uni = 0, .internal_tag = 4002}),
              PAI_STATUS_ITEM_ALREADY_EXISTS);

    const auto h = sw.installed[0];
    sw.lift({.handle = h, .frame = frame(101, 0x8863), .pon_port = 1, .line_vid = 101});
    sw.lift({.handle = h, .frame = frame(4002, 0x8863), .pon_port = 1, .line_vid = 4002});
    sw.lift({.handle = h, .frame = frame(200, 0x8863), .pon_port = 1, .line_vid = 200});  // ambiguous
    sw.lift({.handle = h, .frame = frame(101, 0x8863), .pon_port = 2, .line_vid = 101});  // other PON
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].subscriber.gem_port, 3u);
    EXPECT_EQ(got[0].subscriber.onu, 2u);
    EXPECT_EQ(got[0].outer_vid, 101);
    EXPECT_EQ(got[1].subscriber.gem_port, 5u);
    EXPECT_EQ(got[1].subscriber.gem_id, 1040);
    EXPECT_EQ(got[1].subscriber.uni, 1u);
    // The internal tag is taken off before delivery.
    EXPECT_EQ(got[1].outer_vid, PAI_VLAN_UNTAGGED);
    EXPECT_EQ(got[1].frame, frame(PAI_VLAN_UNTAGGED, 0x8863));
    EXPECT_EQ(hp.counters().unresolved, 2u);

    // Sending tells the backend how the switch reaches the GEM port.
    ASSERT_EQ(hp.send_to_subscriber(5, frame(PAI_VLAN_UNTAGGED, 0x8863)), PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp.send_to_subscriber(3, frame(PAI_VLAN_UNTAGGED, 0x8863)), PAI_STATUS_SUCCESS);
    ASSERT_EQ(sw.downstream.size(), 2u);
    EXPECT_EQ(sw.downstream[0].pon_port, 1u);
    EXPECT_EQ(sw.downstream[0].internal_tag, 4002);
    EXPECT_EQ(sw.downstream[1].line_vid, 101);
    EXPECT_EQ(sw.downstream[1].internal_tag, 0);
}

// A GEM port rule in the switch is placed by how the GEM port's frames look
// there, and placed again when a flow changes that.
TEST(HostPathIdentity, GemPortRulesFollowTheirLineBindings) {
    FakeBackend sw("switch", true, true);
    sw.in_switch = true;
    HostPath hp({&sw});
    std::vector<Packet> got;
    hp.on_packet([&](const Packet& p) { got.push_back(p); });
    RuleId dhcp = 0;
    // No binding yet: the switch cannot tell the GEM port apart.
    EXPECT_EQ(hp.add(Rule{.match = {.protocol = Protocol::Dhcpv4, .outer_vid = 100}, .scope = 3}, &dhcp),
              PAI_STATUS_NOT_SUPPORTED);
    ASSERT_EQ(hp.bind_uni({.pon_port = 1, .onu = 2, .gem_port = 3, .gem_id = 1024, .uni = 0, .internal_tag = 7}),
              PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp.add(Rule{.match = {.protocol = Protocol::Dhcpv4, .outer_vid = 100}, .scope = 3}, &dhcp),
              PAI_STATUS_SUCCESS);
    ASSERT_EQ(sw.installed.size(), 1u);
    EXPECT_EQ(sw.placed.begin()->second, (InSwitch{.pon_port = 1, .outer_vid = 7, .inner_vid = 100}));

    // An upstream flow pushes S-tag 11 over C-tag 100.
    ASSERT_EQ(hp.bind_uni({.pon_port = 1, .onu = 2, .gem_port = 3, .gem_id = 1024, .uni = 0, .vid = 100,
                           .line_vid = 11, .line_push = true, .internal_tag = 7}),
              PAI_STATUS_SUCCESS);
    ASSERT_EQ(sw.installed.size(), 1u);
    const auto h = sw.installed[0];
    EXPECT_EQ(sw.placed.at(h), (InSwitch{.pon_port = 1, .outer_vid = 7, .inner_vid = 11}));

    // Lifted as [7][11][100]: delivered as it was on the PON.
    auto f = frame(100, 0x0800);
    const uint8_t s_tag[4] = {0x81, 0x00, 0, 11}, i_tag[4] = {0x81, 0x00, 0, 7};
    f.insert(f.begin() + 12, s_tag, s_tag + 4);
    f.insert(f.begin() + 12, i_tag, i_tag + 4);
    sw.lift({.handle = h, .frame = f, .pon_port = 1, .line_vid = 7});
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].rule, dhcp);
    EXPECT_EQ(got[0].subscriber.gem_port, 3u);
    EXPECT_EQ(got[0].frame, frame(100, 0x0800));

    // Downstream the switch pushes the S-tag back, then the internal tag.
    ASSERT_EQ(hp.send_to_subscriber(3, frame(100, 0x0800)), PAI_STATUS_SUCCESS);
    ASSERT_EQ(sw.downstream.size(), 1u);
    EXPECT_EQ(sw.downstream[0].line_vid, 11);
    EXPECT_TRUE(sw.downstream[0].line_push);
    EXPECT_EQ(sw.downstream[0].internal_tag, 7);

    hp.unbind_uni(3, 100);
    ASSERT_EQ(sw.installed.size(), 1u);
    EXPECT_EQ(sw.placed.at(sw.installed[0]), (InSwitch{.pon_port = 1, .outer_vid = 7, .inner_vid = 100}));
    // Without any binding the rule has nowhere to go but stays known.
    hp.unbind_gem_port(3);
    hp.bind_uni({.pon_port = 1, .onu = 2, .gem_port = 4, .gem_id = 1025, .uni = 0, .internal_tag = 8});
    EXPECT_EQ(hp.remove(dhcp), PAI_STATUS_SUCCESS);
    EXPECT_TRUE(sw.installed.empty());
}

TEST(HostPathMatch, ProtocolsAsDefinedForPaiTraps) {
    auto udp = [](uint16_t vid, uint16_t src, uint16_t dst) {
        auto f = frame(vid, 0x0800);
        const std::size_t ip = vid == PAI_VLAN_UNTAGGED ? 14 : 18;
        f[ip] = 0x45;
        f[ip + 9] = 17;
        f[ip + 20] = static_cast<uint8_t>(src >> 8);
        f[ip + 21] = static_cast<uint8_t>(src);
        f[ip + 22] = static_cast<uint8_t>(dst >> 8);
        f[ip + 23] = static_cast<uint8_t>(dst);
        return f;
    };
    EXPECT_TRUE(matches({.protocol = Protocol::Dhcpv4}, udp(10, 68, 67)));
    EXPECT_TRUE(matches({.protocol = Protocol::Dhcpv4, .outer_vid = 10}, udp(10, 67, 68)));
    EXPECT_FALSE(matches({.protocol = Protocol::Dhcpv4, .outer_vid = 11}, udp(10, 68, 67)));
    EXPECT_FALSE(matches({.protocol = Protocol::Dhcpv4, .outer_vid = PAI_VLAN_UNTAGGED}, udp(10, 68, 67)));
    EXPECT_FALSE(matches({.protocol = Protocol::Dhcpv4}, udp(10, 53, 1234)));
    EXPECT_TRUE(matches({.protocol = Protocol::Custom, .ethertype = 0x0800, .ip_protocol = 17, .l4_port = 53},
                        udp(PAI_VLAN_UNTAGGED, 1234, 53)));
    EXPECT_FALSE(matches({.protocol = Protocol::Custom, .ip_protocol = 17}, udp(PAI_VLAN_UNTAGGED, 1234, 53)));
    EXPECT_TRUE(matches({.protocol = Protocol::Eapol, .outer_vid = 4091}, frame(4091, 0x888E)));
    EXPECT_TRUE(matches({.protocol = Protocol::PppoeDiscovery}, frame(PAI_VLAN_UNTAGGED, 0x8863)));
    EXPECT_FALSE(matches({.protocol = Protocol::Arp}, frame(7, 0x8863)));
}

TEST(HostPathIdentity, UplinkFramesCarryTheirPort) {
    FakeBackend sw("switch", false, true);
    HostPath hp({&sw});
    std::vector<Packet> got;
    hp.on_packet([&](const Packet& p) { got.push_back(p); });
    RuleId id = 0;
    ASSERT_EQ(hp.add(Rule{.side = Side::Uplink, .match = {.protocol = Protocol::Igmp}, .uplink_port = 0}, &id),
              PAI_STATUS_SUCCESS);
    sw.lift({.handle = sw.installed[0], .side = Side::Uplink, .frame = frame(PAI_VLAN_UNTAGGED, 0x0800),
             .uplink_port = 0});
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].side, Side::Uplink);
    EXPECT_EQ(got[0].outer_vid, PAI_VLAN_UNTAGGED);
    EXPECT_EQ(hp.send_to_uplink(0, got[0].frame), PAI_STATUS_SUCCESS);
    EXPECT_EQ(hp.send_to_uplink(0, std::vector<uint8_t>(8)), PAI_STATUS_INVALID_PARAMETER);
}

// Backend A over the C API and vpai's loopback.
class PonBackendTest : public ::testing::Test {
protected:
    void SetUp() override {
        static const pai_kv_t config[] = {
            {"transport", "loopback"}, {"loopback.onus", "1"},       {"loopback.sn_interval_ms", "50"},
            {"beacon_ms", "200"},      {"dba_cycle_ms", "100"},      {"step_timeout_ms", "300"},
            {"discovery_holdoff_ms", "300"},
        };
        ASSERT_EQ(pai_open("vpai", sizeof config / sizeof config[0], config, &h), PAI_STATUS_SUCCESS)
            << pai_last_error();
        pai_attribute_t a[3]{};
        a[0].id = PAI_PON_PORT_ATTR_INDEX;
        a[1].id = PAI_PON_PORT_ATTR_TECH;
        a[1].value.u32 = PAI_PON_TECH_XGSPON;
        a[2].id = PAI_PON_PORT_ATTR_ADMIN_STATE;
        a[2].value.booldata = true;
        ASSERT_EQ(pai_create(h, PAI_OBJECT_TYPE_PON_PORT, pai_olt(h), 3, a, &pon), PAI_STATUS_SUCCESS);
        pai_notification_t ev{};
        ASSERT_TRUE(wait([&] { return ev.type == PAI_NOTIFICATION_ONU_DISCOVERED; }, ev));
        pai_attribute_t o[3]{};
        o[0].id = PAI_ONU_ATTR_SERIAL_NUMBER;
        o[0].value.sn = ev.data.onu_discovered.sn;
        o[1].id = PAI_ONU_ATTR_ONU_ID;
        o[1].value.u16 = 1;
        o[2].id = PAI_ONU_ATTR_ADMIN_STATE;
        o[2].value.booldata = true;
        ASSERT_EQ(pai_create(h, PAI_OBJECT_TYPE_ONU, pon, 3, o, &onu), PAI_STATUS_SUCCESS);
        ASSERT_TRUE(wait(
            [&] {
                return ev.type == PAI_NOTIFICATION_ONU_STATE_CHANGE && ev.object == onu &&
                       ev.data.onu_state.to == PAI_ONU_STATE_O5;
            },
            ev));
        pai_attribute_t t{};
        t.id = PAI_TCONT_ATTR_ALLOC_ID;
        t.value.u16 = 1024;
        ASSERT_EQ(pai_create(h, PAI_OBJECT_TYPE_TCONT, onu, 1, &t, &tcont), PAI_STATUS_SUCCESS);
        for (uint16_t id : {uint16_t{1024}, uint16_t{1025}}) {
            pai_attribute_t g{};
            g.id = PAI_GEM_PORT_ATTR_GEM_ID;
            g.value.u16 = id;
            pai_object_id_t oid{};
            ASSERT_EQ(pai_create(h, PAI_OBJECT_TYPE_GEM_PORT, tcont, 1, &g, &oid), PAI_STATUS_SUCCESS);
            gems.push_back(oid);
        }
    }

    void TearDown() override {
        if (h) pai_close(h);
    }

    // Pumps notifications, handing each to the backend, until pred holds.
    template <class Pred>
    bool wait(Pred pred, pai_notification_t& ev, PonBackend* backend = nullptr, int timeout_ms = 10000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            auto len = static_cast<uint32_t>(buf.size());
            if (pai_next_event(h, 100, &ev, buf.data(), &len) != PAI_STATUS_SUCCESS) continue;
            if (backend) backend->handle(ev);
            if (pred()) return true;
        }
        return false;
    }

    void send_upstream(uint16_t gem_id, const std::vector<uint8_t>& f) {
        std::string hex;
        for (auto b : f) {
            char d[3];
            std::snprintf(d, sizeof d, "%02x", b);
            hex += d;
        }
        const std::string cmd = R"({"kind":"onu_send_packet","pon":0,"onu":1,"params":{"gem":)" +
                                std::to_string(gem_id) + R"(,"frame":")" + hex + R"("}})";
        pai_attribute_t a{};
        a.id = VPAI_OLT_ATTR_INJECT_COMMAND;
        a.value.u8list.count = static_cast<uint32_t>(cmd.size());
        a.value.u8list.list = reinterpret_cast<uint8_t*>(const_cast<char*>(cmd.data()));
        ASSERT_EQ(pai_set_custom(h, pai_olt(h), &a, PAI_VALUE_U8LIST), PAI_STATUS_SUCCESS);
    }

    uint64_t ds_frames(pai_object_id_t gem) {
        const pai_stat_id_t id = PAI_GEM_PORT_STAT_DS_FRAMES;
        uint64_t v = 0;
        return pai_stats(h, gem, 1, &id, &v) == PAI_STATUS_SUCCESS ? v : ~0ull;
    }

    pai_handle_t* h = nullptr;
    pai_object_id_t pon{}, onu{}, tcont{};
    std::vector<pai_object_id_t> gems;
    std::vector<uint8_t> buf = std::vector<uint8_t>(2048);
};

TEST_F(PonBackendTest, LiftsWithIdentityAndSendsToAUni) {
    PonBackend pon_be(h);
    HostPath hp({&pon_be});
    std::vector<Packet> got;
    hp.on_packet([&](const Packet& p) { got.push_back(p); });
    ASSERT_EQ(hp.bind_uni({.pon_port = pon, .onu = onu, .gem_port = gems[0], .gem_id = 1024, .uni = 0}),
              PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp.bind_uni({.pon_port = pon, .onu = onu, .gem_port = gems[1], .gem_id = 1025, .uni = 1, .vid = 10}),
              PAI_STATUS_SUCCESS);
    const Rule rules[] = {
        {.match = {.protocol = Protocol::Eapol}},
        {.match = {.protocol = Protocol::Custom, .outer_vid = 10, .ethertype = 0x8863}, .scope = onu},
    };
    std::vector<RuleId> ids;
    ASSERT_EQ(hp.add(rules, &ids), PAI_STATUS_SUCCESS) << pai_last_error();

    send_upstream(1024, frame(PAI_VLAN_UNTAGGED, 0x888E));
    send_upstream(1025, frame(10, 0x8863));
    pai_notification_t ev{};
    ASSERT_TRUE(wait([&] { return got.size() == 2; }, ev, &pon_be));
    EXPECT_EQ(got[0].rule, ids[0]);
    EXPECT_EQ(got[0].subscriber.gem_port, gems[0]);
    EXPECT_EQ(got[0].subscriber.gem_id, 1024);
    EXPECT_EQ(got[0].subscriber.onu, onu);
    EXPECT_EQ(got[0].subscriber.pon_port, pon);
    EXPECT_EQ(got[0].subscriber.uni, 0u);
    EXPECT_EQ(got[1].rule, ids[1]);
    EXPECT_EQ(got[1].outer_vid, 10);
    EXPECT_EQ(got[1].subscriber.uni, 1u);

    EXPECT_EQ(hp.send_to_subscriber(onu, 1, 10, got[1].frame), PAI_STATUS_SUCCESS);
    EXPECT_EQ(ds_frames(gems[1]), 1u);
    EXPECT_EQ(ds_frames(gems[0]), 0u);

    // Removing a rule removes the PAI trap: the frame is no longer lifted.
    ASSERT_EQ(hp.remove(ids[0]), PAI_STATUS_SUCCESS);
    send_upstream(1024, frame(PAI_VLAN_UNTAGGED, 0x888E));
    EXPECT_FALSE(wait([&] { return got.size() == 3; }, ev, &pon_be, 1000));
    // Invalid at the driver: passed through, not widened.
    RuleId bad = 0;
    EXPECT_EQ(hp.add(Rule{.match = {.protocol = Protocol::Custom}}, &bad), PAI_STATUS_MANDATORY_ATTR_MISSING);
}

}  // namespace
