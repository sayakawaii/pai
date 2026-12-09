// The OpenOLT agent over gRPC, driven the way VOLTHA's openolt adapter drives
// it, against vpai's loopback.
//
// SPDX-License-Identifier: Apache-2.0
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>

#include "agent.h"

#include <vpai_ext.h>

namespace {

namespace oo = ::openolt;
namespace tp = ::tech_profile;
using namespace std::chrono_literals;

std::string hex(const uint8_t* p, std::size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < n; ++i) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}

class OpenOlt : public ::testing::Test {
protected:
    void SetUp() override {
        pai::openolt::Options opt;
        opt.config = {{"transport", "loopback"},      {"loopback.onus", "2"},
                      {"loopback.sn_interval_ms", "50"}, {"beacon_ms", "200"},
                      {"dba_cycle_ms", "100"},        {"step_timeout_ms", "300"},
                      {"discovery_holdoff_ms", "500"}, {"omci.format", "g988"}};
        opt.pon_ports = 1;
        std::string error;
        agent_ = pai::openolt::Agent::create(opt, &error);
        ASSERT_TRUE(agent_) << error;
        int port = 0;
        grpc::ServerBuilder b;
        b.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
        b.RegisterService(agent_.get());
        server_ = b.BuildAndStart();
        ASSERT_TRUE(server_);
        stub_ = oo::Openolt::NewStub(
            grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));
    }

    void TearDown() override {
        if (agent_) agent_->stop();
        if (server_) server_->Shutdown();
        if (reader_.joinable()) reader_.join();
        server_.reset();
        agent_.reset();
    }

    void enable_indications() {
        stream_ctx_ = std::make_unique<grpc::ClientContext>();
        auto stream = std::shared_ptr<grpc::ClientReader<oo::Indication>>(
            stub_->EnableIndication(stream_ctx_.get(), oo::Empty{}));
        reader_ = std::thread([this, stream] {
            oo::Indication ind;
            while (stream->Read(&ind)) {
                std::lock_guard lk(m_);
                inds_.push_back(ind);
                cv_.notify_all();
            }
            stream->Finish();
        });
    }

    // Takes the first queued indication matching `pred`, waiting up to `timeout`.
    std::optional<oo::Indication> next(const std::function<bool(const oo::Indication&)>& pred,
                                       std::chrono::milliseconds timeout = 10s) {
        std::unique_lock lk(m_);
        std::optional<oo::Indication> out;
        cv_.wait_for(lk, timeout, [&] {
            for (auto it = inds_.begin(); it != inds_.end(); ++it) {
                if (pred(*it)) {
                    out = *it;
                    inds_.erase(it);
                    return true;
                }
            }
            return false;
        });
        return out;
    }

    template <class Req, class Resp = oo::Empty>
    grpc::Status call(grpc::Status (oo::Openolt::Stub::*rpc)(grpc::ClientContext*, const Req&, Resp*), const Req& req,
                      Resp* resp = nullptr) {
        grpc::ClientContext ctx;
        Resp tmp;
        return (stub_.get()->*rpc)(&ctx, req, resp ? resp : &tmp);
    }

    // Enables indications and activates the first discovered ONU as ONU-ID 1.
    oo::Onu bring_up_onu() {
        enable_indications();
        auto disc = next([](auto& i) { return i.has_onu_disc_ind(); });
        EXPECT_TRUE(disc);
        oo::Onu onu;
        onu.set_intf_id(0);
        onu.set_onu_id(1);
        if (!disc) return onu;
        *onu.mutable_serial_number() = disc->onu_disc_ind().serial_number();
        EXPECT_TRUE(call(&oo::Openolt::Stub::ActivateOnu, onu).ok());
        auto up = next([](auto& i) { return i.has_onu_ind() && i.onu_ind().oper_state() == "up"; });
        EXPECT_TRUE(up);
        if (up) EXPECT_EQ(up->onu_ind().onu_id(), 1u);
        return onu;
    }

    // A vpai test hook command (VPAI_OLT_ATTR_INJECT_COMMAND).
    void inject(const std::string& cmd) {
        pai_attribute_t a{};
        a.id = VPAI_OLT_ATTR_INJECT_COMMAND;
        a.value.u8list.count = static_cast<uint32_t>(cmd.size());
        a.value.u8list.list = reinterpret_cast<uint8_t*>(const_cast<char*>(cmd.data()));
        ASSERT_EQ(pai_set_custom(agent_->handle(), pai_olt(agent_->handle()), &a, PAI_VALUE_U8LIST),
                  PAI_STATUS_SUCCESS);
    }

    std::unique_ptr<pai::openolt::Agent> agent_;
    std::unique_ptr<grpc::Server> server_;
    std::unique_ptr<oo::Openolt::Stub> stub_;
    std::unique_ptr<grpc::ClientContext> stream_ctx_;
    std::thread reader_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<oo::Indication> inds_;
};

tp::TrafficSchedulers schedulers(uint32_t alloc_id) {
    tp::TrafficSchedulers s;
    s.set_intf_id(0);
    s.set_onu_id(1);
    s.set_uni_id(0);
    auto* ts = s.add_traffic_scheds();
    ts->set_direction(tp::UPSTREAM);
    ts->set_alloc_id(alloc_id);
    ts->set_tech_profile_id(64);
    ts->mutable_scheduler()->set_additional_bw(tp::AdditionalBW_BestEffort);
    ts->mutable_traffic_shaping_info()->set_cir(10000);
    ts->mutable_traffic_shaping_info()->set_pir(100000);
    return s;
}

tp::TrafficQueues queues(uint32_t gem_id) {
    tp::TrafficQueues q;
    q.set_intf_id(0);
    q.set_onu_id(1);
    q.set_uni_id(0);
    q.set_tech_profile_id(64);
    for (auto dir : {tp::UPSTREAM, tp::DOWNSTREAM}) {
        auto* t = q.add_traffic_queues();
        t->set_direction(dir);
        t->set_gemport_id(gem_id);
    }
    return q;
}

oo::Flow flow(uint64_t id, const char* type, uint32_t gem_id) {
    oo::Flow f;
    f.set_access_intf_id(0);
    f.set_onu_id(1);
    f.set_uni_id(0);
    f.set_flow_id(id);
    f.set_flow_type(type);
    f.set_gemport_id(static_cast<int32_t>(gem_id));
    f.set_priority(1000);
    return f;
}

TEST(OmciPayload, DecodesHexTextAndPassesBinaryThrough) {
    EXPECT_EQ(pai::openolt::omci_payload("80014f0a"), (std::vector<uint8_t>{0x80, 0x01, 0x4f, 0x0a}));
    std::string raw("\x80\x01\x4f", 3);
    EXPECT_EQ(pai::openolt::omci_payload(raw), (std::vector<uint8_t>{0x80, 0x01, 0x4f}));
    EXPECT_EQ(pai::openolt::omci_payload("abc").size(), 3u);  // odd length: not hex
}

TEST(DeviceId, DerivedMacIsStablePerConfiguration) {
    pai::openolt::Options a, b;
    a.config = {{"olt_id", "olt-1"}};
    b.config = {{"olt_id", "olt-2"}};
    EXPECT_TRUE(pai::openolt::is_mac(pai::openolt::derive_mac(a)));
    EXPECT_EQ(pai::openolt::derive_mac(a), pai::openolt::derive_mac(a));
    EXPECT_NE(pai::openolt::derive_mac(a), pai::openolt::derive_mac(b));
    EXPECT_EQ(pai::openolt::derive_mac(a).substr(0, 3), "02:");
    EXPECT_FALSE(pai::openolt::is_mac("pai-olt-1"));
}

TEST_F(OpenOlt, ReportsDeviceAndInterfaces) {
    enable_indications();
    auto olt = next([](auto& i) { return i.has_olt_ind(); });
    ASSERT_TRUE(olt);
    EXPECT_EQ(olt->olt_ind().oper_state(), "up");
    EXPECT_TRUE(next([](auto& i) { return i.has_intf_oper_ind() && i.intf_oper_ind().type() == "nni"; }));
    EXPECT_TRUE(next([](auto& i) {
        return i.has_intf_oper_ind() && i.intf_oper_ind().type() == "pon" && i.intf_oper_ind().oper_state() == "up";
    }));

    oo::DeviceInfo info;
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetDeviceInfo, oo::Empty{}, &info).ok());
    EXPECT_FALSE(info.vendor().empty());
    EXPECT_TRUE(pai::openolt::is_mac(info.device_id())) << info.device_id();
    EXPECT_EQ(info.pon_ports(), 1u);
    EXPECT_TRUE(info.previously_connected());
    ASSERT_EQ(info.ranges_size(), 1);
    EXPECT_EQ(info.ranges(0).technology(), "XGS-PON");
    EXPECT_EQ(info.ranges(0).pools_size(), 4);

    oo::Heartbeat a, b;
    ASSERT_TRUE(call(&oo::Openolt::Stub::HeartbeatCheck, oo::Empty{}, &a).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::HeartbeatCheck, oo::Empty{}, &b).ok());
    EXPECT_EQ(a.heartbeat_signature(), b.heartbeat_signature());

    oo::Interface pon;
    pon.set_intf_id(0);
    oo::PonIntfInfo pinfo;
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetPonInterfaceInfo, pon, &pinfo).ok());
    EXPECT_EQ(pinfo.state(), oo::PonIntfInfo::ACTIVE_WORKING);
    ASSERT_TRUE(call(&oo::Openolt::Stub::DisablePonIf, pon).ok());
    EXPECT_TRUE(next([](auto& i) {
        return i.has_intf_oper_ind() && i.intf_oper_ind().type() == "pon" && i.intf_oper_ind().oper_state() == "down";
    }));
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetPonInterfaceInfo, pon, &pinfo).ok());
    EXPECT_EQ(pinfo.state(), oo::PonIntfInfo::DISABLED);
    pon.set_intf_id(7);
    EXPECT_EQ(call(&oo::Openolt::Stub::EnablePonIf, pon).error_code(), grpc::StatusCode::NOT_FOUND);
}

TEST_F(OpenOlt, ActivatesOnuAndRelaysOmci) {
    auto onu = bring_up_onu();

    // MIB reset, hex-encoded as VOLTHA's adapter sends it.
    uint8_t frame[44] = {0x80, 0x01, 0x4F, 0x0A, 0x00, 0x02};
    frame[43] = 0x28;
    oo::OmciMsg msg;
    msg.set_intf_id(0);
    msg.set_onu_id(1);
    msg.set_pkt(hex(frame, sizeof frame));
    ASSERT_TRUE(call(&oo::Openolt::Stub::OmciMsgOut, msg).ok());
    auto rsp = next([](auto& i) { return i.has_omci_ind(); });
    ASSERT_TRUE(rsp);
    const auto& pkt = rsp->omci_ind().pkt();
    ASSERT_GE(pkt.size(), 40u);
    EXPECT_EQ(static_cast<uint8_t>(pkt[0]), 0x80);
    EXPECT_EQ(static_cast<uint8_t>(pkt[1]), 0x01);
    EXPECT_EQ(static_cast<uint8_t>(pkt[2]), 0x2F);  // AR cleared, AK set, MIB reset

    oo::OnuInfo info;
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetOnuInfo, onu, &info).ok());
    EXPECT_EQ(info.state(), oo::OnuInfo::ACTIVE);
    oo::OnuStatistics stats;
    auto sst = call(&oo::Openolt::Stub::GetOnuStatistics, onu, &stats);
    ASSERT_TRUE(sst.ok()) << sst.error_message();
    EXPECT_GT(stats.rx_omci(), 0u);

    ASSERT_TRUE(call(&oo::Openolt::Stub::DeactivateOnu, onu).ok());
    auto down = next([](auto& i) { return i.has_onu_ind() && i.onu_ind().oper_state() == "down"; });
    ASSERT_TRUE(down);
    EXPECT_EQ(down->onu_ind().admin_state(), "down");
    ASSERT_TRUE(call(&oo::Openolt::Stub::ActivateOnu, onu).ok());
    EXPECT_TRUE(next([](auto& i) { return i.has_onu_ind() && i.onu_ind().oper_state() == "up"; }));
}

TEST_F(OpenOlt, DisabledOnuStaysDownUntilEnabled) {
    auto onu = bring_up_onu();
    oo::InterfaceOnuSerialNumberOnuId req;
    req.mutable_intf_id_serial_num()->set_intf_id(0);
    *req.mutable_intf_id_serial_num()->mutable_onu_serial_number() = onu.serial_number();
    req.set_onu_id(1);
    ASSERT_TRUE(call(&oo::Openolt::Stub::DisableOnu, req).ok());
    auto dis = next([](auto& i) { return i.has_onu_disabled_ind(); });
    ASSERT_TRUE(dis);
    EXPECT_EQ(dis->onu_disabled_ind().onu_id(), 1u);
    EXPECT_EQ(dis->onu_disabled_ind().serial_number().vendor_id(), onu.serial_number().vendor_id());
    EXPECT_TRUE(next([](auto& i) { return i.has_onu_ind() && i.onu_ind().oper_state() == "down"; }));
    oo::OnuInfo info;
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetOnuInfo, onu, &info).ok());
    EXPECT_EQ(info.state(), oo::OnuInfo::DISABLED);
    EXPECT_EQ(info.losi(), oo::OFF);
    EXPECT_FALSE(next([](auto& i) { return i.has_onu_ind() && i.onu_ind().oper_state() == "up"; }, 1s));

    oo::InterfaceOnuSerialNumber by_sn;
    by_sn.set_intf_id(0);
    *by_sn.mutable_onu_serial_number() = onu.serial_number();
    ASSERT_TRUE(call(&oo::Openolt::Stub::EnableOnuSerialNumber, by_sn).ok());
    EXPECT_TRUE(next([](auto& i) { return i.has_onu_enabled_ind(); }));
    EXPECT_TRUE(next([](auto& i) { return i.has_onu_ind() && i.onu_ind().oper_state() == "up"; }));

    by_sn.mutable_onu_serial_number()->set_vendor_id("ZZZZ");
    EXPECT_EQ(call(&oo::Openolt::Stub::DisableOnuSerialNumber, by_sn).error_code(), grpc::StatusCode::NOT_FOUND);
}

TEST_F(OpenOlt, ProvisionsTechProfileAndFlows) {
    auto onu = bring_up_onu();
    oo::DeviceInfo info;
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetDeviceInfo, oo::Empty{}, &info).ok());
    uint32_t alloc = 0, gem = 0;
    for (const auto& p : info.ranges(0).pools()) {
        if (p.type() == oo::DeviceInfo_DeviceResourceRanges_Pool::ALLOC_ID) alloc = p.start();
        if (p.type() == oo::DeviceInfo_DeviceResourceRanges_Pool::GEMPORT_ID) gem = p.start();
    }

    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficSchedulers, schedulers(alloc)).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficSchedulers, schedulers(alloc)).ok());  // idempotent
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficQueues, queues(gem)).ok());

    // Traps to the host become PAI traps on the GEM port.
    auto trap = flow(1, "upstream", gem);
    trap.mutable_classifier()->set_eth_type(0x888e);
    trap.mutable_action()->mutable_cmd()->set_trap_to_host(true);
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowAdd, trap).ok());
    auto dhcp = trap;
    dhcp.set_flow_id(10);
    dhcp.mutable_classifier()->set_eth_type(0x0800);
    dhcp.mutable_classifier()->set_ip_proto(17);
    dhcp.mutable_classifier()->set_src_port(68);
    dhcp.mutable_classifier()->set_dst_port(67);
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowAdd, dhcp).ok());
    auto igmp = trap;
    igmp.set_flow_id(11);
    igmp.mutable_classifier()->set_eth_type(0x0800);
    igmp.mutable_classifier()->set_ip_proto(2);
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowAdd, igmp).ok());

    auto up = flow(2, "upstream", gem);
    up.mutable_classifier()->set_o_vid(10);
    up.mutable_classifier()->set_pkt_tag_type("single_tag");
    up.mutable_action()->mutable_cmd()->set_translate_outer_tag(true);
    up.mutable_action()->set_o_vid(101);
    auto st = call(&oo::Openolt::Stub::FlowAdd, up);
    ASSERT_TRUE(st.ok()) << st.error_message();

    auto down = flow(2, "downstream", gem);
    down.mutable_classifier()->set_o_vid(101);
    down.mutable_classifier()->set_pkt_tag_type("single_tag");
    down.mutable_action()->mutable_cmd()->set_translate_outer_tag(true);
    down.mutable_action()->set_o_vid(10);
    st = call(&oo::Openolt::Stub::FlowAdd, down);
    ASSERT_TRUE(st.ok()) << st.error_message();

    auto mac = down;  // MAC forwarding is the switch's
    mac.set_flow_id(5);
    mac.mutable_classifier()->set_dst_mac(std::string("\x02\x00\x00\x00\x00\x01", 6));
    EXPECT_EQ(call(&oo::Openolt::Stub::FlowAdd, mac).error_code(), grpc::StatusCode::UNIMPLEMENTED);

    auto bad = flow(4, "upstream", gem + 100);
    EXPECT_EQ(call(&oo::Openolt::Stub::FlowAdd, bad).error_code(), grpc::StatusCode::NOT_FOUND);

    oo::OnuPacket gq;
    gq.set_intf_id(0);
    gq.set_onu_id(1);
    gq.set_gemport_id(gem);
    oo::GemPortStatistics gs;
    auto gst = call(&oo::Openolt::Stub::GetGemPortStatistics, gq, &gs);
    ASSERT_TRUE(gst.ok()) << gst.error_message();
    EXPECT_EQ(gs.onu_id(), 1u);

    // The GEM port still carries flows, the T-CONT still a GEM port.
    EXPECT_EQ(call(&oo::Openolt::Stub::RemoveTrafficQueues, queues(gem)).error_code(),
              grpc::StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(call(&oo::Openolt::Stub::RemoveTrafficSchedulers, schedulers(alloc)).error_code(),
              grpc::StatusCode::FAILED_PRECONDITION);
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowRemove, up).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowRemove, up).ok());  // already gone

    // DeleteOnu tears down what is left: the downstream flow, GEM, T-CONT.
    ASSERT_TRUE(call(&oo::Openolt::Stub::DeleteOnu, onu).ok());
    oo::OnuInfo oi;
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetOnuInfo, onu, &oi).ok());
    EXPECT_EQ(oi.state(), oo::OnuInfo::NOT_CONFIGURED);
    EXPECT_EQ(call(&oo::Openolt::Stub::GetGemPortStatistics, gq, &gs).error_code(), grpc::StatusCode::NOT_FOUND);

    // Everything was released: the same IDs provision again.
    ASSERT_TRUE(call(&oo::Openolt::Stub::ActivateOnu, onu).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficSchedulers, schedulers(alloc)).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficQueues, queues(gem)).ok());
}

TEST_F(OpenOlt, DownstreamQueuesAndFlowsWaitForTheTcont) {
    auto onu = bring_up_onu();
    const uint32_t alloc = 1024, gem = 1024;
    auto down = flow(1, "downstream", gem);
    down.mutable_classifier()->set_o_vid(101);
    down.mutable_classifier()->set_pkt_tag_type("single_tag");
    down.mutable_action()->mutable_cmd()->set_translate_outer_tag(true);
    down.mutable_action()->set_o_vid(10);

    // Queues and a flow ahead of the upstream scheduler are accepted...
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficQueues, queues(gem)).ok());
    auto st = call(&oo::Openolt::Stub::FlowAdd, down);
    ASSERT_TRUE(st.ok()) << st.error_message();
    oo::OnuPacket gq;
    gq.set_intf_id(0);
    gq.set_onu_id(1);
    gq.set_gemport_id(gem);
    oo::GemPortStatistics gs;
    EXPECT_EQ(call(&oo::Openolt::Stub::GetGemPortStatistics, gq, &gs).error_code(), grpc::StatusCode::NOT_FOUND);

    // ...and programmed with the T-CONT: the GEM port then carries the flow.
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficSchedulers, schedulers(alloc)).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetGemPortStatistics, gq, &gs).ok());
    EXPECT_EQ(call(&oo::Openolt::Stub::RemoveTrafficQueues, queues(gem)).error_code(),
              grpc::StatusCode::FAILED_PRECONDITION);
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowRemove, down).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::RemoveTrafficQueues, queues(gem)).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::RemoveTrafficSchedulers, schedulers(alloc)).ok());

    // A flow removed while still waiting is gone for good.
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficQueues, queues(gem)).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowAdd, down).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowRemove, down).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficSchedulers, schedulers(alloc)).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::RemoveTrafficQueues, queues(gem)).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::DeleteOnu, onu).ok());
}

// A group member is a PON interface and its multicast GEM port; a multicast
// flow on the group puts a downstream flow on that GEM port.
TEST_F(OpenOlt, MulticastGroupsUseTheMulticastGemPortOfEachPon) {
    auto onu = bring_up_onu();
    const uint32_t alloc = 1024, gem = 1024, mc_gem = 4069;
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficSchedulers, schedulers(alloc)).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficQueues, queues(gem)).ok());
    const auto group = [](oo::Group::GroupMembersCommand cmd, bool member) {
        oo::Group g;
        g.set_group_id(1);
        g.set_command(cmd);
        g.mutable_action()->mutable_cmd()->set_remove_outer_tag(true);
        if (member) {
            auto* m = g.add_members();
            m->set_interface_id(0);
            m->set_interface_type(oo::GroupMember::PON);
            m->set_gem_port_id(mc_gem);
        }
        return g;
    };
    ASSERT_TRUE(call(&oo::Openolt::Stub::PerformGroupOperation, group(oo::Group::SET_MEMBERS, false)).ok());
    oo::Flow mc;
    mc.set_flow_id(7);
    mc.set_flow_type("multicast");
    mc.set_group_id(1);
    mc.set_priority(1000);
    mc.mutable_classifier()->set_o_vid(4000);
    mc.mutable_classifier()->set_pkt_tag_type("single_tag");
    auto st = call(&oo::Openolt::Stub::FlowAdd, mc);
    ASSERT_TRUE(st.ok()) << st.error_message();
    st = call(&oo::Openolt::Stub::PerformGroupOperation, group(oo::Group::ADD_MEMBERS, true));
    ASSERT_TRUE(st.ok()) << st.error_message();

    // The multicast GEM port holds its ID on the PON, its flow VID 4000.
    auto down = flow(8, "downstream", gem);
    down.mutable_classifier()->set_o_vid(4000);
    down.mutable_classifier()->set_pkt_tag_type("single_tag");
    down.mutable_action()->mutable_cmd()->set_remove_outer_tag(true);
    EXPECT_EQ(call(&oo::Openolt::Stub::FlowAdd, down).error_code(), grpc::StatusCode::ALREADY_EXISTS);
    EXPECT_EQ(call(&oo::Openolt::Stub::CreateTrafficQueues, queues(mc_gem)).error_code(),
              grpc::StatusCode::ALREADY_EXISTS);

    // Without members the PON has neither.
    ASSERT_TRUE(call(&oo::Openolt::Stub::PerformGroupOperation, group(oo::Group::REMOVE_MEMBERS, true)).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowAdd, down).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowRemove, down).ok());

    // DeleteGroup and FlowRemove release them too.
    ASSERT_TRUE(call(&oo::Openolt::Stub::PerformGroupOperation, group(oo::Group::SET_MEMBERS, true)).ok());
    EXPECT_EQ(call(&oo::Openolt::Stub::FlowAdd, down).error_code(), grpc::StatusCode::ALREADY_EXISTS);
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowRemove, mc).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowAdd, down).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowRemove, down).ok());
    oo::Group del;
    del.set_group_id(1);
    ASSERT_TRUE(call(&oo::Openolt::Stub::DeleteGroup, del).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficQueues, queues(mc_gem)).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::DeleteOnu, onu).ok());
}

// Frames lifted by a trap flow come back as PacketIndications with what the
// adapter needs to find the logical port; OnuPacketOut sends on a GEM port.
TEST_F(OpenOlt, TrapFlowsLiftFramesAndPacketOutReachesTheGemPort) {
    auto onu = bring_up_onu();
    const uint32_t alloc = 1024, gem = 1024;
    // The trap may arrive before its GEM port can be created.
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficQueues, queues(gem)).ok());
    auto eapol = flow(7, "upstream", gem);
    eapol.mutable_classifier()->set_eth_type(0x888e);
    eapol.mutable_classifier()->set_o_vid(4091);
    eapol.mutable_classifier()->set_pkt_tag_type("single_tag");
    eapol.mutable_action()->mutable_cmd()->set_trap_to_host(true);
    eapol.set_cookie(0xC0FFEE);
    eapol.set_port_no(16);
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowAdd, eapol).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficSchedulers, schedulers(alloc)).ok());
    // From the NNI: no backend lifts uplink frames here; the switch's.
    auto nni = flow(8, "downstream", 0);
    nni.set_access_intf_id(-1);
    nni.set_onu_id(-1);
    nni.set_uni_id(-1);
    nni.set_network_intf_id(0);
    nni.mutable_classifier()->set_eth_type(0x88cc);
    nni.mutable_action()->mutable_cmd()->set_trap_to_host(true);
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowAdd, nni).ok());
    // A replicated flow traps on each of its GEM ports.
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficQueues, queues(1025)).ok());
    auto dhcp = flow(10, "upstream", 0);
    dhcp.set_gemport_id(-1);
    dhcp.set_replicate_flow(true);
    (*dhcp.mutable_pbit_to_gemport())[0] = gem;
    (*dhcp.mutable_pbit_to_gemport())[1] = 1025;
    dhcp.mutable_classifier()->set_eth_type(0x0800);
    dhcp.mutable_classifier()->set_ip_proto(17);
    dhcp.mutable_classifier()->set_src_port(68);
    dhcp.mutable_classifier()->set_dst_port(67);
    dhcp.mutable_action()->mutable_cmd()->set_trap_to_host(true);
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowAdd, dhcp).ok());
    EXPECT_EQ(call(&oo::Openolt::Stub::RemoveTrafficQueues, queues(1025)).error_code(),
              grpc::StatusCode::FAILED_PRECONDITION);
    ASSERT_TRUE(call(&oo::Openolt::Stub::FlowRemove, dhcp).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::RemoveTrafficQueues, queues(1025)).ok());
    auto none = flow(9, "upstream", gem);
    none.mutable_action()->mutable_cmd()->set_trap_to_host(true);
    EXPECT_EQ(call(&oo::Openolt::Stub::FlowAdd, none).error_code(), grpc::StatusCode::UNIMPLEMENTED);

    // EAPOL-Start tagged 4091, then an untagged one the trap does not match.
    const std::string tagged = "0180c200000302000000000181000ffb888e01010000" + std::string(84, '0');
    const std::string untagged = "0180c2000003020000000001888e01010000" + std::string(84, '0');
    for (const auto& f : {untagged, tagged}) {
        inject(R"({"kind":"onu_send_packet","pon":0,"onu":1,"params":{"gem":1024,"frame":")" + f + R"("}})");
    }
    auto pkt = next([](auto& i) { return i.has_pkt_ind(); });
    ASSERT_TRUE(pkt);
    const auto& pi = pkt->pkt_ind();
    EXPECT_EQ(pi.intf_type(), "pon");
    EXPECT_EQ(pi.intf_id(), 0u);
    EXPECT_EQ(pi.onu_id(), 1u);
    EXPECT_EQ(pi.uni_id(), 0u);
    EXPECT_EQ(pi.gemport_id(), gem);
    EXPECT_EQ(pi.flow_id(), 7u);
    EXPECT_EQ(pi.cookie(), 0xC0FFEEu);
    EXPECT_EQ(pi.port_no(), 16u);
    ASSERT_EQ(pi.pkt().size(), 64u);
    EXPECT_EQ(static_cast<uint8_t>(pi.pkt()[16]), 0x88);
    EXPECT_FALSE(next([](auto& i) { return i.has_pkt_ind(); }, 500ms));

    oo::OnuPacket out;
    out.set_intf_id(0);
    out.set_onu_id(1);
    out.set_gemport_id(gem);
    out.set_pkt(pi.pkt());
    ASSERT_TRUE(call(&oo::Openolt::Stub::OnuPacketOut, out).ok());
    oo::GemPortStatistics gs;
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetGemPortStatistics, out, &gs).ok());
    EXPECT_EQ(gs.tx_packets(), 1u);

    // The PON port sums its GEM ports; the T-CONT's upstream bytes are its GEM port's.
    oo::Interface pon;
    pon.set_intf_id(0);
    common::PortStatistics ps;
    auto pst = call(&oo::Openolt::Stub::GetPonPortStatistics, pon, &ps);
    ASSERT_TRUE(pst.ok()) << pst.error_message();
    EXPECT_EQ(ps.intf_id(), 2u << 28);
    EXPECT_EQ(ps.tx_frames(), gs.tx_packets());
    EXPECT_EQ(ps.tx_bytes(), gs.tx_bytes());
    EXPECT_EQ(ps.rx_bytes(), gs.rx_bytes());
    oo::OnuPacket aq;
    aq.set_intf_id(0);
    aq.set_alloc_id(alloc);
    oo::OnuAllocIdStatistics as;
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetAllocIdStatistics, aq, &as).ok());
    EXPECT_EQ(as.allocid(), alloc);
    EXPECT_EQ(as.rxbytes(), gs.rx_bytes());
    aq.set_alloc_id(alloc + 1);
    EXPECT_EQ(call(&oo::Openolt::Stub::GetAllocIdStatistics, aq, &as).error_code(), grpc::StatusCode::NOT_FOUND);
    // Without a switch there are no NNI counters.
    oo::Interface nni_if;
    EXPECT_EQ(call(&oo::Openolt::Stub::GetNniPortStatistics, nni_if, &ps).error_code(),
              grpc::StatusCode::UNIMPLEMENTED);
    ASSERT_TRUE(call(&oo::Openolt::Stub::CollectStatistics, oo::Empty{}).ok());
    auto ind = next([](auto& i) { return i.has_port_stats(); });
    ASSERT_TRUE(ind);
    EXPECT_EQ(ind->port_stats().intf_id(), 2u << 28);
    EXPECT_EQ(ind->port_stats().tx_frames(), 1u);
    out.set_onu_id(2);
    EXPECT_EQ(call(&oo::Openolt::Stub::OnuPacketOut, out).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    out.set_gemport_id(gem + 1);
    EXPECT_EQ(call(&oo::Openolt::Stub::OnuPacketOut, out).error_code(), grpc::StatusCode::NOT_FOUND);
    oo::UplinkPacket up;
    up.set_pkt(pi.pkt());
    EXPECT_EQ(call(&oo::Openolt::Stub::UplinkPacketOut, up).error_code(), grpc::StatusCode::UNIMPLEMENTED);

    // The trap holds the GEM port until its flow is gone; DeleteOnu clears both.
    EXPECT_EQ(call(&oo::Openolt::Stub::RemoveTrafficQueues, queues(gem)).error_code(),
              grpc::StatusCode::FAILED_PRECONDITION);
    ASSERT_TRUE(call(&oo::Openolt::Stub::DeleteOnu, onu).ok());
}

TEST_F(OpenOlt, RejectsUnknownTargets) {
    enable_indications();
    oo::Onu onu;
    onu.set_intf_id(5);
    onu.set_onu_id(1);
    onu.mutable_serial_number()->set_vendor_id("ABCD");
    onu.mutable_serial_number()->set_vendor_specific(std::string("\x00\x00\x00\x01", 4));
    EXPECT_EQ(call(&oo::Openolt::Stub::ActivateOnu, onu).error_code(), grpc::StatusCode::NOT_FOUND);
    onu.set_intf_id(0);
    onu.set_onu_id(5000);
    EXPECT_EQ(call(&oo::Openolt::Stub::ActivateOnu, onu).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    onu.mutable_serial_number()->set_vendor_id("AB");
    onu.set_onu_id(1);
    EXPECT_EQ(call(&oo::Openolt::Stub::ActivateOnu, onu).error_code(), grpc::StatusCode::INVALID_ARGUMENT);

    oo::OmciMsg msg;
    msg.set_intf_id(0);
    msg.set_onu_id(9);
    msg.set_pkt("00");
    EXPECT_EQ(call(&oo::Openolt::Stub::OmciMsgOut, msg).error_code(), grpc::StatusCode::NOT_FOUND);
    EXPECT_EQ(call(&oo::Openolt::Stub::DeleteOnu, onu).error_code(), grpc::StatusCode::NOT_FOUND);
}

TEST_F(OpenOlt, RebootClearsTheChipAndEndsTheStream) {
    auto onu = bring_up_onu();
    ASSERT_TRUE(call(&oo::Openolt::Stub::CreateTrafficSchedulers, schedulers(1024)).ok());
    ASSERT_TRUE(call(&oo::Openolt::Stub::Reboot, oo::Empty{}).ok());
    reader_.join();
    oo::OnuInfo info;
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetOnuInfo, onu, &info).ok());
    EXPECT_EQ(info.state(), oo::OnuInfo::NOT_CONFIGURED);
    oo::DeviceInfo dev;
    ASSERT_TRUE(call(&oo::Openolt::Stub::GetDeviceInfo, oo::Empty{}, &dev).ok());
    EXPECT_FALSE(dev.previously_connected());

    // Comes back like a freshly booted OLT: same ONU, same IDs.
    {
        std::lock_guard lk(m_);
        inds_.clear();
    }
    bring_up_onu();
    EXPECT_TRUE(call(&oo::Openolt::Stub::CreateTrafficSchedulers, schedulers(1024)).ok());
}

TEST_F(OpenOlt, DisableOltTakesPonPortsDown) {
    enable_indications();
    ASSERT_TRUE(next([](auto& i) {
        return i.has_intf_oper_ind() && i.intf_oper_ind().type() == "pon" && i.intf_oper_ind().oper_state() == "up";
    }));
    ASSERT_TRUE(call(&oo::Openolt::Stub::DisableOlt, oo::Empty{}).ok());
    EXPECT_TRUE(next([](auto& i) { return i.has_olt_ind() && i.olt_ind().oper_state() == "down"; }));
    EXPECT_TRUE(next([](auto& i) {
        return i.has_intf_oper_ind() && i.intf_oper_ind().type() == "pon" && i.intf_oper_ind().oper_state() == "down";
    }));
    ASSERT_TRUE(call(&oo::Openolt::Stub::ReenableOlt, oo::Empty{}).ok());
    EXPECT_TRUE(next([](auto& i) { return i.has_olt_ind() && i.olt_ind().oper_state() == "up"; }));
    EXPECT_TRUE(next([](auto& i) {
        return i.has_intf_oper_ind() && i.intf_oper_ind().type() == "pon" && i.intf_oper_ind().oper_state() == "up";
    }));
}

}  // namespace
