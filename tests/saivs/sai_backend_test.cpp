// The host path's switch backend against a real SAI implementation: SONiC's
// virtual switch (libsaivs). Each switch port is a veth whose other end the
// test sends into and reads from, as the uplink network or the PON MAC would.
//
// Runs in the pai-saivs image (docker/Dockerfile.saivs) as root with
// CAP_NET_ADMIN and /dev/net/tun; skipped when PAI_SAI_LIBRARY is not set.
//
// SPDX-License-Identifier: Apache-2.0
#include <pai/hostpath/sai.h>

#include <gtest/gtest.h>

#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#include <utility>

namespace {

using namespace pai::hostpath;

// Switch ports in the virtual switch's default layout, by first lane.
constexpr uint32_t kUplinkLane = 29;
constexpr uint32_t kPonLane = 25;
constexpr pai_object_id_t kPon = 0x1234;

std::vector<uint8_t> frame(std::initializer_list<uint16_t> vids, uint16_t ethertype, size_t payload = 46) {
    std::vector<uint8_t> f = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0, 0, 0, 0, 7};
    for (auto v : vids) f.insert(f.end(), {0x81, 0x00, static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)});
    f.insert(f.end(), {static_cast<uint8_t>(ethertype >> 8), static_cast<uint8_t>(ethertype)});
    f.resize(f.size() + payload);
    return f;
}

// IPv4 UDP from `src` to `dst` port.
std::vector<uint8_t> udp(std::initializer_list<uint16_t> vids, uint16_t src, uint16_t dst) {
    auto f = frame(vids, 0x0800, 300);
    const size_t ip = 14 + 4 * vids.size();
    f[ip] = 0x45;
    f[ip + 9] = 17;
    f[ip + 20] = static_cast<uint8_t>(src >> 8);
    f[ip + 21] = static_cast<uint8_t>(src);
    f[ip + 22] = static_cast<uint8_t>(dst >> 8);
    f[ip + 23] = static_cast<uint8_t>(dst);
    return f;
}

// The far end of a switch port's veth.
class Wire {
public:
    explicit Wire(const std::string& ifname) {
        fd_ = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
        sockaddr_ll a{};
        a.sll_family = AF_PACKET;
        a.sll_protocol = htons(ETH_P_ALL);
        a.sll_ifindex = static_cast<int>(if_nametoindex(ifname.c_str()));
        bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a);
        int one = 1;
        setsockopt(fd_, SOL_PACKET, PACKET_AUXDATA, &one, sizeof one);
    }
    ~Wire() { close(fd_); }
    void send(const std::vector<uint8_t>& f) { ASSERT_EQ(::send(fd_, f.data(), f.size(), 0), ssize_t(f.size())); }
    // Next frame coming in from the switch (the tag as sent), or empty.
    std::vector<uint8_t> receive(int ms = 2000) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        for (;;) {
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
            pollfd p{fd_, POLLIN, 0};
            if (left.count() <= 0 || poll(&p, 1, static_cast<int>(left.count())) <= 0) return {};
            uint8_t buf[4096];
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(tpacket_auxdata))];
            sockaddr_ll from{};
            iovec iov{buf, sizeof buf};
            msghdr m{};
            m.msg_name = &from;
            m.msg_namelen = sizeof from;
            m.msg_iov = &iov;
            m.msg_iovlen = 1;
            m.msg_control = control;
            m.msg_controllen = sizeof control;
            const ssize_t n = recvmsg(fd_, &m, 0);
            if (n < 14 || from.sll_pkttype == PACKET_OUTGOING) continue;
            std::vector<uint8_t> f(buf, buf + n);
            for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
                tpacket_auxdata aux;
                std::memcpy(&aux, CMSG_DATA(c), sizeof aux);
                if (c->cmsg_type != PACKET_AUXDATA || !(aux.tp_status & TP_STATUS_VLAN_VALID)) continue;
                const uint8_t tag[4] = {0x81, 0x00, static_cast<uint8_t>(aux.tp_vlan_tci >> 8),
                                        static_cast<uint8_t>(aux.tp_vlan_tci)};
                f.insert(f.begin() + 12, tag, tag + 4);
            }
            // The kernel's own chatter on the link.
            if (f[12] == 0x86 && f[13] == 0xDD) continue;
            return f;
        }
    }

private:
    int fd_ = -1;
};

class SaiBackendTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        const char* lib = std::getenv("PAI_SAI_LIBRARY");
        if (!lib) return;
        if (std::system("ip link add swup0 type veth peer name up0far 2>/dev/null && "
                        "ip link add swpon0 type veth peer name pon0far && "
                        "for i in swup0 up0far swpon0 pon0far; do "
                        "  sysctl -qw net.ipv6.conf.$i.disable_ipv6=1 2>/dev/null; ip link set $i up; done") != 0) {
            skip_ = "cannot create veth pairs (needs CAP_NET_ADMIN)";
            return;
        }
        std::ofstream("/tmp/pai-saivs-lanemap.ini") << "swup0:29,30,31,32\nswpon0:25,26,27,28\n";
        std::string err;
        sw_ = SaiSwitch::open({.library = lib,
                               .profile = {{"SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850"},
                                           {"SAI_VS_HOSTIF_USE_TAP_DEVICE", "true"},
                                           {"SAI_VS_INTERFACE_LANE_MAP_FILE", "/tmp/pai-saivs-lanemap.ini"}}},
                              &err)
                  .release();
        if (!sw_) skip_ = "SAI: " + err;
    }
    static void TearDownTestSuite() {
        // Close the switch while the library's statics and the ports are still
        // alive; libsaivs crashes if it is left to its own exit-time teardown.
        delete std::exchange(sw_, nullptr);
        std::system("ip link del swup0 2>/dev/null; ip link del swpon0 2>/dev/null");
    }

    void SetUp() override {
        if (!std::getenv("PAI_SAI_LIBRARY")) GTEST_SKIP() << "PAI_SAI_LIBRARY not set";
        if (!skip_.empty()) GTEST_SKIP() << skip_;
        const auto up = sw_->port_by_lane(kUplinkLane), pon = sw_->port_by_lane(kPonLane);
        ASSERT_NE(up, 0u);
        ASSERT_NE(pon, 0u);
        backend_ = std::make_unique<SaiBackend>(
            *sw_, SaiBackend::Config{.uplinks = {{0, {up, "nni0"}}}, .pon_ports = {{kPon, {pon, "pon0"}}}});
        ASSERT_EQ(backend_->start(), PAI_STATUS_SUCCESS);
        hp_ = std::make_unique<HostPath>(std::vector<Backend*>{backend_.get()});
        hp_->on_packet([this](const Packet& p) {
            std::lock_guard lk(m_);
            got_.push_back(p);
            cv_.notify_all();
        });
        uplink_ = std::make_unique<Wire>("up0far");
        pon_ = std::make_unique<Wire>("pon0far");
    }
    void TearDown() override {
        hp_.reset();
        backend_.reset();
    }

    // Packets delivered within `ms`, at least `n` of them if they come.
    std::vector<Packet> packets(size_t n, int ms = 2000) {
        std::unique_lock lk(m_);
        cv_.wait_for(lk, std::chrono::milliseconds(ms), [&] { return got_.size() >= n; });
        return std::exchange(got_, {});
    }

    static inline SaiSwitch* sw_ = nullptr;
    static inline std::string skip_;
    std::unique_ptr<SaiBackend> backend_;
    std::unique_ptr<HostPath> hp_;
    std::unique_ptr<Wire> uplink_, pon_;
    std::mutex m_;
    std::condition_variable cv_;
    std::vector<Packet> got_;
};

TEST_F(SaiBackendTest, UplinkTrapLiftsWhatItMatchesAndPacketOutLeavesOnThePort) {
    RuleId dhcp = 0, any = 0;
    ASSERT_EQ(hp_->add(Rule{.side = Side::Uplink, .match = {.protocol = Protocol::Dhcpv4, .outer_vid = 10},
                            .uplink_port = 0, .rate_pps = 100},
                       &dhcp),
              PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp_->add(Rule{.side = Side::Uplink, .match = {.protocol = Protocol::Dhcpv4}}, &any),
              PAI_STATUS_SUCCESS);

    const auto offer = udp({10, 100}, 67, 68);
    uplink_->send(offer);
    uplink_->send(frame({10}, 0x0806));       // ARP: no rule
    uplink_->send(udp({20}, 67, 68));         // the any-VID rule
    auto got = packets(2);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].side, Side::Uplink);
    EXPECT_EQ(got[0].rule, dhcp);  // the more specific rule
    EXPECT_EQ(got[0].uplink_port, 0u);
    EXPECT_EQ(got[0].outer_vid, 10);
    EXPECT_EQ(got[0].frame, offer);  // both tags as they came in
    EXPECT_EQ(got[1].rule, any);
    EXPECT_EQ(got[1].outer_vid, 20);

    const auto discover = udp({10, 100}, 68, 67);
    ASSERT_EQ(hp_->send_to_uplink(0, discover), PAI_STATUS_SUCCESS);
    EXPECT_EQ(uplink_->receive(), discover);
    EXPECT_EQ(hp_->send_to_uplink(1, discover), PAI_STATUS_ITEM_NOT_FOUND);

    ASSERT_EQ(hp_->remove(dhcp), PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp_->remove(any), PAI_STATUS_SUCCESS);
    uplink_->send(offer);
    EXPECT_TRUE(packets(1, 500).empty());
}

TEST_F(SaiBackendTest, PortCountersCountFramesIn) {
    const auto up = sw_->port_by_lane(kUplinkLane);
    PortCounters before, after;
    ASSERT_TRUE(sw_->port_counters(up, before));
    for (int i = 0; i < 5; ++i) uplink_->send(frame({10}, 0x0806));
    bool counted = false;
    for (int i = 0; i < 40 && !counted; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        ASSERT_TRUE(sw_->port_counters(up, after));
        counted = after.in_octets > before.in_octets;
    }
    EXPECT_TRUE(counted);
    EXPECT_GT(after.in_ucast + after.in_mcast + after.in_bcast, before.in_ucast + before.in_mcast + before.in_bcast);
    EXPECT_FALSE(sw_->port_counters(0, after));
}

TEST_F(SaiBackendTest, SubscriberFramesResolveByLineVidOrInternalTag) {
    // 1:1: line VID 101 is GEM port 3's. N:1: GEM ports 4 and 5 share line
    // VID 200 and the PON MAC tags them 4001 and 4002 towards the switch.
    ASSERT_EQ(hp_->bind_uni({.pon_port = kPon, .onu = 2, .gem_port = 3, .gem_id = 1024, .uni = 0, .line_vid = 101}),
              PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp_->bind_uni({.pon_port = kPon, .onu = 6, .gem_port = 4, .gem_id = 1030, .uni = 0, .line_vid = 200,
                             .internal_tag = 4001}),
              PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp_->bind_uni({.pon_port = kPon, .onu = 7, .gem_port = 5, .gem_id = 1040, .uni = 1, .line_vid = 200,
                             .internal_tag = 4002}),
              PAI_STATUS_SUCCESS);
    RuleId pppoe = 0;
    ASSERT_EQ(hp_->add(Rule{.match = {.protocol = Protocol::PppoeDiscovery}}, &pppoe), PAI_STATUS_SUCCESS);

    pon_->send(frame({101}, 0x8863));
    pon_->send(frame({4002, 200}, 0x8863));
    pon_->send(frame({200}, 0x8863));  // shared line VID, no internal tag: unresolved
    auto got = packets(2);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].side, Side::Subscriber);
    EXPECT_EQ(got[0].subscriber.gem_port, 3u);
    EXPECT_EQ(got[0].subscriber.onu, 2u);
    EXPECT_EQ(got[1].subscriber.gem_port, 5u);
    EXPECT_EQ(got[1].subscriber.uni, 1u);
    EXPECT_EQ(got[1].frame, frame({200}, 0x8863));  // internal tag taken off
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(hp_->counters().unresolved, 1u);

    // Towards the subscriber the switch sends with what the PON MAC selects
    // the GEM port by.
    ASSERT_EQ(hp_->send_to_subscriber(3, frame({}, 0x8863)), PAI_STATUS_SUCCESS);
    EXPECT_EQ(pon_->receive(), frame({101}, 0x8863));
    ASSERT_EQ(hp_->send_to_subscriber(3, frame({7}, 0x8863)), PAI_STATUS_SUCCESS);
    EXPECT_EQ(pon_->receive(), frame({101}, 0x8863));
    ASSERT_EQ(hp_->send_to_subscriber(5, frame({200}, 0x8863)), PAI_STATUS_SUCCESS);
    EXPECT_EQ(pon_->receive(), frame({4002, 200}, 0x8863));
    EXPECT_EQ(hp_->send_to_subscriber(99, frame({}, 0x8863)), PAI_STATUS_NOT_SUPPORTED);
}

TEST_F(SaiBackendTest, GemPortRulesMatchTheInternalTagAndLineVid) {
    // N:1: GEM ports 8 and 9 tagged 4005 and 4006, both with C-tag 100 under
    // S-tag 11 pushed by their upstream flows.
    for (auto [gem, tag] : {std::pair<pai_object_id_t, uint16_t>{8, 4005}, {9, 4006}}) {
        ASSERT_EQ(hp_->bind_uni({.pon_port = kPon, .onu = gem + 10, .gem_port = gem, .gem_id = uint16_t(1000 + gem),
                                 .uni = 0, .internal_tag = tag}),
                  PAI_STATUS_SUCCESS);
        ASSERT_EQ(hp_->bind_uni({.pon_port = kPon, .onu = gem + 10, .gem_port = gem, .gem_id = uint16_t(1000 + gem),
                                 .uni = 0, .vid = 100, .line_vid = 11, .line_push = true, .internal_tag = tag}),
                  PAI_STATUS_SUCCESS);
    }
    RuleId dhcp = 0, eapol = 0;
    ASSERT_EQ(hp_->add(Rule{.match = {.protocol = Protocol::Dhcpv4, .outer_vid = 100}, .scope = 9}, &dhcp),
              PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp_->add(Rule{.match = {.protocol = Protocol::Eapol, .outer_vid = 4091}, .scope = 8}, &eapol),
              PAI_STATUS_SUCCESS);

    pon_->send(udp({4006, 11, 100}, 68, 67));
    pon_->send(udp({4005, 11, 100}, 68, 67));  // GEM port 8 has no DHCP rule
    pon_->send(frame({4005, 4091}, 0x888E));    // no flow for 4091: as the ONU sent it
    auto got = packets(2);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].rule, dhcp);
    EXPECT_EQ(got[0].subscriber.gem_port, 9u);
    EXPECT_EQ(got[0].frame, udp({100}, 68, 67));
    EXPECT_EQ(got[1].rule, eapol);
    EXPECT_EQ(got[1].subscriber.gem_port, 8u);
    EXPECT_EQ(got[1].frame, frame({4091}, 0x888E));

    ASSERT_EQ(hp_->send_to_subscriber(9, udp({100}, 67, 68)), PAI_STATUS_SUCCESS);
    EXPECT_EQ(pon_->receive(), udp({4006, 11, 100}, 67, 68));
    ASSERT_EQ(hp_->send_to_subscriber(8, frame({4091}, 0x888E)), PAI_STATUS_SUCCESS);
    EXPECT_EQ(pon_->receive(), frame({4005, 4091}, 0x888E));
    ASSERT_EQ(hp_->remove(dhcp), PAI_STATUS_SUCCESS);
    ASSERT_EQ(hp_->remove(eapol), PAI_STATUS_SUCCESS);
}

TEST_F(SaiBackendTest, RulesTheSwitchCannotHonourAreRefused) {
    RuleId id = 0;
    // The switch cannot tell ONUs apart.
    EXPECT_EQ(hp_->add(Rule{.match = {.protocol = Protocol::Eapol}, .scope = 0x9999}, &id), PAI_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(hp_->add(Rule{.side = Side::Uplink, .match = {.protocol = Protocol::Igmp}, .uplink_port = 3}, &id),
              PAI_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(hp_->add(Rule{.side = Side::Uplink, .match = {.protocol = Protocol::Custom, .ip_protocol = 17}}, &id),
              PAI_STATUS_INVALID_PARAMETER);
    ASSERT_EQ(hp_->add(Rule{.match = {.protocol = Protocol::Mld}, .scope = kPon, .action = Action::Drop}, &id),
              PAI_STATUS_SUCCESS);
    EXPECT_EQ(hp_->remove(id), PAI_STATUS_SUCCESS);
}

}  // namespace
