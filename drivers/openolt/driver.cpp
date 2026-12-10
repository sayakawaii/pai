// PAI driver for an OLT running an OpenOLT agent (voltha-protos openolt.proto):
// the PAI object model in front of the agent's gRPC service, as a VOLTHA
// openolt adapter would drive it. Works with any OpenOLT agent, e.g. BBSim
// or pai-openolt-agent.
//
// Flows become FlowAdd flows on their GEM port, traps trap_to_host flows on
// their scope (a trap on the OLT, one per PON port), and frames come and go
// as PacketIndication and OnuPacketOut.
//
// What OpenOLT cannot express is reported as such: registration ID
// (password) authentication, key rotation control, PLOAM counters, the
// equalization delay, multicast GEM ports, internal tags, trap actions other
// than trap (copy, drop), MLD and ND traps, p-bit 0 and VID 0 matches,
// protection and warm restart.
//
// Configuration: address (host:port, default 127.0.0.1:9191),
// connect_timeout_ms (default 10000), rpc_timeout_ms (default 10000).
//
// SPDX-License-Identifier: Apache-2.0
#include <pai/drv/pai_drv.h>

#include <grpcpp/grpcpp.h>

#include "voltha_protos/openolt.grpc.pb.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace {

namespace oo = ::openolt;
namespace tp = ::tech_profile;
using Clock = std::chrono::steady_clock;

// --- Objects ---------------------------------------------------------------

struct PonPort {
    uint32_t index = 0;
    pai_pon_tech_t tech = PAI_PON_TECH_XGSPON;
    bool admin = false;
    pai_oper_status_t oper = PAI_OPER_STATUS_UNKNOWN;
    bool encryption = false;
    uint32_t keepalive_ms = 1000;
    uint32_t los_threshold = 4;
    uint32_t sf = 5;
    uint32_t sd = 9;
};

struct Onu {
    pai_serial_number_t sn{};
    uint16_t onu_id = 0;
    std::string password;
    bool admin = false;
    bool disabled = false;
    bool registered = false;  // ActivateOnu sent: the agent has it and what is under it
    pai_onu_state_t state = PAI_ONU_STATE_O1;
    pai_activation_fail_t last_fail = PAI_ACTIVATION_FAIL_NONE;
    std::set<pai_onu_alarm_t> raised;
    uint64_t activations = 0, los_events = 0, omci_tx = 0, omci_rx = 0;
};

struct DbaProfile {
    uint64_t fixed = 0, assured = 0, max = 0;
    uint32_t additional = PAI_DBA_ADDITIONAL_NONE;
};

struct Tcont {
    uint16_t alloc_id = 0;
    pai_object_id_t dba = PAI_NULL_OBJECT_ID;
    uint32_t tp_id = 0;  // tech profile instance standing for this T-CONT
    pai_tcont_state_t state = PAI_TCONT_STATE_PENDING;
};

struct GemPort {
    uint16_t gem_id = 0;
    uint32_t direction = PAI_GEM_DIRECTION_BIDIRECTIONAL;
    bool encrypted = false;
    uint64_t bridge_port = 0;
};

struct FlowRule {
    uint32_t direction = PAI_FLOW_DIRECTION_UPSTREAM;
    uint16_t outer = PAI_VLAN_ANY, inner = PAI_VLAN_ANY;
    uint8_t pcp = PAI_PCP_ANY;
    uint16_t ethertype = 0;
    uint32_t action = PAI_FLOW_VLAN_ACTION_NONE;
    uint16_t action_vid = 0;
    uint8_t action_pcp = PAI_PCP_ANY;
    uint32_t priority = 0;
    bool admin = true;
    uint32_t flow_id = 0;  // the agent's flow while installed

    bool same_classifier(const FlowRule& o) const {
        return direction == o.direction && outer == o.outer && inner == o.inner && pcp == o.pcp &&
               ethertype == o.ethertype && priority == o.priority;
    }
};

// A trap is one trap_to_host flow per PON port it covers.
struct TrapRule {
    uint32_t protocol = PAI_TRAP_PROTOCOL_EAPOL;
    uint16_t outer = PAI_VLAN_ANY;
    uint16_t ethertype = 0;
    uint8_t ip_protocol = 0;
    uint16_t l4_port = 0;
    uint32_t rate_pps = 0;
    bool admin = true;
    double tokens = 0;
    Clock::time_point refilled{};
    uint64_t packets = 0, rate_drops = 0;

    bool same_match(const TrapRule& o) const {
        return protocol == o.protocol && outer == o.outer && ethertype == o.ethertype &&
               ip_protocol == o.ip_protocol && l4_port == o.l4_port;
    }
};

struct Object {
    pai_object_type_t type = PAI_OBJECT_TYPE_NULL;
    pai_object_id_t parent = PAI_NULL_OBJECT_ID;
    std::variant<std::monostate, PonPort, Onu, DbaProfile, Tcont, GemPort, FlowRule, TrapRule> body;
};

constexpr uint16_t kMaxVid = 4094;

bool vid_ok(uint16_t v, bool untagged_ok) {
    return v <= kMaxVid || v == PAI_VLAN_ANY || (untagged_ok && v == PAI_VLAN_UNTAGGED);
}

bool pcp_ok(uint8_t p) { return p <= 7 || p == PAI_PCP_ANY; }

uint32_t port_no(uint32_t pon, uint16_t onu_id) { return pon << 16 | uint32_t{onu_id} << 4; }

pai_status_t from_grpc(const grpc::Status& s) {
    switch (s.error_code()) {
    case grpc::StatusCode::OK: return PAI_STATUS_SUCCESS;
    case grpc::StatusCode::INVALID_ARGUMENT: return PAI_STATUS_INVALID_PARAMETER;
    case grpc::StatusCode::NOT_FOUND: return PAI_STATUS_ITEM_NOT_FOUND;
    case grpc::StatusCode::ALREADY_EXISTS: return PAI_STATUS_ITEM_ALREADY_EXISTS;
    case grpc::StatusCode::UNIMPLEMENTED: return PAI_STATUS_NOT_SUPPORTED;
    case grpc::StatusCode::RESOURCE_EXHAUSTED: return PAI_STATUS_TABLE_FULL;
    case grpc::StatusCode::FAILED_PRECONDITION: return PAI_STATUS_OBJECT_IN_USE;
    case grpc::StatusCode::DEADLINE_EXCEEDED: return PAI_STATUS_TIMEOUT;
    default: return PAI_STATUS_FAILURE;
    }
}

std::optional<pai_pon_tech_t> tech_of(const std::string& name) {
    static const std::map<std::string, pai_pon_tech_t> m = {
        {"GPON", PAI_PON_TECH_GPON},       {"XGPON", PAI_PON_TECH_XGPON},   {"XG-PON", PAI_PON_TECH_XGPON},
        {"XGS-PON", PAI_PON_TECH_XGSPON},  {"XGSPON", PAI_PON_TECH_XGSPON}, {"NGPON2", PAI_PON_TECH_NGPON2},
        {"NG-PON2", PAI_PON_TECH_NGPON2},  {"50G-PON", PAI_PON_TECH_50GPON}};
    auto it = m.find(name);
    return it == m.end() ? std::nullopt : std::optional(it->second);
}

void set_sn(oo::SerialNumber* out, const pai_serial_number_t& sn) {
    out->set_vendor_id(std::string(reinterpret_cast<const char*>(sn.vendor_id), 4));
    out->set_vendor_specific(std::string(reinterpret_cast<const char*>(sn.vssn), 4));
}

std::optional<pai_serial_number_t> sn_of(const oo::SerialNumber& in) {
    if (in.vendor_id().size() != 4 || in.vendor_specific().size() != 4) return std::nullopt;
    pai_serial_number_t sn{};
    std::memcpy(sn.vendor_id, in.vendor_id().data(), 4);
    std::memcpy(sn.vssn, in.vendor_specific().data(), 4);
    return sn;
}

bool same_sn(const pai_serial_number_t& a, const pai_serial_number_t& b) { return std::memcmp(&a, &b, sizeof a) == 0; }

std::string hex(const uint8_t* data, uint32_t n) {
    static const char* d = "0123456789abcdef";
    std::string s(2 * std::size_t{n}, '0');
    for (uint32_t i = 0; i < n; ++i) {
        s[2 * i] = d[data[i] >> 4];
        s[2 * i + 1] = d[data[i] & 15];
    }
    return s;
}

void put_chars(pai_attribute_value_t& v, const std::string& s) {
    std::memset(v.chardata, 0, sizeof v.chardata);
    std::memcpy(v.chardata, s.data(), std::min(s.size(), sizeof v.chardata - 1));
}

// One notification, with the OMCI message or frame it may point into.
struct Note {
    pai_notification_t n{};
    std::string payload;

    void bind() {
        const auto* d = reinterpret_cast<const uint8_t*>(payload.data());
        const auto len = static_cast<uint32_t>(payload.size());
        if (n.type == PAI_NOTIFICATION_OMCI_RX) {
            n.data.omci_rx.data = d;
            n.data.omci_rx.length = len;
        } else if (n.type == PAI_NOTIFICATION_PACKET_RX) {
            n.data.packet_rx.data = d;
            n.data.packet_rx.length = len;
        }
    }
};

class Driver {
public:
    pai_status_t init(const pai_drv_init_t* init, pai_object_id_t* olt);
    void stop();

    pai_status_t create(pai_object_type_t type, pai_object_id_t parent, uint32_t n, const pai_attribute_t* a,
                        pai_object_id_t* oid);
    pai_status_t remove(pai_object_id_t oid);
    pai_status_t set(pai_object_id_t oid, const pai_attribute_t* a);
    pai_status_t get(pai_object_id_t oid, uint32_t n, pai_attribute_t* a);
    pai_status_t stats(pai_object_id_t oid, uint32_t n, const pai_stat_id_t* ids, uint64_t* out);
    pai_object_type_t type_of(pai_object_id_t oid);
    pai_status_t capability(pai_object_type_t type, pai_attr_id_t attr, pai_attr_capability_t* cap);
    pai_status_t omci_send(pai_object_id_t onu, const uint8_t* data, uint32_t n);
    pai_status_t packet_send(pai_object_id_t gem, const uint8_t* data, uint32_t n);

private:
    struct Range {
        uint32_t lo = 0, hi = 0;
    };

    template <class Fn>
    pai_status_t rpc(const char* what, Fn fn) {
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + rpc_timeout_);
        const auto st = fn(&ctx);
        if (!st.ok()) std::fprintf(stderr, "pai openolt driver: %s: %s\n", what, st.error_message().c_str());
        return from_grpc(st);
    }

    pai_object_id_t make_oid(pai_object_type_t t) { return (static_cast<uint64_t>(t) << 56) | next_++; }
    template <class T>
    T* body(pai_object_id_t oid) {
        auto it = objects_.find(oid);
        return it == objects_.end() ? nullptr : std::get_if<T>(&it->second.body);
    }
    bool has_children(pai_object_id_t oid) const {
        for (const auto& [id, o] : objects_)
            if (o.parent == oid) return true;
        return false;
    }
    PonPort& pon_of_onu(pai_object_id_t onu) { return *body<PonPort>(objects_.at(onu).parent); }
    pai_object_id_t onu_of_gem(pai_object_id_t gem) const { return objects_.at(objects_.at(gem).parent).parent; }
    // The PON port a PON port, ONU or GEM port is on.
    pai_object_id_t pon_of(pai_object_id_t oid) const {
        while (oid && objects_.at(oid).type != PAI_OBJECT_TYPE_PON_PORT) oid = objects_.at(oid).parent;
        return oid;
    }
    pai_object_id_t gem_by_id(pai_object_id_t pon, uint32_t gem_id) const;
    // Whether the ONU under an ONU, T-CONT, GEM port or flow is on the agent.
    bool registered(pai_object_id_t oid) const {
        while (oid && objects_.at(oid).type != PAI_OBJECT_TYPE_ONU) oid = objects_.at(oid).parent;
        return oid && std::get<Onu>(objects_.at(oid).body).registered;
    }
    pai_status_t register_onu(pai_object_id_t oid, Onu& u);

    pai_status_t create_pon(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o);
    pai_status_t create_onu(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o);
    pai_status_t create_dba(uint32_t n, const pai_attribute_t* a, Object& o);
    pai_status_t create_tcont(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o);
    pai_status_t create_gem(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o);
    pai_status_t create_flow(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o);
    pai_status_t create_trap(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o);

    oo::Flow data_flow(pai_object_id_t flow) const;
    pai_status_t flow_rpc(bool add, const oo::Flow& f);
    pai_status_t install_flow(pai_object_id_t oid, FlowRule& f);
    oo::Flow trap_flow(pai_object_id_t trap, uint32_t pon_index);
    pai_status_t sync_traps(std::optional<uint32_t> without_pon = std::nullopt);

    pai_status_t set_pon(pai_object_id_t oid, PonPort& p, const pai_attribute_t& a);
    pai_status_t set_onu(pai_object_id_t oid, Onu& u, const pai_attribute_t& a);
    pai_status_t onu_rpc(const char* what, pai_object_id_t oid, const Onu& u,
                         grpc::Status (oo::Openolt::Stub::*fn)(grpc::ClientContext*, const oo::Onu&, oo::Empty*));
    pai_status_t sn_rpc(bool disable, pai_object_id_t oid, const Onu& u);

    tp::TrafficSchedulers schedulers(pai_object_id_t tcont);
    tp::TrafficQueues queues(pai_object_id_t gem);

    void onu_state(pai_object_id_t oid, Onu& u, pai_onu_state_t to, std::vector<Note>& out);
    void alarm(pai_object_id_t oid, Onu& u, pai_onu_alarm_t which, const std::string& status, std::vector<Note>& out);
    Note note(pai_notification_type_t type, pai_object_id_t pon, pai_object_id_t object) const;
    void handle(const oo::Indication& ind);
    pai_object_id_t pon_by_index(uint32_t index) const;
    pai_object_id_t onu_by_id(pai_object_id_t pon, uint32_t onu_id) const;

    void post(std::function<void()> task);
    void deliver(std::vector<Note> notes);
    void run_worker();
    void run_reader();

    std::mutex m_;
    std::map<pai_object_id_t, Object> objects_;
    uint64_t next_ = 1;
    pai_object_id_t olt_ = PAI_NULL_OBJECT_ID;
    // OpenOLT flow IDs are 32 bits in PacketIndication.
    uint32_t next_flow_id_ = 1;
    std::map<std::pair<pai_object_id_t, uint32_t>, oo::Flow> trap_flows_;  // (trap, PON index)
    std::map<uint32_t, pai_object_id_t> trap_by_flow_;

    std::shared_ptr<grpc::Channel> channel_;
    std::unique_ptr<oo::Openolt::Stub> stub_;
    std::chrono::milliseconds rpc_timeout_{10000};
    oo::DeviceInfo info_;
    pai_pon_tech_t tech_ = PAI_PON_TECH_XGSPON;
    Range onu_ids_, alloc_ids_, gem_ids_;

    pai_notification_fn notify_ = nullptr;
    void* user_ = nullptr;

    std::mutex qm_;
    std::condition_variable qcv_;
    std::deque<std::function<void()>> tasks_;
    bool stopping_ = false;
    std::thread worker_, reader_;
    grpc::ClientContext stream_ctx_;
    std::unique_ptr<grpc::ClientReader<oo::Indication>> stream_;
};

// --- Lifecycle -------------------------------------------------------------

pai_status_t Driver::init(const pai_drv_init_t* init, pai_object_id_t* olt) {
    if (!init || !olt) return PAI_STATUS_INVALID_PARAMETER;
    if ((init->api_version >> 16) != PAI_API_VERSION_MAJOR) return PAI_STATUS_VERSION_MISMATCH;
    std::string address = "127.0.0.1:9191";
    long connect_ms = 10000;
    for (uint32_t i = 0; i < init->config_count; ++i) {
        const std::string k = init->config[i].key, v = init->config[i].value;
        if (k == "address") address = v;
        else if (k == "connect_timeout_ms") connect_ms = std::stol(v);
        else if (k == "rpc_timeout_ms") rpc_timeout_ = std::chrono::milliseconds(std::stol(v));
    }
    notify_ = init->notify;
    user_ = init->notify_user_data;

    channel_ = grpc::CreateChannel(address, grpc::InsecureChannelCredentials());
    if (!channel_->WaitForConnected(std::chrono::system_clock::now() + std::chrono::milliseconds(connect_ms))) {
        std::fprintf(stderr, "pai openolt driver: no OpenOLT agent at %s\n", address.c_str());
        return PAI_STATUS_FAILURE;
    }
    stub_ = oo::Openolt::NewStub(channel_);
    oo::Empty empty;
    if (auto rc = rpc("GetDeviceInfo", [&](auto* c) { return stub_->GetDeviceInfo(c, empty, &info_); })) return rc;

    std::string tech_name;
    for (const auto& r : info_.ranges()) {
        if (tech_name.empty()) tech_name = r.technology();
        for (const auto& p : r.pools()) {
            Range x{p.start(), p.end()};
            switch (p.type()) {
            case oo::DeviceInfo_DeviceResourceRanges_Pool::ONU_ID: onu_ids_ = x; break;
            case oo::DeviceInfo_DeviceResourceRanges_Pool::ALLOC_ID: alloc_ids_ = x; break;
            case oo::DeviceInfo_DeviceResourceRanges_Pool::GEMPORT_ID: gem_ids_ = x; break;
            default: break;
            }
        }
    }
    auto tech = tech_of(tech_name);
    if (!tech || onu_ids_.hi == 0 || alloc_ids_.hi == 0 || gem_ids_.hi == 0) {
        std::fprintf(stderr, "pai openolt driver: DeviceInfo has no usable technology and ID ranges\n");
        return PAI_STATUS_FAILURE;
    }
    tech_ = *tech;

    // The first indication is the OLT's: the agent has enabled the OLT. PON
    // ports stay disabled until PAI creates them.
    stream_ = stub_->EnableIndication(&stream_ctx_, empty);
    oo::Indication first;
    if (!stream_->Read(&first)) {
        std::fprintf(stderr, "pai openolt driver: EnableIndication: %s\n", stream_->Finish().error_message().c_str());
        return PAI_STATUS_FAILURE;
    }
    for (uint32_t i = 0; i < info_.pon_ports(); ++i) {
        oo::Interface intf;
        intf.set_intf_id(i);
        rpc("DisablePonIf", [&](auto* c) { return stub_->DisablePonIf(c, intf, &empty); });
    }

    olt_ = make_oid(PAI_OBJECT_TYPE_OLT);
    objects_[olt_] = Object{PAI_OBJECT_TYPE_OLT, PAI_NULL_OBJECT_ID, std::monostate{}};
    *olt = olt_;
    worker_ = std::thread([this] { run_worker(); });
    reader_ = std::thread([this] { run_reader(); });
    return PAI_STATUS_SUCCESS;
}

void Driver::stop() {
    {
        std::lock_guard lk(qm_);
        stopping_ = true;
    }
    qcv_.notify_all();
    if (stream_) stream_ctx_.TryCancel();
    if (reader_.joinable()) reader_.join();
    if (worker_.joinable()) worker_.join();
    // Leave the agent as PAI found it: no flows, no ONUs, PON ports down.
    std::lock_guard lk(m_);
    oo::Empty empty;
    for (const auto& [key, f] : trap_flows_) flow_rpc(false, f);
    trap_flows_.clear();
    for (const auto& [oid, o] : objects_)
        if (const auto* f = std::get_if<FlowRule>(&o.body); f && f->flow_id) flow_rpc(false, data_flow(oid));
    for (const auto& [oid, o] : objects_) {
        if (const auto* u = std::get_if<Onu>(&o.body); u && u->registered) {
            oo::Onu req;
            req.set_intf_id(body<PonPort>(o.parent)->index);
            req.set_onu_id(u->onu_id);
            set_sn(req.mutable_serial_number(), u->sn);
            rpc("DeleteOnu", [&](auto* c) { return stub_->DeleteOnu(c, req, &empty); });
        }
    }
    for (const auto& [oid, o] : objects_) {
        if (const auto* p = std::get_if<PonPort>(&o.body); p && p->admin) {
            oo::Interface intf;
            intf.set_intf_id(p->index);
            rpc("DisablePonIf", [&](auto* c) { return stub_->DisablePonIf(c, intf, &empty); });
        }
    }
}

void Driver::run_reader() {
    oo::Indication ind;
    while (stream_->Read(&ind)) post([this, ind] { handle(ind); });
    const auto st = stream_->Finish();
    std::lock_guard lk(qm_);
    if (!stopping_) std::fprintf(stderr, "pai openolt driver: indication stream ended: %s\n", st.error_message().c_str());
}

void Driver::post(std::function<void()> task) {
    {
        std::lock_guard lk(qm_);
        tasks_.push_back(std::move(task));
    }
    qcv_.notify_one();
}

// Notifications leave from the worker only: never two at once, and never
// from inside an API call.
void Driver::run_worker() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lk(qm_);
            qcv_.wait(lk, [&] { return stopping_ || !tasks_.empty(); });
            if (stopping_) return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        task();
    }
}

void Driver::deliver(std::vector<Note> notes) {
    if (notes.empty() || !notify_) return;
    post([this, notes = std::move(notes)]() mutable {
        for (auto& x : notes) {
            x.bind();
            notify_(user_, &x.n);
        }
    });
}

Note Driver::note(pai_notification_type_t type, pai_object_id_t pon, pai_object_id_t object) const {
    Note x;
    x.n.type = type;
    x.n.pon_port = pon;
    x.n.object = object;
    return x;
}

// --- Indications -------------------------------------------------------------

pai_object_id_t Driver::pon_by_index(uint32_t index) const {
    for (const auto& [oid, o] : objects_)
        if (const auto* p = std::get_if<PonPort>(&o.body); p && p->index == index) return oid;
    return PAI_NULL_OBJECT_ID;
}

pai_object_id_t Driver::gem_by_id(pai_object_id_t pon, uint32_t gem_id) const {
    for (const auto& [oid, o] : objects_)
        if (const auto* g = std::get_if<GemPort>(&o.body); g && g->gem_id == gem_id && pon_of(oid) == pon) return oid;
    return PAI_NULL_OBJECT_ID;
}

pai_object_id_t Driver::onu_by_id(pai_object_id_t pon, uint32_t onu_id) const {
    for (const auto& [oid, o] : objects_)
        if (const auto* u = std::get_if<Onu>(&o.body); u && o.parent == pon && u->onu_id == onu_id) return oid;
    return PAI_NULL_OBJECT_ID;
}

void Driver::onu_state(pai_object_id_t oid, Onu& u, pai_onu_state_t to, std::vector<Note>& out) {
    if (u.state == to) return;
    const auto pon = objects_.at(oid).parent;
    auto x = note(PAI_NOTIFICATION_ONU_STATE_CHANGE, pon, oid);
    x.n.data.onu_state.from = u.state;
    x.n.data.onu_state.to = to;
    out.push_back(x);
    const bool up = to == PAI_ONU_STATE_O5;
    if (up) {
        ++u.activations;
        u.last_fail = PAI_ACTIVATION_FAIL_NONE;
    }
    u.state = to;
    // A T-CONT is assigned while the agent has it and the ONU is operational.
    for (auto& [tid, t] : objects_) {
        auto* tc = std::get_if<Tcont>(&t.body);
        if (!tc || t.parent != oid) continue;
        const auto state = up ? PAI_TCONT_STATE_ASSIGNED : PAI_TCONT_STATE_PENDING;
        if (tc->state == state) continue;
        tc->state = state;
        auto y = note(PAI_NOTIFICATION_TCONT_STATE_CHANGE, pon, tid);
        y.n.data.tcont_state.state = state;
        out.push_back(y);
    }
}

void Driver::alarm(pai_object_id_t oid, Onu& u, pai_onu_alarm_t which, const std::string& status,
                   std::vector<Note>& out) {
    const bool on = status == "on";
    if (!on && status != "off") return;
    if (on == u.raised.contains(which)) return;
    if (on) {
        u.raised.insert(which);
        if (which == PAI_ONU_ALARM_LOS) ++u.los_events;
    } else {
        u.raised.erase(which);
    }
    auto x = note(PAI_NOTIFICATION_ONU_ALARM, objects_.at(oid).parent, oid);
    x.n.data.onu_alarm.alarm = which;
    x.n.data.onu_alarm.raised = on;
    out.push_back(x);
}

void Driver::handle(const oo::Indication& ind) {
    std::vector<Note> out;
    std::unique_lock lk(m_);
    auto onu_at = [&](uint32_t intf, uint32_t onu_id) -> std::pair<pai_object_id_t, Onu*> {
        const auto oid = onu_by_id(pon_by_index(intf), onu_id);
        return {oid, oid ? body<Onu>(oid) : nullptr};
    };
    switch (ind.data_case()) {
    case oo::Indication::kIntfOperInd: {
        const auto& i = ind.intf_oper_ind();
        if (i.type() != "pon") break;
        const auto oid = pon_by_index(i.intf_id());
        auto* p = oid ? body<PonPort>(oid) : nullptr;
        if (!p) break;
        const auto oper = i.oper_state() == "up" ? PAI_OPER_STATUS_UP : PAI_OPER_STATUS_DOWN;
        if (oper == p->oper) break;
        p->oper = oper;
        auto x = note(PAI_NOTIFICATION_PON_STATE_CHANGE, oid, PAI_NULL_OBJECT_ID);
        x.n.data.pon_state.status = oper;
        out.push_back(x);
        break;
    }
    case oo::Indication::kOnuDiscInd: {
        const auto& d = ind.onu_disc_ind();
        const auto pon = pon_by_index(d.intf_id());
        auto sn = sn_of(d.serial_number());
        if (!pon || !sn || !body<PonPort>(pon)->admin) break;
        bool known = false;
        for (const auto& [oid, o] : objects_)
            if (const auto* u = std::get_if<Onu>(&o.body); u && o.parent == pon && same_sn(u->sn, *sn)) known = true;
        if (known) break;
        auto x = note(PAI_NOTIFICATION_ONU_DISCOVERED, pon, PAI_NULL_OBJECT_ID);
        x.n.data.onu_discovered.sn = *sn;
        out.push_back(x);
        break;
    }
    case oo::Indication::kOnuInd: {
        const auto& i = ind.onu_ind();
        auto [oid, u] = onu_at(i.intf_id(), i.onu_id());
        if (!u) break;
        if (i.oper_state() == "up") {
            if (!u->admin) break;
            onu_state(oid, *u, PAI_ONU_STATE_O5, out);
            break;
        }
        onu_state(oid, *u, u->disabled ? PAI_ONU_STATE_O7 : PAI_ONU_STATE_O1, out);
        pai_activation_fail_t reason = PAI_ACTIVATION_FAIL_NONE;
        switch (i.fail_reason()) {
        case oo::OnuIndication::ONU_ACTIVATION_FAIL_REASON_RANGING: reason = PAI_ACTIVATION_FAIL_TIMEOUT; break;
        case oo::OnuIndication::ONU_ACTIVATION_FAIL_REASON_PASSWORD_AUTHENTICATION:
            reason = PAI_ACTIVATION_FAIL_AUTH;
            break;
        default: break;
        }
        if (reason != PAI_ACTIVATION_FAIL_NONE) {
            u->last_fail = reason;
            auto x = note(PAI_NOTIFICATION_ONU_ACTIVATION_FAILED, objects_.at(oid).parent, oid);
            x.n.data.activation_failed.reason = reason;
            out.push_back(x);
        }
        break;
    }
    case oo::Indication::kOmciInd: {
        const auto& o = ind.omci_ind();
        auto [oid, u] = onu_at(o.intf_id(), o.onu_id());
        if (!u) break;
        ++u->omci_rx;
        auto x = note(PAI_NOTIFICATION_OMCI_RX, objects_.at(oid).parent, oid);
        x.payload = o.pkt();
        out.push_back(std::move(x));
        break;
    }
    case oo::Indication::kPktInd: {
        const auto& p = ind.pkt_ind();
        if (p.intf_type() != "pon") break;
        auto tr = trap_by_flow_.find(p.flow_id());
        if (tr == trap_by_flow_.end()) break;
        auto* t = body<TrapRule>(tr->second);
        const auto pon = pon_by_index(p.intf_id());
        const auto gem = pon ? gem_by_id(pon, p.gemport_id()) : PAI_NULL_OBJECT_ID;
        if (!t || !gem) break;
        // OpenOLT has no trap policer; the rate applies on the way to the host.
        if (t->rate_pps) {
            const auto now = Clock::now();
            const double elapsed = std::chrono::duration<double>(now - t->refilled).count();
            t->tokens = std::min<double>(t->rate_pps, t->tokens + elapsed * t->rate_pps);
            t->refilled = now;
            if (t->tokens < 1) {
                ++t->rate_drops;
                break;
            }
            t->tokens -= 1;
        }
        ++t->packets;
        auto x = note(PAI_NOTIFICATION_PACKET_RX, pon, gem);
        x.n.data.packet_rx.onu = onu_of_gem(gem);
        x.n.data.packet_rx.trap = tr->second;
        x.payload = p.pkt();
        out.push_back(std::move(x));
        break;
    }
    case oo::Indication::kAlarmInd: {
        const auto& a = ind.alarm_ind();
        auto on = [&](uint32_t intf, uint32_t onu_id, pai_onu_alarm_t which, const std::string& status) {
            auto [oid, u] = onu_at(intf, onu_id);
            if (u) alarm(oid, *u, which, status, out);
        };
        switch (a.data_case()) {
        case oo::AlarmIndication::kOnuAlarmInd:
            on(a.onu_alarm_ind().intf_id(), a.onu_alarm_ind().onu_id(), PAI_ONU_ALARM_LOS,
               a.onu_alarm_ind().los_status());
            break;
        case oo::AlarmIndication::kDyingGaspInd:
            on(a.dying_gasp_ind().intf_id(), a.dying_gasp_ind().onu_id(), PAI_ONU_ALARM_DYING_GASP,
               a.dying_gasp_ind().status());
            break;
        case oo::AlarmIndication::kOnuStartupFailInd:
            on(a.onu_startup_fail_ind().intf_id(), a.onu_startup_fail_ind().onu_id(), PAI_ONU_ALARM_SUF,
               a.onu_startup_fail_ind().status());
            break;
        case oo::AlarmIndication::kOnuSignalDegradeInd:
            on(a.onu_signal_degrade_ind().intf_id(), a.onu_signal_degrade_ind().onu_id(), PAI_ONU_ALARM_SD,
               a.onu_signal_degrade_ind().status());
            break;
        case oo::AlarmIndication::kOnuSignalsFailInd:
            on(a.onu_signals_fail_ind().intf_id(), a.onu_signals_fail_ind().onu_id(), PAI_ONU_ALARM_SF,
               a.onu_signals_fail_ind().status());
            break;
        case oo::AlarmIndication::kOnuTiwiInd:
            on(a.onu_tiwi_ind().intf_id(), a.onu_tiwi_ind().onu_id(), PAI_ONU_ALARM_ROGUE, a.onu_tiwi_ind().status());
            break;
        case oo::AlarmIndication::kOnuDeactivationFailureInd:
            on(a.onu_deactivation_failure_ind().intf_id(), a.onu_deactivation_failure_ind().onu_id(),
               PAI_ONU_ALARM_DF, a.onu_deactivation_failure_ind().status());
            break;
        default: break;
        }
        break;
    }
    default: break;
    }
    lk.unlock();
    // Already on the worker: deliver in place, in order.
    for (auto& x : out) {
        x.bind();
        if (notify_) notify_(user_, &x.n);
    }
}

// --- Create ------------------------------------------------------------------

pai_status_t Driver::create(pai_object_type_t type, pai_object_id_t parent, uint32_t n, const pai_attribute_t* a,
                            pai_object_id_t* oid) {
    if (!oid || (n && !a)) return PAI_STATUS_INVALID_PARAMETER;
    std::lock_guard lk(m_);
    Object o;
    o.type = type;
    o.parent = parent;
    pai_status_t rc;
    switch (type) {
    case PAI_OBJECT_TYPE_PON_PORT: rc = create_pon(parent, n, a, o); break;
    case PAI_OBJECT_TYPE_ONU: rc = create_onu(parent, n, a, o); break;
    case PAI_OBJECT_TYPE_DBA_PROFILE: rc = create_dba(n, a, o); break;
    case PAI_OBJECT_TYPE_TCONT: rc = create_tcont(parent, n, a, o); break;
    case PAI_OBJECT_TYPE_GEM_PORT: rc = create_gem(parent, n, a, o); break;
    case PAI_OBJECT_TYPE_FLOW: rc = create_flow(parent, n, a, o); break;
    case PAI_OBJECT_TYPE_TRAP: rc = create_trap(parent, n, a, o); break;
    default: return PAI_STATUS_NOT_SUPPORTED;
    }
    if (rc != PAI_STATUS_SUCCESS) return rc;
    *oid = make_oid(type);
    objects_[*oid] = std::move(o);
    // Objects that needed the ID before an RPC.
    if (type == PAI_OBJECT_TYPE_PON_PORT) {
        // Traps on the whole OLT cover the new port.
        if (auto r = sync_traps()) {
            const auto p = std::get<PonPort>(objects_[*oid].body);
            objects_.erase(*oid);
            sync_traps();
            if (p.admin) {
                oo::Interface intf;
                intf.set_intf_id(p.index);
                oo::Empty empty;
                rpc("DisablePonIf", [&](auto* c) { return stub_->DisablePonIf(c, intf, &empty); });
            }
            return r;
        }
    } else if (type == PAI_OBJECT_TYPE_FLOW) {
        auto& f = std::get<FlowRule>(objects_[*oid].body);
        if (f.admin && registered(*oid)) {
            if (auto r = install_flow(*oid, f)) {
                objects_.erase(*oid);
                return r;
            }
        }
    } else if (type == PAI_OBJECT_TYPE_TRAP) {
        if (auto r = sync_traps()) {
            objects_.erase(*oid);
            sync_traps();
            return r;
        }
    } else if (type == PAI_OBJECT_TYPE_ONU) {
        // OpenOLT provisions an ONU only by activating it: one administratively
        // down waits here, with what is created under it, until it goes up.
        auto& u = std::get<Onu>(objects_[*oid].body);
        if (u.admin) {
            if (auto r = register_onu(*oid, u)) {
                objects_.erase(*oid);
                return r;
            }
        }
    } else if (type == PAI_OBJECT_TYPE_TCONT && registered(*oid)) {
        oo::Empty empty;
        const auto req = schedulers(*oid);
        if (auto r = rpc("CreateTrafficSchedulers", [&](auto* c) { return stub_->CreateTrafficSchedulers(c, req, &empty); })) {
            objects_.erase(*oid);
            return r;
        }
        const auto onu = objects_[*oid].parent;
        if (body<Onu>(onu)->state == PAI_ONU_STATE_O5) {
            std::get<Tcont>(objects_[*oid].body).state = PAI_TCONT_STATE_ASSIGNED;
            auto x = note(PAI_NOTIFICATION_TCONT_STATE_CHANGE, objects_.at(onu).parent, *oid);
            x.n.data.tcont_state.state = PAI_TCONT_STATE_ASSIGNED;
            deliver({x});
        }
    } else if (type == PAI_OBJECT_TYPE_GEM_PORT && registered(*oid)) {
        oo::Empty empty;
        const auto req = queues(*oid);
        if (auto r = rpc("CreateTrafficQueues", [&](auto* c) { return stub_->CreateTrafficQueues(c, req, &empty); })) {
            objects_.erase(*oid);
            return r;
        }
    }
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::create_pon(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o) {
    if (parent != olt_) return PAI_STATUS_INVALID_OBJECT_ID;
    PonPort p;
    bool has_index = false;
    for (uint32_t i = 0; i < n; ++i) {
        const auto& v = a[i].value;
        switch (a[i].id) {
        case PAI_PON_PORT_ATTR_INDEX: p.index = v.u32, has_index = true; break;
        case PAI_PON_PORT_ATTR_TECH:
            if (v.u32 != tech_) return PAI_STATUS_INVALID_ATTR_VALUE;
            p.tech = tech_;
            break;
        case PAI_PON_PORT_ATTR_ADMIN_STATE: p.admin = v.booldata; break;
        case PAI_PON_PORT_ATTR_AUTH_MODE:
            if (v.u32 != PAI_AUTH_MODE_SERIAL_NUMBER) return PAI_STATUS_NOT_SUPPORTED;
            break;
        case PAI_PON_PORT_ATTR_ENCRYPTION: p.encryption = v.booldata; break;
        case PAI_PON_PORT_ATTR_KEY_ROTATE_SEC:
            if (v.u32) return PAI_STATUS_NOT_SUPPORTED;
            break;
        case PAI_PON_PORT_ATTR_KEEPALIVE_MS: p.keepalive_ms = v.u32; break;
        case PAI_PON_PORT_ATTR_LOS_THRESHOLD: p.los_threshold = v.u32; break;
        case PAI_PON_PORT_ATTR_SF_THRESHOLD: p.sf = v.u32; break;
        case PAI_PON_PORT_ATTR_SD_THRESHOLD: p.sd = v.u32; break;
        default: return PAI_STATUS_NOT_SUPPORTED;
        }
    }
    if (!has_index) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    if (p.index >= info_.pon_ports()) return PAI_STATUS_INVALID_ATTR_VALUE;
    if (pon_by_index(p.index)) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    if (p.sf < 3 || p.sf > 8 || p.sd < 4 || p.sd > 10 || p.sd <= p.sf) return PAI_STATUS_INVALID_ATTR_VALUE;
    if (p.admin) {
        oo::Interface intf;
        intf.set_intf_id(p.index);
        oo::Empty empty;
        if (auto rc = rpc("EnablePonIf", [&](auto* c) { return stub_->EnablePonIf(c, intf, &empty); })) return rc;
    }
    o.body = p;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::create_onu(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o) {
    if (!body<PonPort>(parent)) return PAI_STATUS_INVALID_OBJECT_ID;
    Onu u;
    bool has_sn = false, has_id = false;
    for (uint32_t i = 0; i < n; ++i) {
        const auto& v = a[i].value;
        switch (a[i].id) {
        case PAI_ONU_ATTR_SERIAL_NUMBER: u.sn = v.sn, has_sn = true; break;
        case PAI_ONU_ATTR_ONU_ID: u.onu_id = v.u16, has_id = true; break;
        case PAI_ONU_ATTR_PASSWORD: u.password = v.chardata; break;
        case PAI_ONU_ATTR_ADMIN_STATE: u.admin = v.booldata; break;
        case PAI_ONU_ATTR_DISABLED: u.disabled = v.booldata; break;
        case PAI_ONU_ATTR_CHANNEL_TERMINATION:
            if (v.oid) return PAI_STATUS_NOT_SUPPORTED;
            break;
        default: return PAI_STATUS_NOT_SUPPORTED;
        }
    }
    if (!has_sn || !has_id) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    if (u.onu_id < onu_ids_.lo || u.onu_id > onu_ids_.hi) return PAI_STATUS_INVALID_ATTR_VALUE;
    for (const auto& [oid, x] : objects_) {
        const auto* other = std::get_if<Onu>(&x.body);
        if (other && x.parent == parent && (other->onu_id == u.onu_id || same_sn(other->sn, u.sn)))
            return PAI_STATUS_ITEM_ALREADY_EXISTS;
    }
    o.body = u;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::create_dba(uint32_t n, const pai_attribute_t* a, Object& o) {
    DbaProfile d;
    bool has_max = false;
    for (uint32_t i = 0; i < n; ++i) {
        const auto& v = a[i].value;
        switch (a[i].id) {
        case PAI_DBA_PROFILE_ATTR_FIXED_BPS: d.fixed = v.u64; break;
        case PAI_DBA_PROFILE_ATTR_ASSURED_BPS: d.assured = v.u64; break;
        case PAI_DBA_PROFILE_ATTR_MAX_BPS: d.max = v.u64, has_max = true; break;
        case PAI_DBA_PROFILE_ATTR_ADDITIONAL:
            if (v.u32 > PAI_DBA_ADDITIONAL_BEST_EFFORT) return PAI_STATUS_INVALID_ATTR_VALUE;
            d.additional = v.u32;
            break;
        default: return PAI_STATUS_NOT_SUPPORTED;
        }
    }
    if (!has_max) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    if (d.max == 0 || d.fixed + d.assured > d.max) return PAI_STATUS_INVALID_ATTR_VALUE;
    o.parent = olt_;
    o.body = d;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::create_tcont(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o) {
    if (!body<Onu>(parent)) return PAI_STATUS_INVALID_OBJECT_ID;
    Tcont t;
    bool has_alloc = false;
    for (uint32_t i = 0; i < n; ++i) {
        switch (a[i].id) {
        case PAI_TCONT_ATTR_ALLOC_ID: t.alloc_id = a[i].value.u16, has_alloc = true; break;
        case PAI_TCONT_ATTR_DBA_PROFILE: t.dba = a[i].value.oid; break;
        default: return PAI_STATUS_NOT_SUPPORTED;
        }
    }
    if (!has_alloc) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    if (!body<DbaProfile>(t.dba)) return PAI_STATUS_INVALID_ATTR_VALUE;
    if (t.alloc_id < alloc_ids_.lo || t.alloc_id > alloc_ids_.hi) return PAI_STATUS_INVALID_ATTR_VALUE;
    const auto pon = objects_.at(parent).parent;
    std::set<uint32_t> tp_ids;
    for (const auto& [oid, x] : objects_) {
        const auto* other = std::get_if<Tcont>(&x.body);
        if (!other) continue;
        if (other->alloc_id == t.alloc_id && objects_.at(x.parent).parent == pon) return PAI_STATUS_ITEM_ALREADY_EXISTS;
        if (x.parent == parent) tp_ids.insert(other->tp_id);
    }
    // Tech profile IDs 64..255 (TP-ID range of the VOLTHA tech profile).
    t.tp_id = 64;
    while (tp_ids.contains(t.tp_id)) ++t.tp_id;
    if (t.tp_id > 255) return PAI_STATUS_TABLE_FULL;
    o.body = t;
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::create_gem(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o) {
    if (body<PonPort>(parent)) return PAI_STATUS_NOT_SUPPORTED;  // multicast GEM ports
    if (!body<Tcont>(parent)) return PAI_STATUS_INVALID_OBJECT_ID;
    GemPort g;
    bool has_id = false;
    for (uint32_t i = 0; i < n; ++i) {
        const auto& v = a[i].value;
        switch (a[i].id) {
        case PAI_GEM_PORT_ATTR_GEM_ID: g.gem_id = v.u16, has_id = true; break;
        case PAI_GEM_PORT_ATTR_DIRECTION:
            if (v.u32 > PAI_GEM_DIRECTION_DOWNSTREAM) return PAI_STATUS_INVALID_ATTR_VALUE;
            g.direction = v.u32;
            break;
        case PAI_GEM_PORT_ATTR_ENCRYPTED: g.encrypted = v.booldata; break;
        case PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT: g.bridge_port = v.u64; break;
        case PAI_GEM_PORT_ATTR_INTERNAL_TAG:
            if (v.u16) return PAI_STATUS_NOT_SUPPORTED;
            break;
        default: return PAI_STATUS_NOT_SUPPORTED;
        }
    }
    if (!has_id) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    if (g.gem_id < gem_ids_.lo || g.gem_id > gem_ids_.hi) return PAI_STATUS_INVALID_ATTR_VALUE;
    const auto pon = objects_.at(objects_.at(parent).parent).parent;
    for (const auto& [oid, x] : objects_) {
        const auto* other = std::get_if<GemPort>(&x.body);
        if (!other) continue;
        if (other->gem_id == g.gem_id && objects_.at(objects_.at(x.parent).parent).parent == pon)
            return PAI_STATUS_ITEM_ALREADY_EXISTS;
        if (g.bridge_port && other->bridge_port == g.bridge_port) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    }
    o.body = g;
    return PAI_STATUS_SUCCESS;
}

// The upstream scheduler carries the T-CONT; the downstream one is there for
// agents that hang downstream queues off it.
tp::TrafficSchedulers Driver::schedulers(pai_object_id_t tcont) {
    const auto& t = std::get<Tcont>(objects_.at(tcont).body);
    const auto onu = objects_.at(tcont).parent;
    const auto& u = std::get<Onu>(objects_.at(onu).body);
    const auto& d = *body<DbaProfile>(t.dba);
    tp::TrafficSchedulers req;
    req.set_intf_id(pon_of_onu(onu).index);
    req.set_onu_id(u.onu_id);
    req.set_uni_id(0);
    req.set_port_no(port_no(pon_of_onu(onu).index, u.onu_id));
    for (auto dir : {tp::UPSTREAM, tp::DOWNSTREAM}) {
        auto* s = req.add_traffic_scheds();
        s->set_direction(dir);
        s->set_alloc_id(t.alloc_id);
        s->set_tech_profile_id(t.tp_id);
        auto* c = s->mutable_scheduler();
        c->set_direction(dir);
        c->set_sched_policy(tp::WRR);
        switch (d.additional) {
        case PAI_DBA_ADDITIONAL_NON_ASSURED: c->set_additional_bw(tp::AdditionalBW_NA); break;
        case PAI_DBA_ADDITIONAL_BEST_EFFORT: c->set_additional_bw(tp::AdditionalBW_BestEffort); break;
        default: c->set_additional_bw(tp::AdditionalBW_None); break;
        }
        // kbit/s: GIR the fixed share, CIR the assured, PIR the maximum.
        auto* sh = s->mutable_traffic_shaping_info();
        sh->set_gir(static_cast<uint32_t>(d.fixed / 1000));
        sh->set_cir(static_cast<uint32_t>(d.assured / 1000));
        sh->set_pir(static_cast<uint32_t>(d.max / 1000));
    }
    return req;
}

tp::TrafficQueues Driver::queues(pai_object_id_t gem) {
    const auto& g = std::get<GemPort>(objects_.at(gem).body);
    const auto tcont = objects_.at(gem).parent;
    const auto onu = objects_.at(tcont).parent;
    const auto& u = std::get<Onu>(objects_.at(onu).body);
    tp::TrafficQueues req;
    req.set_intf_id(pon_of_onu(onu).index);
    req.set_onu_id(u.onu_id);
    req.set_uni_id(0);
    req.set_port_no(port_no(pon_of_onu(onu).index, u.onu_id));
    req.set_tech_profile_id(std::get<Tcont>(objects_.at(tcont).body).tp_id);
    std::vector<tp::Direction> dirs = {tp::DOWNSTREAM};
    if (g.direction == PAI_GEM_DIRECTION_BIDIRECTIONAL) dirs.insert(dirs.begin(), tp::UPSTREAM);
    for (auto dir : dirs) {
        auto* q = req.add_traffic_queues();
        q->set_direction(dir);
        q->set_gemport_id(g.gem_id);
        q->set_pbit_map("0b11111111");
        q->set_aes_encryption(g.encrypted);
        q->set_sched_policy(tp::WRR);
        q->set_discard_policy(tp::TailDrop);
    }
    return req;
}

// --- Flows and traps -----------------------------------------------------------

pai_status_t Driver::create_flow(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o) {
    const auto* gem = body<GemPort>(parent);
    if (!gem) return PAI_STATUS_INVALID_OBJECT_ID;
    FlowRule f;
    bool has_direction = false, has_action_vid = false;
    for (uint32_t i = 0; i < n; ++i) {
        const auto& v = a[i].value;
        switch (a[i].id) {
        case PAI_FLOW_ATTR_DIRECTION:
            if (v.u32 > PAI_FLOW_DIRECTION_DOWNSTREAM) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.direction = v.u32, has_direction = true;
            break;
        case PAI_FLOW_ATTR_MATCH_OUTER_VID:
            if (!vid_ok(v.u16, true)) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.outer = v.u16;
            break;
        case PAI_FLOW_ATTR_MATCH_INNER_VID:
            if (!vid_ok(v.u16, false)) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.inner = v.u16;
            break;
        case PAI_FLOW_ATTR_MATCH_OUTER_PCP:
            if (!pcp_ok(v.u8)) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.pcp = v.u8;
            break;
        case PAI_FLOW_ATTR_MATCH_ETHERTYPE:
            // Values below 0x0600 are 802.3 lengths, not EtherTypes.
            if (v.u16 != 0 && v.u16 < 0x0600) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.ethertype = v.u16;
            break;
        case PAI_FLOW_ATTR_VLAN_ACTION:
            if (v.u32 > PAI_FLOW_VLAN_ACTION_TRANSLATE) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.action = v.u32;
            break;
        case PAI_FLOW_ATTR_ACTION_VID:
            if (v.u16 > kMaxVid) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.action_vid = v.u16, has_action_vid = true;
            break;
        case PAI_FLOW_ATTR_ACTION_PCP:
            if (!pcp_ok(v.u8)) return PAI_STATUS_INVALID_ATTR_VALUE;
            f.action_pcp = v.u8;
            break;
        case PAI_FLOW_ATTR_PRIORITY: f.priority = v.u32; break;
        case PAI_FLOW_ATTR_ADMIN_STATE: f.admin = v.booldata; break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
    }
    if (!has_direction) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    const bool untagged = f.outer == PAI_VLAN_UNTAGGED;
    if (untagged && (f.inner != PAI_VLAN_ANY || f.pcp != PAI_PCP_ANY)) return PAI_STATUS_INVALID_ATTR_VALUE;
    switch (f.action) {
    case PAI_FLOW_VLAN_ACTION_NONE:
    case PAI_FLOW_VLAN_ACTION_POP:
        if (has_action_vid || f.action_pcp != PAI_PCP_ANY) return PAI_STATUS_INVALID_ATTR_VALUE;
        if (f.action == PAI_FLOW_VLAN_ACTION_POP && untagged) return PAI_STATUS_INVALID_ATTR_VALUE;
        break;
    case PAI_FLOW_VLAN_ACTION_PUSH:
        if (!has_action_vid) return PAI_STATUS_MANDATORY_ATTR_MISSING;
        break;
    case PAI_FLOW_VLAN_ACTION_TRANSLATE:
        if (!has_action_vid) return PAI_STATUS_MANDATORY_ATTR_MISSING;
        if (untagged) return PAI_STATUS_INVALID_ATTR_VALUE;
        break;
    }
    if (f.direction == PAI_FLOW_DIRECTION_UPSTREAM && gem->direction == PAI_GEM_DIRECTION_DOWNSTREAM)
        return PAI_STATUS_INVALID_ATTR_VALUE;
    // An OpenOLT classifier takes p-bit 0 and VID 0 as "any", and an inner VID
    // only under a given outer one.
    if (f.pcp == 0 || (f.inner != PAI_VLAN_ANY && f.outer == PAI_VLAN_ANY)) return PAI_STATUS_NOT_SUPPORTED;
    // Upstream classifiers are unique per ONU, downstream ones per PON port.
    const auto scope = f.direction == PAI_FLOW_DIRECTION_UPSTREAM ? onu_of_gem(parent) : pon_of(parent);
    for (const auto& [oid, x] : objects_) {
        const auto* other = std::get_if<FlowRule>(&x.body);
        if (!other || !other->same_classifier(f)) continue;
        const auto theirs = f.direction == PAI_FLOW_DIRECTION_UPSTREAM ? onu_of_gem(x.parent) : pon_of(x.parent);
        if (theirs == scope) return PAI_STATUS_ITEM_ALREADY_EXISTS;
    }
    o.body = f;
    return PAI_STATUS_SUCCESS;
}

oo::Flow Driver::data_flow(pai_object_id_t flow) const {
    const auto& x = objects_.at(flow);
    const auto& f = std::get<FlowRule>(x.body);
    const auto& g = std::get<GemPort>(objects_.at(x.parent).body);
    const auto tcont = objects_.at(x.parent).parent;
    const auto& t = std::get<Tcont>(objects_.at(tcont).body);
    const auto& u = std::get<Onu>(objects_.at(objects_.at(tcont).parent).body);
    const auto& p = std::get<PonPort>(objects_.at(pon_of(x.parent)).body);
    oo::Flow out;
    out.set_access_intf_id(static_cast<int32_t>(p.index));
    out.set_onu_id(u.onu_id);
    out.set_uni_id(0);
    out.set_flow_id(f.flow_id);
    out.set_flow_type(f.direction == PAI_FLOW_DIRECTION_UPSTREAM ? "upstream" : "downstream");
    out.set_alloc_id(t.alloc_id);
    out.set_network_intf_id(0);
    out.set_gemport_id(g.gem_id);
    out.set_priority(static_cast<int32_t>(f.priority));
    out.set_cookie(f.flow_id);
    out.set_port_no(port_no(p.index, u.onu_id));
    out.set_tech_profile_id(t.tp_id);
    auto* c = out.mutable_classifier();
    if (f.outer == PAI_VLAN_UNTAGGED) {
        c->set_pkt_tag_type("untagged");
    } else if (f.outer != PAI_VLAN_ANY) {
        c->set_o_vid(f.outer);
        c->set_pkt_tag_type(f.inner != PAI_VLAN_ANY ? "double_tag" : "single_tag");
        if (f.inner != PAI_VLAN_ANY) c->set_i_vid(f.inner);
    }
    if (f.pcp != PAI_PCP_ANY) c->set_o_pbits(f.pcp);
    c->set_eth_type(f.ethertype);
    auto* act = out.mutable_action();
    const uint8_t pcp = f.action_pcp == PAI_PCP_ANY ? 0 : f.action_pcp;
    switch (f.action) {
    case PAI_FLOW_VLAN_ACTION_PUSH:
        act->mutable_cmd()->set_add_outer_tag(true);
        act->set_o_vid(f.action_vid);
        act->set_o_pbits(pcp);
        break;
    case PAI_FLOW_VLAN_ACTION_POP: act->mutable_cmd()->set_remove_outer_tag(true); break;
    case PAI_FLOW_VLAN_ACTION_TRANSLATE:
        act->mutable_cmd()->set_translate_outer_tag(true);
        act->set_o_vid(f.action_vid);
        if (f.action_pcp != PAI_PCP_ANY) {
            act->mutable_cmd()->set_remark_outer_pbits(true);
            act->set_o_pbits(pcp);
        }
        break;
    default: break;
    }
    return out;
}

pai_status_t Driver::flow_rpc(bool add, const oo::Flow& f) {
    oo::Empty empty;
    if (add) return rpc("FlowAdd", [&](auto* c) { return stub_->FlowAdd(c, f, &empty); });
    return rpc("FlowRemove", [&](auto* c) { return stub_->FlowRemove(c, f, &empty); });
}

pai_status_t Driver::install_flow(pai_object_id_t oid, FlowRule& f) {
    f.flow_id = next_flow_id_++;
    if (auto rc = flow_rpc(true, data_flow(oid))) {
        f.flow_id = 0;
        return rc;
    }
    return PAI_STATUS_SUCCESS;
}

pai_status_t Driver::create_trap(pai_object_id_t parent, uint32_t n, const pai_attribute_t* a, Object& o) {
    const auto it = objects_.find(parent);
    if (it == objects_.end()) return PAI_STATUS_INVALID_OBJECT_ID;
    switch (it->second.type) {
    case PAI_OBJECT_TYPE_OLT:
    case PAI_OBJECT_TYPE_PON_PORT:
    case PAI_OBJECT_TYPE_ONU:
    case PAI_OBJECT_TYPE_GEM_PORT: break;
    default: return PAI_STATUS_INVALID_OBJECT_ID;
    }
    TrapRule t;
    bool has_protocol = false;
    uint32_t action = PAI_TRAP_ACTION_TRAP;
    for (uint32_t i = 0; i < n; ++i) {
        const auto& v = a[i].value;
        switch (a[i].id) {
        case PAI_TRAP_ATTR_PROTOCOL:
            if (v.u32 > PAI_TRAP_PROTOCOL_CFM && v.u32 != PAI_TRAP_PROTOCOL_CUSTOM) return PAI_STATUS_INVALID_ATTR_VALUE;
            t.protocol = v.u32, has_protocol = true;
            break;
        case PAI_TRAP_ATTR_MATCH_OUTER_VID:
            if (!vid_ok(v.u16, true)) return PAI_STATUS_INVALID_ATTR_VALUE;
            t.outer = v.u16;
            break;
        case PAI_TRAP_ATTR_MATCH_ETHERTYPE:
            if (v.u16 < 0x0600) return PAI_STATUS_INVALID_ATTR_VALUE;
            t.ethertype = v.u16;
            break;
        case PAI_TRAP_ATTR_MATCH_IP_PROTOCOL: t.ip_protocol = v.u8; break;
        case PAI_TRAP_ATTR_MATCH_L4_PORT: t.l4_port = v.u16; break;
        case PAI_TRAP_ATTR_ACTION:
            if (v.u32 > PAI_TRAP_ACTION_DROP) return PAI_STATUS_INVALID_ATTR_VALUE;
            action = v.u32;
            break;
        case PAI_TRAP_ATTR_RATE_PPS: t.rate_pps = v.u32; break;
        case PAI_TRAP_ATTR_ADMIN_STATE: t.admin = v.booldata; break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
    }
    if (!has_protocol) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    const bool custom = t.protocol == PAI_TRAP_PROTOCOL_CUSTOM;
    if (custom && !t.ethertype) return PAI_STATUS_MANDATORY_ATTR_MISSING;
    if (!custom && (t.ethertype || t.ip_protocol || t.l4_port)) return PAI_STATUS_INVALID_ATTR_VALUE;
    if (t.l4_port && t.ip_protocol != 6 && t.ip_protocol != 17) return PAI_STATUS_INVALID_ATTR_VALUE;
    // trap_to_host is the only action, a classifier names no ICMPv6 type, and
    // VID 0 there means any.
    if (action != PAI_TRAP_ACTION_TRAP || t.protocol == PAI_TRAP_PROTOCOL_MLD || t.protocol == PAI_TRAP_PROTOCOL_ND ||
        t.outer == 0)
        return PAI_STATUS_NOT_SUPPORTED;
    for (const auto& [oid, x] : objects_)
        if (const auto* other = std::get_if<TrapRule>(&x.body); other && x.parent == parent && other->same_match(t))
            return PAI_STATUS_ITEM_ALREADY_EXISTS;
    t.tokens = t.rate_pps;
    t.refilled = Clock::now();
    o.body = t;
    return PAI_STATUS_SUCCESS;
}

oo::Flow Driver::trap_flow(pai_object_id_t trap, uint32_t pon_index) {
    const auto& x = objects_.at(trap);
    const auto& t = std::get<TrapRule>(x.body);
    oo::Flow out;
    out.set_flow_id(next_flow_id_++);
    out.set_flow_type("upstream");
    out.set_access_intf_id(static_cast<int32_t>(pon_index));
    out.set_onu_id(-1);
    out.set_uni_id(0);
    out.set_network_intf_id(0);
    out.set_gemport_id(0);
    out.set_alloc_id(-1);
    out.set_priority(10000);
    out.set_cookie(out.flow_id());
    const auto scope = objects_.at(x.parent).type;
    if (scope == PAI_OBJECT_TYPE_ONU || scope == PAI_OBJECT_TYPE_GEM_PORT) {
        const auto onu = scope == PAI_OBJECT_TYPE_ONU ? x.parent : onu_of_gem(x.parent);
        const auto onu_id = std::get<Onu>(objects_.at(onu).body).onu_id;
        out.set_onu_id(onu_id);
        out.set_port_no(port_no(pon_index, onu_id));
        if (scope == PAI_OBJECT_TYPE_GEM_PORT) {
            out.set_gemport_id(std::get<GemPort>(objects_.at(x.parent).body).gem_id);
            out.set_alloc_id(std::get<Tcont>(objects_.at(objects_.at(x.parent).parent).body).alloc_id);
        }
    }
    auto* c = out.mutable_classifier();
    if (t.outer == PAI_VLAN_UNTAGGED) {
        c->set_pkt_tag_type("untagged");
    } else if (t.outer != PAI_VLAN_ANY) {
        c->set_o_vid(t.outer);
        c->set_pkt_tag_type("single_tag");
    }
    auto udp = [&](uint16_t eth, uint32_t src, uint32_t dst) {
        c->set_eth_type(eth);
        c->set_ip_proto(17);
        c->set_src_port(src);
        c->set_dst_port(dst);
    };
    switch (t.protocol) {
    case PAI_TRAP_PROTOCOL_EAPOL: c->set_eth_type(0x888E); break;
    case PAI_TRAP_PROTOCOL_DHCPV4: udp(0x0800, 68, 67); break;
    case PAI_TRAP_PROTOCOL_DHCPV6: udp(0x86DD, 546, 547); break;
    case PAI_TRAP_PROTOCOL_IGMP:
        c->set_eth_type(0x0800);
        c->set_ip_proto(2);
        break;
    case PAI_TRAP_PROTOCOL_PPPOE_DISCOVERY: c->set_eth_type(0x8863); break;
    case PAI_TRAP_PROTOCOL_ARP: c->set_eth_type(0x0806); break;
    case PAI_TRAP_PROTOCOL_CFM: c->set_eth_type(0x8902); break;
    default:
        c->set_eth_type(t.ethertype);
        c->set_ip_proto(t.ip_protocol);
        c->set_dst_port(t.l4_port);
        break;
    }
    out.mutable_action()->mutable_cmd()->set_trap_to_host(true);
    return out;
}

// Installs the trap_to_host flows the traps call for and removes the rest. A
// trap on the OLT covers each PON port that has no trap of its own for the
// same frames; that one is more specific and wins.
pai_status_t Driver::sync_traps(std::optional<uint32_t> without_pon) {
    std::set<std::pair<pai_object_id_t, uint32_t>> want;
    for (const auto& [oid, x] : objects_) {
        const auto* t = std::get_if<TrapRule>(&x.body);
        if (!t || !t->admin) continue;
        if (x.parent != olt_) {
            const auto scope = objects_.at(x.parent).type;
            if ((scope == PAI_OBJECT_TYPE_ONU || scope == PAI_OBJECT_TYPE_GEM_PORT) && !registered(x.parent)) continue;
            const auto index = std::get<PonPort>(objects_.at(pon_of(x.parent)).body).index;
            if (index != without_pon) want.insert({oid, index});
            continue;
        }
        for (const auto& [pid, p] : objects_) {
            const auto* pp = std::get_if<PonPort>(&p.body);
            if (!pp || pp->index == without_pon) continue;
            bool own = false;
            for (const auto& [uid, y] : objects_)
                if (const auto* u = std::get_if<TrapRule>(&y.body); u && y.parent == pid && u->admin && u->same_match(*t))
                    own = true;
            if (!own) want.insert({oid, pp->index});
        }
    }
    for (auto it = trap_flows_.begin(); it != trap_flows_.end();) {
        if (want.contains(it->first)) {
            ++it;
            continue;
        }
        if (auto rc = flow_rpc(false, it->second)) return rc;
        trap_by_flow_.erase(static_cast<uint32_t>(it->second.flow_id()));
        it = trap_flows_.erase(it);
    }
    for (const auto& key : want) {
        if (trap_flows_.contains(key)) continue;
        auto f = trap_flow(key.first, key.second);
        if (auto rc = flow_rpc(true, f)) return rc;
        trap_by_flow_[static_cast<uint32_t>(f.flow_id())] = key.first;
        trap_flows_[key] = std::move(f);
    }
    return PAI_STATUS_SUCCESS;
}

// --- Remove ------------------------------------------------------------------

pai_status_t Driver::remove(pai_object_id_t oid) {
    std::lock_guard lk(m_);
    auto it = objects_.find(oid);
    if (it == objects_.end() || oid == olt_) return PAI_STATUS_INVALID_OBJECT_ID;
    if (has_children(oid)) return PAI_STATUS_OBJECT_IN_USE;
    oo::Empty empty;
    switch (it->second.type) {
    case PAI_OBJECT_TYPE_PON_PORT: {
        const auto& p = std::get<PonPort>(it->second.body);
        if (auto rc = sync_traps(p.index)) return rc;
        if (p.admin) {
            oo::Interface intf;
            intf.set_intf_id(p.index);
            if (auto rc = rpc("DisablePonIf", [&](auto* c) { return stub_->DisablePonIf(c, intf, &empty); })) {
                sync_traps();
                return rc;
            }
        }
        break;
    }
    case PAI_OBJECT_TYPE_FLOW: {
        const auto& f = std::get<FlowRule>(it->second.body);
        if (f.flow_id)
            if (auto rc = flow_rpc(false, data_flow(oid))) return rc;
        break;
    }
    case PAI_OBJECT_TYPE_TRAP: {
        auto saved = std::move(it->second);
        objects_.erase(it);
        if (auto rc = sync_traps()) {
            objects_[oid] = std::move(saved);
            sync_traps();
            return rc;
        }
        return PAI_STATUS_SUCCESS;
    }
    case PAI_OBJECT_TYPE_ONU: {
        const auto& u = std::get<Onu>(it->second.body);
        if (u.registered)
            if (auto rc = onu_rpc("DeleteOnu", oid, u, &oo::Openolt::Stub::DeleteOnu)) return rc;
        break;
    }
    case PAI_OBJECT_TYPE_DBA_PROFILE:
        for (const auto& [id, o] : objects_)
            if (const auto* t = std::get_if<Tcont>(&o.body); t && t->dba == oid) return PAI_STATUS_OBJECT_IN_USE;
        break;
    case PAI_OBJECT_TYPE_TCONT: {
        if (!registered(oid)) break;
        const auto req = schedulers(oid);
        if (auto rc = rpc("RemoveTrafficSchedulers", [&](auto* c) { return stub_->RemoveTrafficSchedulers(c, req, &empty); }))
            return rc;
        break;
    }
    case PAI_OBJECT_TYPE_GEM_PORT: {
        if (!registered(oid)) break;
        const auto req = queues(oid);
        if (auto rc = rpc("RemoveTrafficQueues", [&](auto* c) { return stub_->RemoveTrafficQueues(c, req, &empty); }))
            return rc;
        break;
    }
    default: return PAI_STATUS_INVALID_OBJECT_ID;
    }
    objects_.erase(oid);
    return PAI_STATUS_SUCCESS;
}

// --- Set -----------------------------------------------------------------------

// ActivateOnu, and the first time the T-CONTs, GEM ports, flows and traps
// created while the ONU was administratively down.
pai_status_t Driver::register_onu(pai_object_id_t oid, Onu& u) {
    if (auto rc = onu_rpc("ActivateOnu", oid, u, &oo::Openolt::Stub::ActivateOnu)) return rc;
    if (u.registered) return PAI_STATUS_SUCCESS;
    u.registered = true;
    if (u.disabled)
        if (auto rc = sn_rpc(true, oid, u)) return rc;
    oo::Empty empty;
    for (auto& [tid, t] : objects_) {
        if (t.type != PAI_OBJECT_TYPE_TCONT || t.parent != oid) continue;
        const auto ts = schedulers(tid);
        if (auto rc = rpc("CreateTrafficSchedulers", [&](auto* c) { return stub_->CreateTrafficSchedulers(c, ts, &empty); }))
            return rc;
        for (auto& [gid, g] : objects_) {
            if (g.type != PAI_OBJECT_TYPE_GEM_PORT || g.parent != tid) continue;
            const auto qs = queues(gid);
            if (auto rc = rpc("CreateTrafficQueues", [&](auto* c) { return stub_->CreateTrafficQueues(c, qs, &empty); }))
                return rc;
            for (auto& [fid, f] : objects_)
                if (auto* rule = std::get_if<FlowRule>(&f.body); rule && f.parent == gid && rule->admin)
                    if (auto rc = install_flow(fid, *rule)) return rc;
        }
    }
    return sync_traps();
}

pai_status_t Driver::onu_rpc(const char* what, pai_object_id_t oid, const Onu& u,
                             grpc::Status (oo::Openolt::Stub::*fn)(grpc::ClientContext*, const oo::Onu&, oo::Empty*)) {
    oo::Onu req;
    req.set_intf_id(pon_of_onu(oid).index);
    req.set_onu_id(u.onu_id);
    set_sn(req.mutable_serial_number(), u.sn);
    req.set_omcc_encryption(pon_of_onu(oid).encryption);
    oo::Empty empty;
    return rpc(what, [&](auto* c) { return (stub_.get()->*fn)(c, req, &empty); });
}

pai_status_t Driver::sn_rpc(bool disable, pai_object_id_t oid, const Onu& u) {
    oo::InterfaceOnuSerialNumber req;
    req.set_intf_id(pon_of_onu(oid).index);
    set_sn(req.mutable_onu_serial_number(), u.sn);
    oo::Empty empty;
    if (disable)
        return rpc("DisableOnuSerialNumber", [&](auto* c) { return stub_->DisableOnuSerialNumber(c, req, &empty); });
    return rpc("EnableOnuSerialNumber", [&](auto* c) { return stub_->EnableOnuSerialNumber(c, req, &empty); });
}

pai_status_t Driver::set(pai_object_id_t oid, const pai_attribute_t* a) {
    if (!a) return PAI_STATUS_INVALID_PARAMETER;
    std::lock_guard lk(m_);
    auto it = objects_.find(oid);
    if (it == objects_.end()) return PAI_STATUS_INVALID_OBJECT_ID;
    auto& o = it->second;
    if (auto* p = std::get_if<PonPort>(&o.body)) return set_pon(oid, *p, *a);
    if (auto* u = std::get_if<Onu>(&o.body)) return set_onu(oid, *u, *a);
    if (auto* d = std::get_if<DbaProfile>(&o.body)) {
        for (const auto& [id, x] : objects_)
            if (const auto* t = std::get_if<Tcont>(&x.body); t && t->dba == oid) return PAI_STATUS_NOT_SUPPORTED;
        DbaProfile next = *d;
        switch (a->id) {
        case PAI_DBA_PROFILE_ATTR_FIXED_BPS: next.fixed = a->value.u64; break;
        case PAI_DBA_PROFILE_ATTR_ASSURED_BPS: next.assured = a->value.u64; break;
        case PAI_DBA_PROFILE_ATTR_MAX_BPS: next.max = a->value.u64; break;
        case PAI_DBA_PROFILE_ATTR_ADDITIONAL:
            if (a->value.u32 > PAI_DBA_ADDITIONAL_BEST_EFFORT) return PAI_STATUS_INVALID_ATTR_VALUE;
            next.additional = a->value.u32;
            break;
        default: return PAI_STATUS_NOT_SUPPORTED;
        }
        if (next.max == 0 || next.fixed + next.assured > next.max) return PAI_STATUS_INVALID_ATTR_VALUE;
        *d = next;
        return PAI_STATUS_SUCCESS;
    }
    if (auto* g = std::get_if<GemPort>(&o.body)) {
        switch (a->id) {
        case PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT:
            for (const auto& [id, x] : objects_)
                if (const auto* other = std::get_if<GemPort>(&x.body);
                    other && id != oid && a->value.u64 && other->bridge_port == a->value.u64)
                    return PAI_STATUS_ITEM_ALREADY_EXISTS;
            g->bridge_port = a->value.u64;
            return PAI_STATUS_SUCCESS;
        case PAI_GEM_PORT_ATTR_ENCRYPTED: {
            if (g->encrypted == a->value.booldata) return PAI_STATUS_SUCCESS;
            if (!registered(oid)) {
                g->encrypted = a->value.booldata;
                return PAI_STATUS_SUCCESS;
            }
            // The queue carries the flag: replace it.
            oo::Empty empty;
            const auto old = queues(oid);
            if (auto rc = rpc("RemoveTrafficQueues", [&](auto* c) { return stub_->RemoveTrafficQueues(c, old, &empty); }))
                return rc;
            g->encrypted = a->value.booldata;
            const auto req = queues(oid);
            return rpc("CreateTrafficQueues", [&](auto* c) { return stub_->CreateTrafficQueues(c, req, &empty); });
        }
        default: return PAI_STATUS_NOT_SUPPORTED;
        }
    }
    const auto not_settable = a->id < PAI_ATTR_CUSTOM_RANGE_START ? PAI_STATUS_ATTR_NOT_SETTABLE
                                                                   : PAI_STATUS_INVALID_ATTRIBUTE;
    if (auto* f = std::get_if<FlowRule>(&o.body)) {
        if (a->id != PAI_FLOW_ATTR_ADMIN_STATE) return not_settable;
        if (a->value.booldata == f->admin) return PAI_STATUS_SUCCESS;
        if (!registered(oid)) {
        } else if (a->value.booldata) {
            if (auto rc = install_flow(oid, *f)) return rc;
        } else {
            if (auto rc = flow_rpc(false, data_flow(oid))) return rc;
            f->flow_id = 0;
        }
        f->admin = a->value.booldata;
        return PAI_STATUS_SUCCESS;
    }
    if (auto* t = std::get_if<TrapRule>(&o.body)) {
        switch (a->id) {
        case PAI_TRAP_ATTR_ACTION:
            if (a->value.u32 > PAI_TRAP_ACTION_DROP) return PAI_STATUS_INVALID_ATTR_VALUE;
            return a->value.u32 == PAI_TRAP_ACTION_TRAP ? PAI_STATUS_SUCCESS : PAI_STATUS_NOT_SUPPORTED;
        case PAI_TRAP_ATTR_RATE_PPS:
            t->rate_pps = a->value.u32;
            t->tokens = std::min<double>(t->tokens, t->rate_pps);
            return PAI_STATUS_SUCCESS;
        case PAI_TRAP_ATTR_ADMIN_STATE: {
            if (a->value.booldata == t->admin) return PAI_STATUS_SUCCESS;
            t->admin = a->value.booldata;
            auto rc = sync_traps();
            if (rc != PAI_STATUS_SUCCESS) {
                t->admin = !t->admin;
                sync_traps();
            }
            return rc;
        }
        default: return not_settable;
        }
    }
    return PAI_STATUS_NOT_SUPPORTED;
}

pai_status_t Driver::set_pon(pai_object_id_t, PonPort& p, const pai_attribute_t& a) {
    const auto& v = a.value;
    switch (a.id) {
    case PAI_PON_PORT_ATTR_ADMIN_STATE: {
        if (v.booldata == p.admin) return PAI_STATUS_SUCCESS;
        oo::Interface intf;
        intf.set_intf_id(p.index);
        oo::Empty empty;
        auto rc = v.booldata ? rpc("EnablePonIf", [&](auto* c) { return stub_->EnablePonIf(c, intf, &empty); })
                             : rpc("DisablePonIf", [&](auto* c) { return stub_->DisablePonIf(c, intf, &empty); });
        if (rc == PAI_STATUS_SUCCESS) p.admin = v.booldata;
        return rc;
    }
    case PAI_PON_PORT_ATTR_AUTH_MODE:
        return v.u32 == PAI_AUTH_MODE_SERIAL_NUMBER ? PAI_STATUS_SUCCESS : PAI_STATUS_NOT_SUPPORTED;
    case PAI_PON_PORT_ATTR_ENCRYPTION: p.encryption = v.booldata; return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_KEY_ROTATE_SEC: return v.u32 ? PAI_STATUS_NOT_SUPPORTED : PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_KEEPALIVE_MS: p.keepalive_ms = v.u32; return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_LOS_THRESHOLD: p.los_threshold = v.u32; return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_SF_THRESHOLD:
        if (v.u32 < 3 || v.u32 > 8 || p.sd <= v.u32) return PAI_STATUS_INVALID_ATTR_VALUE;
        p.sf = v.u32;
        return PAI_STATUS_SUCCESS;
    case PAI_PON_PORT_ATTR_SD_THRESHOLD:
        if (v.u32 < 4 || v.u32 > 10 || v.u32 <= p.sf) return PAI_STATUS_INVALID_ATTR_VALUE;
        p.sd = v.u32;
        return PAI_STATUS_SUCCESS;
    default: return PAI_STATUS_NOT_SUPPORTED;
    }
}

pai_status_t Driver::set_onu(pai_object_id_t oid, Onu& u, const pai_attribute_t& a) {
    std::vector<Note> out;
    pai_status_t rc = PAI_STATUS_SUCCESS;
    switch (a.id) {
    case PAI_ONU_ATTR_PASSWORD: u.password = a.value.chardata; return PAI_STATUS_SUCCESS;
    case PAI_ONU_ATTR_ADMIN_STATE:
        if (a.value.booldata == u.admin) return PAI_STATUS_SUCCESS;
        if (a.value.booldata) {
            rc = register_onu(oid, u);
        } else {
            rc = onu_rpc("DeactivateOnu", oid, u, &oo::Openolt::Stub::DeactivateOnu);
            // Deactivate_ONU-ID is the OLT's command: the ONU is down now.
            if (rc == PAI_STATUS_SUCCESS) onu_state(oid, u, PAI_ONU_STATE_O1, out);
        }
        if (rc == PAI_STATUS_SUCCESS) u.admin = a.value.booldata;
        break;
    case PAI_ONU_ATTR_DISABLED:
        if (a.value.booldata == u.disabled) return PAI_STATUS_SUCCESS;
        u.disabled = a.value.booldata;
        if (u.registered) rc = sn_rpc(u.disabled, oid, u);
        if (rc != PAI_STATUS_SUCCESS) {
            u.disabled = !u.disabled;
            return rc;
        }
        // Disable_Serial_Number likewise: the ONU stops in O7.
        if (u.disabled) onu_state(oid, u, PAI_ONU_STATE_O7, out);
        else if (u.state == PAI_ONU_STATE_O7) onu_state(oid, u, PAI_ONU_STATE_O1, out);
        break;
    case PAI_ONU_ATTR_CHANNEL_TERMINATION: return a.value.oid ? PAI_STATUS_NOT_SUPPORTED : PAI_STATUS_SUCCESS;
    default: return PAI_STATUS_NOT_SUPPORTED;
    }
    deliver(std::move(out));
    return rc;
}

// --- Get -----------------------------------------------------------------------

pai_status_t Driver::get(pai_object_id_t oid, uint32_t n, pai_attribute_t* a) {
    if (n && !a) return PAI_STATUS_INVALID_PARAMETER;
    std::lock_guard lk(m_);
    auto it = objects_.find(oid);
    if (it == objects_.end()) return PAI_STATUS_INVALID_OBJECT_ID;
    const auto& o = it->second;
    for (uint32_t i = 0; i < n; ++i) {
        auto& v = a[i].value;
        const auto id = a[i].id;
        switch (o.type) {
        case PAI_OBJECT_TYPE_OLT:
            switch (id) {
            case PAI_OLT_ATTR_VENDOR: put_chars(v, info_.vendor()); break;
            case PAI_OLT_ATTR_MODEL: put_chars(v, info_.model()); break;
            case PAI_OLT_ATTR_MAX_PON_PORTS: v.u32 = info_.pon_ports(); break;
            case PAI_OLT_ATTR_OMCI_FORMAT: v.u32 = PAI_OMCI_FORMAT_G988_BINARY; break;
            case PAI_OLT_ATTR_DRIVER_VERSION:
                put_chars(v, std::string(PAI_PROJECT_VERSION) + " agent " + info_.firmware_version());
                break;
            case PAI_OLT_ATTR_WARM_BOOT:
            case PAI_OLT_ATTR_RECONCILING:
            case PAI_OLT_ATTR_MULTICAST_GEM: v.booldata = false; break;
            default: return PAI_STATUS_NOT_SUPPORTED;
            }
            break;
        case PAI_OBJECT_TYPE_PON_PORT: {
            const auto& p = std::get<PonPort>(o.body);
            switch (id) {
            case PAI_PON_PORT_ATTR_INDEX: v.u32 = p.index; break;
            case PAI_PON_PORT_ATTR_TECH: v.u32 = p.tech; break;
            case PAI_PON_PORT_ATTR_ADMIN_STATE: v.booldata = p.admin; break;
            case PAI_PON_PORT_ATTR_OPER_STATUS: v.u32 = p.oper; break;
            case PAI_PON_PORT_ATTR_AUTH_MODE: v.u32 = PAI_AUTH_MODE_SERIAL_NUMBER; break;
            case PAI_PON_PORT_ATTR_ENCRYPTION: v.booldata = p.encryption; break;
            case PAI_PON_PORT_ATTR_KEY_ROTATE_SEC: v.u32 = 0; break;
            case PAI_PON_PORT_ATTR_KEEPALIVE_MS: v.u32 = p.keepalive_ms; break;
            case PAI_PON_PORT_ATTR_LOS_THRESHOLD: v.u32 = p.los_threshold; break;
            case PAI_PON_PORT_ATTR_ONU_COUNT: {
                uint32_t count = 0;
                for (const auto& [x, y] : objects_) count += y.type == PAI_OBJECT_TYPE_ONU && y.parent == oid;
                v.u32 = count;
                break;
            }
            case PAI_PON_PORT_ATTR_MIN_ONU_ID: v.u16 = static_cast<uint16_t>(onu_ids_.lo); break;
            case PAI_PON_PORT_ATTR_MAX_ONU_ID: v.u16 = static_cast<uint16_t>(onu_ids_.hi); break;
            case PAI_PON_PORT_ATTR_MIN_ALLOC_ID: v.u16 = static_cast<uint16_t>(alloc_ids_.lo); break;
            case PAI_PON_PORT_ATTR_MAX_ALLOC_ID: v.u16 = static_cast<uint16_t>(alloc_ids_.hi); break;
            case PAI_PON_PORT_ATTR_MIN_GEM_ID: v.u16 = static_cast<uint16_t>(gem_ids_.lo); break;
            case PAI_PON_PORT_ATTR_MAX_GEM_ID: v.u16 = static_cast<uint16_t>(gem_ids_.hi); break;
            case PAI_PON_PORT_ATTR_SF_THRESHOLD: v.u32 = p.sf; break;
            case PAI_PON_PORT_ATTR_SD_THRESHOLD: v.u32 = p.sd; break;
            case PAI_PON_PORT_ATTR_CHANNEL_GROUP: v.oid = PAI_NULL_OBJECT_ID; break;
            default: return PAI_STATUS_NOT_SUPPORTED;
            }
            break;
        }
        case PAI_OBJECT_TYPE_ONU: {
            const auto& u = std::get<Onu>(o.body);
            switch (id) {
            case PAI_ONU_ATTR_PON_PORT:
            case PAI_ONU_ATTR_ACTIVE_CHANNEL_TERMINATION: v.oid = o.parent; break;
            case PAI_ONU_ATTR_SERIAL_NUMBER: v.sn = u.sn; break;
            case PAI_ONU_ATTR_ONU_ID: v.u16 = u.onu_id; break;
            case PAI_ONU_ATTR_PASSWORD: put_chars(v, u.password); break;
            case PAI_ONU_ATTR_ADMIN_STATE: v.booldata = u.admin; break;
            case PAI_ONU_ATTR_STATE: v.u32 = u.state; break;
            case PAI_ONU_ATTR_OMCC_GEM_ID:
                // The OMCC XGEM Port-ID is the ONU-ID from XG-PON on (G.987.3, G.9807.1).
                if (tech_ == PAI_PON_TECH_GPON) return PAI_STATUS_NOT_SUPPORTED;
                v.u16 = u.onu_id;
                break;
            case PAI_ONU_ATTR_LAST_FAIL: v.u32 = u.last_fail; break;
            case PAI_ONU_ATTR_CHANNEL_TERMINATION: v.oid = PAI_NULL_OBJECT_ID; break;
            case PAI_ONU_ATTR_DISABLED: v.booldata = u.disabled; break;
            default: return PAI_STATUS_NOT_SUPPORTED;
            }
            break;
        }
        case PAI_OBJECT_TYPE_DBA_PROFILE: {
            const auto& d = std::get<DbaProfile>(o.body);
            switch (id) {
            case PAI_DBA_PROFILE_ATTR_FIXED_BPS: v.u64 = d.fixed; break;
            case PAI_DBA_PROFILE_ATTR_ASSURED_BPS: v.u64 = d.assured; break;
            case PAI_DBA_PROFILE_ATTR_MAX_BPS: v.u64 = d.max; break;
            case PAI_DBA_PROFILE_ATTR_ADDITIONAL: v.u32 = d.additional; break;
            default: return PAI_STATUS_NOT_SUPPORTED;
            }
            break;
        }
        case PAI_OBJECT_TYPE_TCONT: {
            const auto& t = std::get<Tcont>(o.body);
            switch (id) {
            case PAI_TCONT_ATTR_ONU: v.oid = o.parent; break;
            case PAI_TCONT_ATTR_ALLOC_ID: v.u16 = t.alloc_id; break;
            case PAI_TCONT_ATTR_DBA_PROFILE: v.oid = t.dba; break;
            case PAI_TCONT_ATTR_STATE: v.u32 = t.state; break;
            default: return PAI_STATUS_NOT_SUPPORTED;
            }
            break;
        }
        case PAI_OBJECT_TYPE_GEM_PORT: {
            const auto& g = std::get<GemPort>(o.body);
            switch (id) {
            case PAI_GEM_PORT_ATTR_TCONT: v.oid = o.parent; break;
            case PAI_GEM_PORT_ATTR_GEM_ID: v.u16 = g.gem_id; break;
            case PAI_GEM_PORT_ATTR_DIRECTION: v.u32 = g.direction; break;
            case PAI_GEM_PORT_ATTR_ENCRYPTED: v.booldata = g.encrypted; break;
            case PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT: v.u64 = g.bridge_port; break;
            case PAI_GEM_PORT_ATTR_INTERNAL_TAG: v.u16 = 0; break;
            default: return PAI_STATUS_NOT_SUPPORTED;
            }
            break;
        }
        case PAI_OBJECT_TYPE_FLOW: {
            const auto& f = std::get<FlowRule>(o.body);
            switch (id) {
            case PAI_FLOW_ATTR_GEM_PORT: v.oid = o.parent; break;
            case PAI_FLOW_ATTR_DIRECTION: v.u32 = f.direction; break;
            case PAI_FLOW_ATTR_MATCH_OUTER_VID: v.u16 = f.outer; break;
            case PAI_FLOW_ATTR_MATCH_INNER_VID: v.u16 = f.inner; break;
            case PAI_FLOW_ATTR_MATCH_OUTER_PCP: v.u8 = f.pcp; break;
            case PAI_FLOW_ATTR_MATCH_ETHERTYPE: v.u16 = f.ethertype; break;
            case PAI_FLOW_ATTR_VLAN_ACTION: v.u32 = f.action; break;
            case PAI_FLOW_ATTR_ACTION_VID: v.u16 = f.action_vid; break;
            case PAI_FLOW_ATTR_ACTION_PCP: v.u8 = f.action_pcp; break;
            case PAI_FLOW_ATTR_PRIORITY: v.u32 = f.priority; break;
            case PAI_FLOW_ATTR_ADMIN_STATE: v.booldata = f.admin; break;
            default: return PAI_STATUS_INVALID_ATTRIBUTE;
            }
            break;
        }
        case PAI_OBJECT_TYPE_TRAP: {
            const auto& t = std::get<TrapRule>(o.body);
            switch (id) {
            case PAI_TRAP_ATTR_SCOPE: v.oid = o.parent; break;
            case PAI_TRAP_ATTR_PROTOCOL: v.u32 = t.protocol; break;
            case PAI_TRAP_ATTR_MATCH_OUTER_VID: v.u16 = t.outer; break;
            case PAI_TRAP_ATTR_MATCH_ETHERTYPE: v.u16 = t.ethertype; break;
            case PAI_TRAP_ATTR_MATCH_IP_PROTOCOL: v.u8 = t.ip_protocol; break;
            case PAI_TRAP_ATTR_MATCH_L4_PORT: v.u16 = t.l4_port; break;
            case PAI_TRAP_ATTR_ACTION: v.u32 = PAI_TRAP_ACTION_TRAP; break;
            case PAI_TRAP_ATTR_RATE_PPS: v.u32 = t.rate_pps; break;
            case PAI_TRAP_ATTR_ADMIN_STATE: v.booldata = t.admin; break;
            default: return PAI_STATUS_INVALID_ATTRIBUTE;
            }
            break;
        }
        default: return PAI_STATUS_NOT_SUPPORTED;
        }
    }
    return PAI_STATUS_SUCCESS;
}

// --- Statistics ----------------------------------------------------------------

pai_status_t Driver::stats(pai_object_id_t oid, uint32_t n, const pai_stat_id_t* ids, uint64_t* out) {
    if (n && (!ids || !out)) return PAI_STATUS_INVALID_PARAMETER;
    std::lock_guard lk(m_);
    auto it = objects_.find(oid);
    if (it == objects_.end()) return PAI_STATUS_INVALID_OBJECT_ID;
    const auto& o = it->second;
    // The PHY counters of one ONU, from the agent.
    auto phy = [&](pai_object_id_t onu, oo::OnuStatistics* s) {
        const auto& u = std::get<Onu>(objects_.at(onu).body);
        if (!u.registered) return PAI_STATUS_SUCCESS;  // nothing received yet
        oo::Onu req;
        req.set_intf_id(pon_of_onu(onu).index);
        req.set_onu_id(u.onu_id);
        return rpc("GetOnuStatistics", [&](auto* c) { return stub_->GetOnuStatistics(c, req, s); });
    };
    auto phy_value = [](const oo::OnuStatistics& s, pai_stat_id_t id) -> std::optional<uint64_t> {
        switch (id) {
        case PAI_ONU_STAT_US_BITS: return s.bip_units();
        case PAI_ONU_STAT_FEC_CODEWORDS: return s.fec_codewords();
        case PAI_ONU_STAT_FEC_CORRECTED_CODEWORDS: return s.fec_codewords_corrected();
        case PAI_ONU_STAT_FEC_UNCORRECTABLE_CODEWORDS: return s.fec_codewords_uncorrectable();
        case PAI_ONU_STAT_FEC_CORRECTED_SYMBOLS: return s.fec_corrected_symbols();
        case PAI_ONU_STAT_BIP_ERRORS: return s.bip_errors();
        case PAI_ONU_STAT_PLOAM_RX: return s.rx_ploams_non_idle();
        default: return std::nullopt;
        }
    };
    switch (o.type) {
    case PAI_OBJECT_TYPE_ONU: {
        const auto& u = std::get<Onu>(o.body);
        std::optional<oo::OnuStatistics> s;
        for (uint32_t i = 0; i < n; ++i) {
            switch (ids[i]) {
            case PAI_ONU_STAT_ACTIVATIONS: out[i] = u.activations; continue;
            case PAI_ONU_STAT_LOS_EVENTS: out[i] = u.los_events; continue;
            case PAI_ONU_STAT_OMCI_TX: out[i] = u.omci_tx; continue;
            case PAI_ONU_STAT_OMCI_RX: out[i] = u.omci_rx; continue;
            default: break;
            }
            if (!s) {
                s.emplace();
                if (auto rc = phy(oid, &*s)) return rc;
            }
            auto v = phy_value(*s, ids[i]);
            if (!v) return PAI_STATUS_NOT_SUPPORTED;
            out[i] = *v;
        }
        return PAI_STATUS_SUCCESS;
    }
    case PAI_OBJECT_TYPE_PON_PORT: {
        std::optional<std::vector<oo::OnuStatistics>> all;
        for (uint32_t i = 0; i < n; ++i) {
            uint64_t sum = 0;
            pai_stat_id_t onu_stat;
            switch (ids[i]) {
            case PAI_PON_PORT_STAT_OMCI_TX:
            case PAI_PON_PORT_STAT_OMCI_RX:
                for (const auto& [x, y] : objects_)
                    if (const auto* u = std::get_if<Onu>(&y.body); u && y.parent == oid)
                        sum += ids[i] == PAI_PON_PORT_STAT_OMCI_TX ? u->omci_tx : u->omci_rx;
                out[i] = sum;
                continue;
            case PAI_PON_PORT_STAT_US_BITS: onu_stat = PAI_ONU_STAT_US_BITS; break;
            case PAI_PON_PORT_STAT_US_FEC_CODEWORDS: onu_stat = PAI_ONU_STAT_FEC_CODEWORDS; break;
            case PAI_PON_PORT_STAT_US_FEC_CORRECTED_CODEWORDS: onu_stat = PAI_ONU_STAT_FEC_CORRECTED_CODEWORDS; break;
            case PAI_PON_PORT_STAT_US_FEC_UNCORRECTABLE_CODEWORDS:
                onu_stat = PAI_ONU_STAT_FEC_UNCORRECTABLE_CODEWORDS;
                break;
            case PAI_PON_PORT_STAT_US_BIP_ERRORS: onu_stat = PAI_ONU_STAT_BIP_ERRORS; break;
            default: return PAI_STATUS_NOT_SUPPORTED;
            }
            if (!all) {
                all.emplace();
                for (const auto& [x, y] : objects_) {
                    const auto* u = std::get_if<Onu>(&y.body);
                    if (!u || y.parent != oid) continue;
                    if (auto rc = phy(x, &all->emplace_back())) return rc;
                }
            }
            for (const auto& s : *all) sum += *phy_value(s, onu_stat);
            out[i] = sum;
        }
        return PAI_STATUS_SUCCESS;
    }
    case PAI_OBJECT_TYPE_GEM_PORT: {
        const auto& g = std::get<GemPort>(o.body);
        const auto onu = objects_.at(o.parent).parent;
        oo::OnuPacket req;
        req.set_intf_id(pon_of_onu(onu).index);
        req.set_onu_id(std::get<Onu>(objects_.at(onu).body).onu_id);
        req.set_gemport_id(g.gem_id);
        oo::GemPortStatistics s;
        if (!registered(oid)) {
        } else if (auto rc = rpc("GetGemPortStatistics", [&](auto* c) { return stub_->GetGemPortStatistics(c, req, &s); }))
            return rc;
        for (uint32_t i = 0; i < n; ++i) {
            switch (ids[i]) {
            case PAI_GEM_PORT_STAT_US_FRAMES: out[i] = s.rx_packets(); break;
            case PAI_GEM_PORT_STAT_US_BYTES: out[i] = s.rx_bytes(); break;
            case PAI_GEM_PORT_STAT_DS_FRAMES: out[i] = s.tx_packets(); break;
            case PAI_GEM_PORT_STAT_DS_BYTES: out[i] = s.tx_bytes(); break;
            default: return PAI_STATUS_NOT_SUPPORTED;
            }
        }
        return PAI_STATUS_SUCCESS;
    }
    case PAI_OBJECT_TYPE_TRAP: {
        const auto& t = std::get<TrapRule>(o.body);
        for (uint32_t i = 0; i < n; ++i) {
            switch (ids[i]) {
            case PAI_TRAP_STAT_PACKETS: out[i] = t.packets; break;
            case PAI_TRAP_STAT_RATE_DROPS: out[i] = t.rate_drops; break;
            case PAI_TRAP_STAT_DROPS: out[i] = 0; break;
            default: return PAI_STATUS_NOT_SUPPORTED;
            }
        }
        return PAI_STATUS_SUCCESS;
    }
    default: return PAI_STATUS_NOT_SUPPORTED;
    }
}

pai_object_type_t Driver::type_of(pai_object_id_t oid) {
    std::lock_guard lk(m_);
    auto it = objects_.find(oid);
    return it == objects_.end() ? PAI_OBJECT_TYPE_NULL : it->second.type;
}

pai_status_t Driver::capability(pai_object_type_t type, pai_attr_id_t attr, pai_attr_capability_t* cap) {
    if (!cap) return PAI_STATUS_INVALID_PARAMETER;
    *cap = {};
    auto range = [&](uint64_t lo, uint64_t hi) {
        cap->has_range = true;
        cap->min_value = lo;
        cap->max_value = hi;
    };
    auto flags = [&](bool create, bool set, bool get = true) {
        cap->create_implemented = create;
        cap->set_implemented = set;
        cap->get_implemented = get;
        return PAI_STATUS_SUCCESS;
    };
    switch (type) {
    case PAI_OBJECT_TYPE_OLT:
        if (attr > PAI_OLT_ATTR_MULTICAST_GEM) return PAI_STATUS_INVALID_ATTRIBUTE;
        return flags(false, false);
    case PAI_OBJECT_TYPE_PON_PORT:
        switch (attr) {
        case PAI_PON_PORT_ATTR_INDEX: range(0, info_.pon_ports() ? info_.pon_ports() - 1 : 0); return flags(true, false);
        case PAI_PON_PORT_ATTR_TECH: return flags(true, false);
        case PAI_PON_PORT_ATTR_ADMIN_STATE:
        case PAI_PON_PORT_ATTR_ENCRYPTION:
        case PAI_PON_PORT_ATTR_KEEPALIVE_MS:
        case PAI_PON_PORT_ATTR_LOS_THRESHOLD: return flags(true, true);
        case PAI_PON_PORT_ATTR_SF_THRESHOLD: range(3, 8); return flags(true, true);
        case PAI_PON_PORT_ATTR_SD_THRESHOLD: range(4, 10); return flags(true, true);
        case PAI_PON_PORT_ATTR_AUTH_MODE:
        case PAI_PON_PORT_ATTR_KEY_ROTATE_SEC: return flags(false, false);
        case PAI_PON_PORT_ATTR_CHANNEL_GROUP:
        case PAI_PON_PORT_ATTR_CHANNEL_ID: return flags(false, false, false);
        default: return attr <= PAI_PON_PORT_ATTR_CHANNEL_ID ? flags(false, false) : PAI_STATUS_INVALID_ATTRIBUTE;
        }
    case PAI_OBJECT_TYPE_ONU:
        switch (attr) {
        case PAI_ONU_ATTR_SERIAL_NUMBER: return flags(true, false);
        case PAI_ONU_ATTR_ONU_ID: range(onu_ids_.lo, onu_ids_.hi); return flags(true, false);
        case PAI_ONU_ATTR_PASSWORD:
        case PAI_ONU_ATTR_ADMIN_STATE:
        case PAI_ONU_ATTR_DISABLED: return flags(true, true);
        case PAI_ONU_ATTR_EQD:
        case PAI_ONU_ATTR_POWER_MW:
        case PAI_ONU_ATTR_CHANNEL_TERMINATION: return flags(false, false, false);
        case PAI_ONU_ATTR_OMCC_GEM_ID: return flags(false, false, tech_ != PAI_PON_TECH_GPON);
        default: return attr <= PAI_ONU_ATTR_DISABLED ? flags(false, false) : PAI_STATUS_INVALID_ATTRIBUTE;
        }
    case PAI_OBJECT_TYPE_TCONT:
        if (attr > PAI_TCONT_ATTR_STATE) return PAI_STATUS_INVALID_ATTRIBUTE;
        if (attr == PAI_TCONT_ATTR_ALLOC_ID) range(alloc_ids_.lo, alloc_ids_.hi);
        return flags(attr == PAI_TCONT_ATTR_ALLOC_ID || attr == PAI_TCONT_ATTR_DBA_PROFILE, false);
    case PAI_OBJECT_TYPE_GEM_PORT:
        switch (attr) {
        case PAI_GEM_PORT_ATTR_GEM_ID: range(gem_ids_.lo, gem_ids_.hi); return flags(true, false);
        case PAI_GEM_PORT_ATTR_DIRECTION: return flags(true, false);
        case PAI_GEM_PORT_ATTR_ENCRYPTED:
        case PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT: return flags(true, true);
        case PAI_GEM_PORT_ATTR_INTERNAL_TAG: return flags(false, false, false);
        default: return attr == PAI_GEM_PORT_ATTR_TCONT ? flags(false, false) : PAI_STATUS_INVALID_ATTRIBUTE;
        }
    case PAI_OBJECT_TYPE_DBA_PROFILE:
        if (attr > PAI_DBA_PROFILE_ATTR_ADDITIONAL) return PAI_STATUS_INVALID_ATTRIBUTE;
        return flags(true, true);
    case PAI_OBJECT_TYPE_FLOW:
        if (attr > PAI_FLOW_ATTR_ADMIN_STATE) return PAI_STATUS_INVALID_ATTRIBUTE;
        if (attr == PAI_FLOW_ATTR_DIRECTION) range(0, PAI_FLOW_DIRECTION_DOWNSTREAM);
        if (attr == PAI_FLOW_ATTR_VLAN_ACTION) range(0, PAI_FLOW_VLAN_ACTION_TRANSLATE);
        return flags(attr != PAI_FLOW_ATTR_GEM_PORT, attr == PAI_FLOW_ATTR_ADMIN_STATE);
    case PAI_OBJECT_TYPE_TRAP:
        if (attr > PAI_TRAP_ATTR_ADMIN_STATE) return PAI_STATUS_INVALID_ATTRIBUTE;
        if (attr == PAI_TRAP_ATTR_ACTION) range(PAI_TRAP_ACTION_TRAP, PAI_TRAP_ACTION_TRAP);
        return flags(attr != PAI_TRAP_ATTR_SCOPE, attr >= PAI_TRAP_ATTR_ACTION);
    default: return PAI_STATUS_NOT_SUPPORTED;
    }
}

pai_status_t Driver::packet_send(pai_object_id_t gem, const uint8_t* data, uint32_t n) {
    if (!data || n < 14) return PAI_STATUS_INVALID_PARAMETER;
    std::lock_guard lk(m_);
    const auto* g = body<GemPort>(gem);
    if (!g) return PAI_STATUS_INVALID_OBJECT_ID;
    const auto tcont = objects_.at(gem).parent;
    const auto onu = objects_.at(tcont).parent;
    const auto& u = std::get<Onu>(objects_.at(onu).body);
    if (u.state != PAI_ONU_STATE_O5) return PAI_STATUS_UNINITIALIZED;
    const auto index = pon_of_onu(onu).index;
    oo::OnuPacket req;
    req.set_intf_id(index);
    req.set_onu_id(u.onu_id);
    req.set_port_no(port_no(index, u.onu_id));
    req.set_gemport_id(g->gem_id);
    req.set_alloc_id(std::get<Tcont>(objects_.at(tcont).body).alloc_id);
    req.set_pkt(std::string(reinterpret_cast<const char*>(data), n));
    oo::Empty empty;
    return rpc("OnuPacketOut", [&](auto* c) { return stub_->OnuPacketOut(c, req, &empty); });
}

pai_status_t Driver::omci_send(pai_object_id_t onu, const uint8_t* data, uint32_t n) {
    if (!data || !n) return PAI_STATUS_INVALID_PARAMETER;
    std::lock_guard lk(m_);
    auto* u = body<Onu>(onu);
    if (!u) return PAI_STATUS_INVALID_OBJECT_ID;
    if (!u->registered) return PAI_STATUS_UNINITIALIZED;
    // OpenOLT agents take OMCI from the adapter in hex.
    oo::OmciMsg req;
    req.set_intf_id(pon_of_onu(onu).index);
    req.set_onu_id(u->onu_id);
    req.set_pkt(hex(data, n));
    oo::Empty empty;
    auto rc = rpc("OmciMsgOut", [&](auto* c) { return stub_->OmciMsgOut(c, req, &empty); });
    if (rc == PAI_STATUS_SUCCESS) ++u->omci_tx;
    return rc;
}

}  // namespace

// --- C ABI ---------------------------------------------------------------------

struct pai_drv_ctx_t {
    Driver driver;
};

namespace {

pai_status_t initialize(const pai_drv_init_t* init, pai_drv_ctx_t** ctx, pai_object_id_t* olt) {
    if (!ctx) return PAI_STATUS_INVALID_PARAMETER;
    auto* c = new (std::nothrow) pai_drv_ctx_t;
    if (!c) return PAI_STATUS_NO_MEMORY;
    pai_status_t rc;
    try {
        rc = c->driver.init(init, olt);
    } catch (...) {
        rc = PAI_STATUS_INVALID_PARAMETER;
    }
    if (rc != PAI_STATUS_SUCCESS) {
        c->driver.stop();
        delete c;
        return rc;
    }
    *ctx = c;
    return PAI_STATUS_SUCCESS;
}

void shutdown(pai_drv_ctx_t* ctx) {
    if (!ctx) return;
    ctx->driver.stop();
    delete ctx;
}

pai_status_t create_object(pai_drv_ctx_t* ctx, pai_object_type_t type, pai_object_id_t parent, uint32_t n,
                           const pai_attribute_t* attrs, pai_object_id_t* oid) {
    return ctx->driver.create(type, parent, n, attrs, oid);
}
pai_status_t remove_object(pai_drv_ctx_t* ctx, pai_object_id_t oid) { return ctx->driver.remove(oid); }
pai_status_t set_attribute(pai_drv_ctx_t* ctx, pai_object_id_t oid, const pai_attribute_t* attr) {
    return ctx->driver.set(oid, attr);
}
pai_status_t get_attribute(pai_drv_ctx_t* ctx, pai_object_id_t oid, uint32_t n, pai_attribute_t* attrs) {
    return ctx->driver.get(oid, n, attrs);
}
pai_status_t get_stats(pai_drv_ctx_t* ctx, pai_object_id_t oid, uint32_t n, const pai_stat_id_t* ids,
                       uint64_t* counters) {
    return ctx->driver.stats(oid, n, ids, counters);
}
pai_object_type_t object_type_query(pai_drv_ctx_t* ctx, pai_object_id_t oid) { return ctx->driver.type_of(oid); }
pai_status_t query_object_support(pai_drv_ctx_t*, pai_object_type_t type, bool* supported) {
    if (!supported) return PAI_STATUS_INVALID_PARAMETER;
    *supported = (type >= PAI_OBJECT_TYPE_OLT && type <= PAI_OBJECT_TYPE_DBA_PROFILE) ||
                 type == PAI_OBJECT_TYPE_FLOW || type == PAI_OBJECT_TYPE_TRAP;
    return PAI_STATUS_SUCCESS;
}
pai_status_t query_attr_capability(pai_drv_ctx_t* ctx, pai_object_type_t type, pai_attr_id_t attr,
                                   pai_attr_capability_t* cap) {
    return ctx->driver.capability(type, attr, cap);
}
pai_status_t omci_send(pai_drv_ctx_t* ctx, pai_object_id_t onu, const uint8_t* data, uint32_t n) {
    return ctx->driver.omci_send(onu, data, n);
}
pai_status_t packet_send(pai_drv_ctx_t* ctx, pai_object_id_t gem, const uint8_t* data, uint32_t n) {
    return ctx->driver.packet_send(gem, data, n);
}

const pai_drv_api_t kApi = {
    PAI_API_VERSION,
    "openolt",
    initialize,
    shutdown,
    create_object,
    remove_object,
    set_attribute,
    get_attribute,
    get_stats,
    object_type_query,
    query_object_support,
    query_attr_capability,
    omci_send,
    nullptr,  // create_objects_bulk
    nullptr,  // shutdown_warm
    nullptr,  // reconcile_end
    packet_send,
};

}  // namespace

extern "C" __attribute__((visibility("default"))) const pai_drv_api_t* pai_drv_get_api(void) { return &kApi; }
