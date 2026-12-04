// vpai's netdev towards the switch (switch.netdev.<index>): upstream frames
// leave after their GEM port's flow with its internal tag; frames from the
// switch reach the GEM port their internal tag or a downstream flow selects
// (S-8.13, S-8.28). The test plays the switch at the far end of a veth.
//
// Needs CAP_NET_ADMIN (it runs in the pai-saivs binary for that); skipped
// when the veth cannot be created.
//
// SPDX-License-Identifier: Apache-2.0
#include <pai/pai.h>

#include <gtest/gtest.h>

#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <vpai_ext.h>

namespace {

std::vector<uint8_t> frame(std::initializer_list<uint16_t> vids, uint16_t ethertype = 0x0800) {
    std::vector<uint8_t> f = {0x02, 0, 0, 0, 0, 1, 0x02, 0, 0, 0, 0, 7};
    for (auto v : vids) f.insert(f.end(), {0x81, 0x00, static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)});
    f.insert(f.end(), {static_cast<uint8_t>(ethertype >> 8), static_cast<uint8_t>(ethertype)});
    f.resize(f.size() + 46, 0x5A);
    return f;
}

class Far {
public:
    explicit Far(const char* ifname) {
        fd_ = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
        sockaddr_ll a{};
        a.sll_family = AF_PACKET;
        a.sll_protocol = htons(ETH_P_ALL);
        a.sll_ifindex = static_cast<int>(if_nametoindex(ifname));
        bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a);
        int one = 1;
        setsockopt(fd_, SOL_PACKET, PACKET_AUXDATA, &one, sizeof one);
    }
    ~Far() { close(fd_); }
    void send(const std::vector<uint8_t>& f) { ASSERT_EQ(::send(fd_, f.data(), f.size(), 0), ssize_t(f.size())); }
    std::vector<uint8_t> receive(int ms = 2000) {
        pollfd p{fd_, POLLIN, 0};
        while (poll(&p, 1, ms) > 0) {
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
            if (f[12] == 0x86 && f[13] == 0xDD) continue;  // the kernel's IPv6
            return f;
        }
        return {};
    }

private:
    int fd_ = -1;
};

pai_attribute_t u16(pai_attr_id_t id, uint16_t v) {
    pai_attribute_t a{};
    a.id = id;
    a.value.u16 = v;
    return a;
}

pai_attribute_t u32(pai_attr_id_t id, uint32_t v) {
    pai_attribute_t a{};
    a.id = id;
    a.value.u32 = v;
    return a;
}

class VpaiSwitchPort : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        if (std::system("ip link add vpsw0 type veth peer name vpsw0far 2>/dev/null && "
                        "for i in vpsw0 vpsw0far; do sysctl -qw net.ipv6.conf.$i.disable_ipv6=1 2>/dev/null; "
                        "ip link set $i up; done") != 0)
            skip_ = "cannot create a veth (needs CAP_NET_ADMIN)";
        if (!std::getenv("PAI_DRIVER_PATH")) setenv("PAI_DRIVER_PATH", PAI_VPAI_DIR, 0);
    }
    static void TearDownTestSuite() { std::system("ip link del vpsw0 2>/dev/null"); }

    void SetUp() override {
        if (!skip_.empty()) GTEST_SKIP() << skip_;
        static const pai_kv_t config[] = {
            {"transport", "loopback"}, {"loopback.onus", "1"},       {"loopback.sn_interval_ms", "50"},
            {"beacon_ms", "200"},      {"dba_cycle_ms", "100"},      {"step_timeout_ms", "300"},
            {"discovery_holdoff_ms", "300"}, {"switch.netdev.0", "vpsw0"},
        };
        ASSERT_EQ(pai_open("vpai", sizeof config / sizeof config[0], config, &h_), PAI_STATUS_SUCCESS)
            << pai_last_error();
        pai_attribute_t p[3] = {u32(PAI_PON_PORT_ATTR_INDEX, 0), u32(PAI_PON_PORT_ATTR_TECH, PAI_PON_TECH_XGSPON)};
        p[2].id = PAI_PON_PORT_ATTR_ADMIN_STATE;
        p[2].value.booldata = true;
        ASSERT_EQ(pai_create(h_, PAI_OBJECT_TYPE_PON_PORT, pai_olt(h_), 3, p, &pon_), PAI_STATUS_SUCCESS);
        pai_notification_t ev{};
        ASSERT_TRUE(wait([&] { return ev.type == PAI_NOTIFICATION_ONU_DISCOVERED; }, ev));
        pai_attribute_t o[3]{};
        o[0].id = PAI_ONU_ATTR_SERIAL_NUMBER;
        o[0].value.sn = ev.data.onu_discovered.sn;
        o[1] = u16(PAI_ONU_ATTR_ONU_ID, 1);
        o[2].id = PAI_ONU_ATTR_ADMIN_STATE;
        o[2].value.booldata = true;
        ASSERT_EQ(pai_create(h_, PAI_OBJECT_TYPE_ONU, pon_, 3, o, &onu_), PAI_STATUS_SUCCESS);
        ASSERT_TRUE(wait(
            [&] {
                return ev.type == PAI_NOTIFICATION_ONU_STATE_CHANGE && ev.object == onu_ &&
                       ev.data.onu_state.to == PAI_ONU_STATE_O5;
            },
            ev));
        auto t = u16(PAI_TCONT_ATTR_ALLOC_ID, 1024);
        ASSERT_EQ(pai_create(h_, PAI_OBJECT_TYPE_TCONT, onu_, 1, &t, &tcont_), PAI_STATUS_SUCCESS);
        far_ = std::make_unique<Far>("vpsw0far");
    }
    void TearDown() override {
        far_.reset();
        if (h_) pai_close(h_);
    }

    template <class Pred>
    bool wait(Pred pred, pai_notification_t& ev, int timeout_ms = 10000) {
        std::vector<uint8_t> buf(2048);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            auto len = static_cast<uint32_t>(buf.size());
            if (pai_next_event(h_, 100, &ev, buf.data(), &len) != PAI_STATUS_SUCCESS) continue;
            if (pred()) return true;
        }
        return false;
    }

    pai_object_id_t gem(uint16_t id, uint16_t tag) {
        pai_attribute_t g[2] = {u16(PAI_GEM_PORT_ATTR_GEM_ID, id), u16(PAI_GEM_PORT_ATTR_INTERNAL_TAG, tag)};
        pai_object_id_t oid{};
        EXPECT_EQ(pai_create(h_, PAI_OBJECT_TYPE_GEM_PORT, tcont_, 2, g, &oid), PAI_STATUS_SUCCESS);
        return oid;
    }

    void flow(pai_object_id_t gem, uint32_t dir, uint16_t outer, uint16_t inner, uint32_t action, uint16_t vid) {
        std::vector<pai_attribute_t> a = {u32(PAI_FLOW_ATTR_DIRECTION, dir), u16(PAI_FLOW_ATTR_MATCH_OUTER_VID, outer),
                                          u16(PAI_FLOW_ATTR_MATCH_INNER_VID, inner),
                                          u32(PAI_FLOW_ATTR_VLAN_ACTION, action)};
        if (action == PAI_FLOW_VLAN_ACTION_PUSH || action == PAI_FLOW_VLAN_ACTION_TRANSLATE)
            a.push_back(u16(PAI_FLOW_ATTR_ACTION_VID, vid));
        pai_object_id_t oid{};
        ASSERT_EQ(pai_create(h_, PAI_OBJECT_TYPE_FLOW, gem, static_cast<uint32_t>(a.size()), a.data(), &oid),
                  PAI_STATUS_SUCCESS);
    }

    void upstream(uint16_t gem_id, const std::vector<uint8_t>& f) {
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
        ASSERT_EQ(pai_set_custom(h_, pai_olt(h_), &a, PAI_VALUE_U8LIST), PAI_STATUS_SUCCESS);
    }

    uint64_t ds_frames(pai_object_id_t gem) {
        const pai_stat_id_t id = PAI_GEM_PORT_STAT_DS_FRAMES;
        uint64_t v = 0;
        return pai_stats(h_, gem, 1, &id, &v) == PAI_STATUS_SUCCESS ? v : ~0ull;
    }

    template <class Pred>
    static bool eventually(Pred pred) {
        for (int i = 0; i < 100 && !pred(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return pred();
    }

    static inline std::string skip_;
    pai_handle_t* h_ = nullptr;
    pai_object_id_t pon_{}, onu_{}, tcont_{};
    std::unique_ptr<Far> far_;
};

TEST_F(VpaiSwitchPort, InternalTagCarriesTheGemPortBothWays) {
    // N:1 GEM port 1024 (tag 4001) pushes S-tag 11 over C-tag 100; 1:1 GEM
    // port 1025 (no tag) translates C-tag 200 to line VID 300.
    const auto n1 = gem(1024, 4001), one = gem(1025, 0);
    flow(n1, PAI_FLOW_DIRECTION_UPSTREAM, 100, PAI_VLAN_ANY, PAI_FLOW_VLAN_ACTION_PUSH, 11);
    flow(n1, PAI_FLOW_DIRECTION_DOWNSTREAM, 11, 100, PAI_FLOW_VLAN_ACTION_POP, 0);
    flow(one, PAI_FLOW_DIRECTION_UPSTREAM, 200, PAI_VLAN_ANY, PAI_FLOW_VLAN_ACTION_TRANSLATE, 300);
    flow(one, PAI_FLOW_DIRECTION_DOWNSTREAM, 300, PAI_VLAN_ANY, PAI_FLOW_VLAN_ACTION_TRANSLATE, 200);

    upstream(1024, frame({100}));
    EXPECT_EQ(far_->receive(), frame({4001, 11, 100}));
    upstream(1024, frame({4091}, 0x888E));  // no flow: unchanged under the tag
    EXPECT_EQ(far_->receive(), frame({4001, 4091}, 0x888E));
    upstream(1025, frame({200}));
    EXPECT_EQ(far_->receive(), frame({300}));
    upstream(1025, frame({201}));  // no flow and no tag: dropped
    EXPECT_TRUE(far_->receive(500).empty());

    far_->send(frame({4001, 11, 100}));
    far_->send(frame({4001, 4091}, 0x888E));
    far_->send(frame({300}));
    far_->send(frame({999}));  // nothing selects it
    EXPECT_TRUE(eventually([&] { return ds_frames(n1) == 2 && ds_frames(one) == 1; }))
        << ds_frames(n1) << " " << ds_frames(one);
}

}  // namespace
