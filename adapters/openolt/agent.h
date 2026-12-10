// OpenOLT gRPC service (voltha-protos openolt.proto) over the PAI C API: the
// agent VOLTHA's openolt adapter talks to, with a PAI driver in place of the
// chip SDK.
//
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <pai/pai.h>

#include "voltha_protos/openolt.grpc.pb.h"

namespace pai::openolt {

struct Options {
    std::string driver = "vpai";
    std::vector<std::pair<std::string, std::string>> config;
    uint32_t pon_ports = 1;
    pai_pon_tech_t tech = PAI_PON_TECH_XGSPON;
    uint32_t nni_ports = 1;
    // DeviceInfo.device_id, the OLT's MAC address (VOLTHA derives the
    // OpenFlow datapath ID from it); empty: a locally administered MAC
    // derived from the driver and its configuration.
    std::string device_id;
    std::string serial_number;  // DeviceInfo.device_serial_number; device_id if empty
    // The switch behind the PON MAC, through SAI, for NNI traps and
    // UplinkPacketOut, and for subscriber traps on the PON ports it faces;
    // none when `library` is empty.
    struct SaiPort {
        uint32_t intf = 0;  // OpenOLT NNI or PON intf_id
        uint32_t lane = 0;  // a hardware lane of its SAI port
        std::string netdev; // host interface name; "nni<intf>" / "pon<intf>" if empty
    };
    struct Sai {
        std::string library;
        std::vector<std::pair<std::string, std::string>> profile;
        std::vector<SaiPort> nni;
        std::vector<SaiPort> pon;
    } sai;
    // Where subscriber traps are placed: the PON MAC (PAI traps) or the
    // switch on the ports of sai.pon, which tells GEM ports apart by the
    // internal tag the agent gives each. Auto: the PON MAC when the driver
    // has traps, else the switch.
    enum class SubscriberTraps { Auto, Pon, Switch } subscriber_traps = SubscriberTraps::Auto;
    // Replicate multicast in the switch (SAI L2MC): a multicast flow's
    // stream, entering on its NNI in the flow's VLAN to the flow's group
    // address, goes out of the sai.pon ports of the PON ports its group
    // has members on. Needs sai.nni and sai.pon.
    bool switch_multicast = false;
};

class Agent final : public ::openolt::Openolt::Service {
public:
    // Opens the driver and creates the PON ports (admin down until the first
    // EnableIndication). nullptr and *error on failure.
    static std::unique_ptr<Agent> create(const Options& options, std::string* error);
    ~Agent() override;

    // Ends indication streams and stops the event pump; call before the
    // gRPC server shuts down.
    void stop();

    // The driver handle, for driver extension attributes (test hooks).
    pai_handle_t* handle() const;

    using Empty = ::openolt::Empty;
    using Ctx = ::grpc::ServerContext;

    ::grpc::Status EnableIndication(Ctx*, const Empty*, ::grpc::ServerWriter<::openolt::Indication>*) override;
    ::grpc::Status DisableOlt(Ctx*, const Empty*, Empty*) override;
    ::grpc::Status ReenableOlt(Ctx*, const Empty*, Empty*) override;
    ::grpc::Status Reboot(Ctx*, const Empty*, Empty*) override;
    ::grpc::Status HeartbeatCheck(Ctx*, const Empty*, ::openolt::Heartbeat*) override;
    ::grpc::Status GetDeviceInfo(Ctx*, const Empty*, ::openolt::DeviceInfo*) override;
    ::grpc::Status EnablePonIf(Ctx*, const ::openolt::Interface*, Empty*) override;
    ::grpc::Status DisablePonIf(Ctx*, const ::openolt::Interface*, Empty*) override;
    ::grpc::Status GetPonInterfaceInfo(Ctx*, const ::openolt::Interface*, ::openolt::PonIntfInfo*) override;
    // Statistics. PortStatistics.intf_id is the adapter's port number
    // (NNI: 1 << 24 | intf, PON: 2 << 28 | intf). NNI counters are the
    // switch's and need sai.nni.
    ::grpc::Status CollectStatistics(Ctx*, const Empty*, Empty*) override;
    ::grpc::Status GetPonPortStatistics(Ctx*, const ::openolt::Interface*, ::common::PortStatistics*) override;
    ::grpc::Status GetNniPortStatistics(Ctx*, const ::openolt::Interface*, ::common::PortStatistics*) override;

    ::grpc::Status ActivateOnu(Ctx*, const ::openolt::Onu*, Empty*) override;
    ::grpc::Status DeactivateOnu(Ctx*, const ::openolt::Onu*, Empty*) override;
    ::grpc::Status DeleteOnu(Ctx*, const ::openolt::Onu*, Empty*) override;
    ::grpc::Status GetOnuInfo(Ctx*, const ::openolt::Onu*, ::openolt::OnuInfo*) override;
    ::grpc::Status GetOnuStatistics(Ctx*, const ::openolt::Onu*, ::openolt::OnuStatistics*) override;
    // ONU `disabled` (Disable_Serial_Number), answered with
    // OnuDisabledIndication / OnuEnabledIndication. By serial number: the
    // ONU object with it on that PON interface.
    ::grpc::Status DisableOnu(Ctx*, const ::openolt::InterfaceOnuSerialNumberOnuId*, Empty*) override;
    ::grpc::Status EnableOnu(Ctx*, const ::openolt::InterfaceOnuSerialNumberOnuId*, Empty*) override;
    ::grpc::Status DisableOnuSerialNumber(Ctx*, const ::openolt::InterfaceOnuSerialNumber*, Empty*) override;
    ::grpc::Status EnableOnuSerialNumber(Ctx*, const ::openolt::InterfaceOnuSerialNumber*, Empty*) override;
    ::grpc::Status OmciMsgOut(Ctx*, const ::openolt::OmciMsg*, Empty*) override;

    ::grpc::Status CreateTrafficSchedulers(Ctx*, const ::tech_profile::TrafficSchedulers*, Empty*) override;
    ::grpc::Status RemoveTrafficSchedulers(Ctx*, const ::tech_profile::TrafficSchedulers*, Empty*) override;
    ::grpc::Status CreateTrafficQueues(Ctx*, const ::tech_profile::TrafficQueues*, Empty*) override;
    ::grpc::Status RemoveTrafficQueues(Ctx*, const ::tech_profile::TrafficQueues*, Empty*) override;
    ::grpc::Status GetGemPortStatistics(Ctx*, const ::openolt::OnuPacket*, ::openolt::GemPortStatistics*) override;
    // Upstream bytes of the GEM ports on the T-CONT of alloc_id.
    ::grpc::Status GetAllocIdStatistics(Ctx*, const ::openolt::OnuPacket*, ::openolt::OnuAllocIdStatistics*) override;

    ::grpc::Status OnuPacketOut(Ctx*, const ::openolt::OnuPacket*, Empty*) override;
    ::grpc::Status UplinkPacketOut(Ctx*, const ::openolt::UplinkPacket*, Empty*) override;

    ::grpc::Status FlowAdd(Ctx*, const ::openolt::Flow*, Empty*) override;
    ::grpc::Status FlowRemove(Ctx*, const ::openolt::Flow*, Empty*) override;

    ::grpc::Status PerformGroupOperation(Ctx*, const ::openolt::Group*, Empty*) override;
    ::grpc::Status DeleteGroup(Ctx*, const ::openolt::Group*, Empty*) override;

private:
    struct Impl;
    explicit Agent(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Hex-decodes an OmciMsg payload when it is hex text (VOLTHA's adapter sends
// OMCI that way); anything else is taken as binary.
std::vector<uint8_t> omci_payload(const std::string& pkt);

// "aa:bb:cc:dd:ee:ff"
bool is_mac(const std::string& s);
// Stable locally administered unicast MAC for one driver instance.
std::string derive_mac(const Options& options);

}  // namespace pai::openolt
