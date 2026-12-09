// PAI northbound API - context, objects and events.
// SPDX-License-Identifier: Apache-2.0
module;

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <pai/drv/pai_drv.h>

export module pai:api;

import :base;
import :async;
import :metadata;

export namespace pai {

// Driver configuration, passed through to pai_drv_init_t::config.
using Config = std::vector<std::pair<std::string, std::string>>;
using AttrList = std::vector<std::pair<AttrId, Value>>;

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

enum class EventKind : std::uint32_t {
    OnuDiscovered = PAI_NOTIFICATION_ONU_DISCOVERED,
    OnuStateChanged = PAI_NOTIFICATION_ONU_STATE_CHANGE,
    OnuActivationFailed = PAI_NOTIFICATION_ONU_ACTIVATION_FAILED,
    OnuAlarmChanged = PAI_NOTIFICATION_ONU_ALARM,
    OmciReceived = PAI_NOTIFICATION_OMCI_RX,
    KeyRotated = PAI_NOTIFICATION_KEY_ROTATED,
    PonStateChanged = PAI_NOTIFICATION_PON_STATE_CHANGE,
    TcontStateChanged = PAI_NOTIFICATION_TCONT_STATE_CHANGE,
    ProtectionSwitched = PAI_NOTIFICATION_PROTECTION_SWITCH,
    OnuTuned = PAI_NOTIFICATION_ONU_TUNED,
    PacketReceived = PAI_NOTIFICATION_PACKET_RX,
};

enum class ProtectionCommand : std::uint32_t {
    Clear = PAI_PROTECTION_COMMAND_CLEAR,
    Lockout = PAI_PROTECTION_COMMAND_LOCKOUT,
    ForcedSwitch = PAI_PROTECTION_COMMAND_FORCED_SWITCH,
    ManualSwitch = PAI_PROTECTION_COMMAND_MANUAL_SWITCH,
};

enum class SwitchReason : std::uint32_t {
    SignalFail = PAI_PROTECTION_SWITCH_SIGNAL_FAIL,
    WtrExpired = PAI_PROTECTION_SWITCH_WTR_EXPIRED,
    Command = PAI_PROTECTION_SWITCH_COMMAND,
};

std::string_view to_string(EventKind k) noexcept;

struct OnuDiscovered {
    SerialNumber serial;
    std::uint8_t us_line_rate = 0;
};
struct OnuStateChanged {
    OnuState from = OnuState::Unknown;
    OnuState to = OnuState::Unknown;
};
struct OnuActivationFailed {
    ActivationFailure reason = ActivationFailure::None;
};
struct OnuAlarmChanged {
    OnuAlarm alarm = OnuAlarm::Los;
    bool raised = false;
};
struct OmciReceived {
    std::vector<std::uint8_t> data;
};
struct KeyRotated {
    std::uint8_t key_index = 0;
};
struct PonStateChanged {
    OperStatus status = OperStatus::Unknown;
};
struct TcontStateChanged {
    TcontState state = TcontState::Pending;
};
// Event::object is the group, Event::pon the newly active port.
struct ProtectionSwitched {
    ObjectId from;
    SwitchReason reason = SwitchReason::SignalFail;
};
// Event::pon is the channel termination the ONU is on afterwards (API 0.3).
struct OnuTuned {
    ObjectId from;
    bool success = false;
};
// Event::object is the GEM port the frame arrived on (API 0.4).
struct PacketReceived {
    std::vector<std::uint8_t> data;
    ObjectId onu;
    ObjectId trap;
};

struct Event {
    EventKind kind;
    ObjectId pon;
    ObjectId object;
    Clock::time_point at;
    std::variant<OnuDiscovered, OnuStateChanged, OnuActivationFailed, OnuAlarmChanged, OmciReceived,
                 KeyRotated, PonStateChanged, TcontStateChanged, ProtectionSwitched, OnuTuned, PacketReceived>
        data;

    template <class T>
    const T* as() const noexcept { return std::get_if<T>(&data); }
};

std::string describe(const Event& e);

struct EventFilter {
    std::uint32_t kinds = ~0u;  // bit per EventKind
    ObjectId pon{};             // null = any
    ObjectId object{};          // null = any

    static constexpr std::uint32_t bit(EventKind k) noexcept {
        return 1u << static_cast<std::uint32_t>(k);
    }
    static constexpr std::uint32_t mask(std::initializer_list<EventKind> ks) noexcept {
        std::uint32_t m = 0;
        for (auto k : ks) m |= bit(k);
        return m;
    }
    bool matches(const Event& e) const noexcept {
        return (kinds & bit(e.kind)) && (pon.is_null() || pon == e.pon) &&
               (object.is_null() || object == e.object);
    }
};

namespace detail {
struct SubState {
    RunLoop* loop = nullptr;
    EventFilter filter;
    std::size_t capacity = 0;
    std::size_t dropped = 0;
    std::deque<Event> queue;
    std::coroutine_handle<> waiter;
    std::optional<Event>* slot = nullptr;
    RunLoop::TimerId timer = 0;

    // Loop thread only.
    void deliver(Event e) {
        if (waiter) {
            *slot = std::move(e);
            if (timer) loop->cancel(std::exchange(timer, 0));
            slot = nullptr;
            loop->post(std::exchange(waiter, {}));
            return;
        }
        if (queue.size() >= capacity) {
            queue.pop_front();
            ++dropped;
        }
        queue.push_back(std::move(e));
    }
};
}  // namespace detail

// A filtered, bounded event queue. Events that match are buffered from the
// moment the subscription is created, so subscribe before triggering actions.
class Subscription {
public:
    Subscription() = default;
    explicit Subscription(std::shared_ptr<detail::SubState> s) : st_(std::move(s)) {}

    bool valid() const noexcept { return static_cast<bool>(st_); }
    std::size_t pending() const noexcept { return st_ ? st_->queue.size() : 0; }
    std::size_t dropped() const noexcept { return st_ ? st_->dropped : 0; }

    std::optional<Event> try_next() {
        if (!st_ || st_->queue.empty()) return std::nullopt;
        Event e = std::move(st_->queue.front());
        st_->queue.pop_front();
        return e;
    }

    struct NextAwaiter {
        detail::SubState* s;
        Clock::duration timeout;
        std::optional<Event> result;

        bool await_ready() {
            if (!s->queue.empty()) {
                result = std::move(s->queue.front());
                s->queue.pop_front();
                return true;
            }
            return timeout <= Clock::duration::zero();
        }
        void await_suspend(std::coroutine_handle<> h) {
            s->waiter = h;
            s->slot = &result;
            if (timeout != Clock::duration::max()) {
                auto* st = s;
                s->timer = s->loop->schedule_after(timeout, [st] {
                    st->timer = 0;
                    st->slot = nullptr;
                    if (auto w = std::exchange(st->waiter, {})) w.resume();
                });
            }
        }
        std::optional<Event> await_resume() { return std::move(result); }
    };

    // Await the next matching event; std::nullopt on timeout.
    NextAwaiter next(Clock::duration timeout = Clock::duration::max()) {
        return NextAwaiter{st_.get(), timeout, std::nullopt};
    }

private:
    std::shared_ptr<detail::SubState> st_;
};

// ---------------------------------------------------------------------------
// Object specs
// ---------------------------------------------------------------------------

struct PonPortSpec {
    std::uint32_t index = 0;
    Tech tech = Tech::XgsPon;
    // Unset: down on a cold create, unchanged when replaying after a warm boot.
    std::optional<bool> admin_up;
    std::optional<AuthMode> auth;
    std::optional<bool> encryption;
    std::optional<std::uint32_t> keepalive_ms;
    std::optional<std::uint32_t> los_threshold;
    std::optional<std::uint32_t> key_rotate_sec;
    // NG-PON2 channel termination in a channel group (API 0.3).
    ObjectId channel_group{};
    std::optional<std::uint32_t> channel_id;
    AttrList extra;
};

struct OnuSpec {
    SerialNumber serial;
    std::uint16_t onu_id = 0;
    std::string password;
    // Unset: down on a cold create, unchanged when replaying after a warm
    // boot. Onu::activate() brings it up either way.
    std::optional<bool> admin_up;
    // Under a channel group: the channel termination to tune to (API 0.3).
    ObjectId channel_termination{};
    AttrList extra;
};

struct DbaProfileSpec {
    std::uint64_t fixed_bps = 0;
    std::uint64_t assured_bps = 0;
    std::uint64_t max_bps = 0;
    DbaAdditional additional = DbaAdditional::BestEffort;
    AttrList extra;
};

struct ProtectionGroupSpec {
    ObjectId working;
    ObjectId protect;
    std::optional<bool> revertive;          // driver default: true
    std::optional<std::uint32_t> wtr_sec;   // driver default: 300
    std::optional<std::uint32_t> hold_off_ms;
    AttrList extra;
};

struct TcontSpec {
    std::uint16_t alloc_id = 0;
    ObjectId dba_profile{};
    AttrList extra;
};

struct GemPortSpec {
    std::uint16_t gem_id = 0;
    GemDirection direction = GemDirection::Bidirectional;
    bool encrypted = false;
    // sai_object_id_t of the SAI bridge port for this GEM port (API 0.2).
    std::optional<std::uint64_t> sai_bridge_port;
    // Tag the PON MAC adds towards the switch (API 0.4, optional).
    std::optional<std::uint16_t> internal_tag;
    AttrList extra;
};

// Frames from ONUs lifted to the host (API 0.4); see pai_trap_attr_t. The
// custom match fields apply to TrapProtocol::Custom only.
struct TrapSpec {
    TrapProtocol protocol = TrapProtocol::Eapol;
    std::optional<std::uint16_t> match_outer_vid;
    std::optional<std::uint16_t> match_ethertype;
    std::optional<std::uint8_t> match_ip_protocol;
    std::optional<std::uint16_t> match_l4_port;
    std::optional<TrapAction> action;        // driver default: Trap
    std::optional<std::uint32_t> rate_pps;   // driver default: unlimited
    std::optional<bool> admin_up;            // driver default: true
    AttrList extra;
};

// IEEE 802.1Q classifier and outer-tag operation on one GEM port (API 0.2).
// Unset match fields are "any"; see pai_flow_attr_t for the rules.
struct FlowSpec {
    FlowDirection direction = FlowDirection::Upstream;
    std::optional<std::uint16_t> match_outer_vid;  // or kVlanUntagged
    std::optional<std::uint16_t> match_inner_vid;
    std::optional<std::uint8_t> match_outer_pcp;
    std::optional<std::uint16_t> match_ethertype;
    VlanAction action = VlanAction::None;
    std::optional<std::uint16_t> action_vid;  // Push and Translate
    std::optional<std::uint8_t> action_pcp;
    std::uint32_t priority = 0;
    std::optional<bool> admin_up;  // driver default: true
    AttrList extra;
};

// ---------------------------------------------------------------------------
// Object handles
// ---------------------------------------------------------------------------

class Context;
class Onu;
class Tcont;
class GemPort;

// Cheap, copyable reference to a driver object. Does not own the object.
class ObjectHandle {
public:
    ObjectHandle() = default;
    ObjectHandle(Context* ctx, ObjectType type, ObjectId id) : ctx_(ctx), type_(type), id_(id) {}

    ObjectId id() const noexcept { return id_; }
    ObjectType type() const noexcept { return type_; }
    Context& context() const noexcept { return *ctx_; }
    explicit operator bool() const noexcept { return ctx_ && !id_.is_null(); }

    Expected<Value> get(AttrId attr) const;
    Expected<void> set(AttrId attr, Value value);
    Expected<void> remove();
    Expected<std::vector<std::uint64_t>> stats(std::span<const StatId> ids) const;

    template <class T>
    Expected<T> get_as(AttrId attr) const {
        auto v = get(attr);
        if (!v) return std::unexpected(v.error());
        if (auto* p = std::get_if<T>(&*v)) return *p;
        return fail(Status::InvalidAttrValue, "unexpected value kind");
    }

protected:
    Context* ctx_ = nullptr;
    ObjectType type_ = ObjectType::Null;
    ObjectId id_{};
};

class DbaProfile : public ObjectHandle {
public:
    DbaProfile() = default;
    DbaProfile(Context* c, ObjectId id) : ObjectHandle(c, ObjectType::DbaProfile, id) {}
};

class Flow : public ObjectHandle {
public:
    Flow() = default;
    Flow(Context* c, ObjectId id) : ObjectHandle(c, ObjectType::Flow, id) {}

    Expected<void> set_admin_state(bool up);
};

class Trap : public ObjectHandle {
public:
    Trap() = default;
    Trap(Context* c, ObjectId id) : ObjectHandle(c, ObjectType::Trap, id) {}

    Expected<void> set_admin_state(bool up);
    Expected<void> set_rate_pps(std::uint32_t pps);
};

class GemPort : public ObjectHandle {
public:
    GemPort() = default;
    GemPort(Context* c, ObjectId id) : ObjectHandle(c, ObjectType::GemPort, id) {}

    Expected<Flow> create_flow(const FlowSpec& spec);
    Expected<void> set_sai_bridge_port(std::uint64_t sai_oid);
    Expected<std::uint64_t> sai_bridge_port() const;

    // API 0.4
    Expected<Trap> create_trap(const TrapSpec& spec);
    Expected<void> send_packet(std::span<const std::uint8_t> frame);
};

class Tcont : public ObjectHandle {
public:
    Tcont() = default;
    Tcont(Context* c, ObjectId id) : ObjectHandle(c, ObjectType::Tcont, id) {}

    Expected<GemPort> create_gem_port(const GemPortSpec& spec);
    Expected<TcontState> state() const;
};

// Raw OMCI channel to one ONU. Messages are opaque bytes in the format the
// driver reports via PAI_OLT_ATTR_OMCI_FORMAT; correlation (TCI) is up to the
// caller, as in any vOMCI function.
class OmciChannel {
public:
    OmciChannel() = default;
    OmciChannel(Context* ctx, ObjectId onu, Subscription sub)
        : ctx_(ctx), onu_(onu), sub_(std::move(sub)) {}

    Expected<void> send(std::span<const std::uint8_t> frame);
    Task<std::optional<std::vector<std::uint8_t>>> receive(Clock::duration timeout);
    std::size_t dropped() const noexcept { return sub_.dropped(); }

private:
    Context* ctx_ = nullptr;
    ObjectId onu_{};
    Subscription sub_;
};

class Onu : public ObjectHandle {
public:
    Onu() = default;
    Onu(Context* c, ObjectId id) : ObjectHandle(c, ObjectType::Onu, id) {}

    // Sets admin_state=up and waits for O5. Transient failures (timeouts) are
    // retried by the driver; an authentication failure ends the wait early.
    Task<Expected<void>> activate(Clock::duration timeout = std::chrono::seconds(30));
    Expected<void> deactivate();
    // Disable_Serial_Number (API 0.6): true stops the ONU in O7, false lets
    // it activate again.
    Expected<void> set_disabled(bool disabled);
    Expected<bool> disabled() const;

    Expected<OnuState> state() const;
    Expected<SerialNumber> serial_number() const;
    Expected<std::uint16_t> onu_id() const;

    Expected<Tcont> create_tcont(const TcontSpec& spec);
    Expected<Trap> create_trap(const TrapSpec& spec);
    OmciChannel open_omci(std::size_t queue_depth = 256);

    // NG-PON2 (API 0.3): moves an ONU of a channel group to another channel
    // termination of the group and waits for the outcome.
    Task<Expected<void>> tune(ObjectId channel_termination, Clock::duration timeout = std::chrono::seconds(30));
    Expected<ObjectId> active_channel_termination() const;
};

class PonPort : public ObjectHandle {
public:
    PonPort() = default;
    PonPort(Context* c, ObjectId id) : ObjectHandle(c, ObjectType::PonPort, id) {}

    Expected<Onu> create_onu(const OnuSpec& spec);
    std::vector<Expected<Onu>> create_onus(std::span<const OnuSpec> specs);
    Expected<Trap> create_trap(const TrapSpec& spec);
    // Downstream-only GEM port sent to every ONU of the port (API 0.5,
    // optional); `spec.direction` is ignored.
    Expected<GemPort> create_multicast_gem_port(const GemPortSpec& spec);

    Expected<void> set_admin_state(bool up);
    Expected<OperStatus> oper_status() const;
    Expected<std::uint32_t> index() const;

    // Subscription scoped to this PON port.
    Subscription subscribe(EventFilter filter = {});
};

// Type-B protected pair of PON ports. ONUs created here survive a switchover.
class ProtectionGroup : public ObjectHandle {
public:
    ProtectionGroup() = default;
    ProtectionGroup(Context* c, ObjectId id) : ObjectHandle(c, ObjectType::ProtectionGroup, id) {}

    Expected<Onu> create_onu(const OnuSpec& spec);
    Expected<ObjectId> active_port() const;
    Expected<void> command(ProtectionCommand cmd);
    Expected<std::uint32_t> switch_count() const;
};

// NG-PON2 TWDM channel terminations on one ODN (API 0.3). ONUs created here
// can be tuned between the member PON ports.
class ChannelGroup : public ObjectHandle {
public:
    ChannelGroup() = default;
    ChannelGroup(Context* c, ObjectId id) : ObjectHandle(c, ObjectType::ChannelGroup, id) {}

    Expected<Onu> create_onu(const OnuSpec& spec);
};

// ---------------------------------------------------------------------------
// Context: one loaded driver instance (= one OLT chip)
// ---------------------------------------------------------------------------

class Context {
public:
    // `driver` is either a short name (resolved to libpai_drv_<name>.so through
    // $PAI_DRIVER_PATH and the install libdir) or a path to a shared library.
    static Expected<std::unique_ptr<Context>> open(std::string_view driver, Config config = {},
                                                   RunLoop* loop = nullptr);
    // For statically linked drivers.
    static Expected<std::unique_ptr<Context>> open(const pai_drv_api_t* api, Config config = {},
                                                   RunLoop* loop = nullptr);

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    ~Context();

    RunLoop& loop() noexcept;

    // Warm restart (API 0.2). Open with {PAI_CONFIG_WARM_BOOT, "1"} to restore
    // a driver saved by shutdown_warm(), replay the intended configuration
    // with the usual create calls (they return the restored IDs), then call
    // end_reconcile() to delete whatever was not replayed.
    bool supports_warm_restart() const noexcept;
    bool warm_booted() const;
    bool reconciling() const;
    Expected<std::uint32_t> end_reconcile();
    // Saves driver state and detaches from the chip without touching ONUs.
    // Afterwards every call on this context fails with Status::Uninitialized.
    Expected<void> shutdown_warm();

    std::string_view driver_name() const noexcept;
    ObjectId olt() const noexcept;
    Expected<Value> olt_attr(AttrId attr) const;
    Expected<OmciFormat> omci_format() const;

    Expected<PonPort> create_pon_port(const PonPortSpec& spec);
    Expected<DbaProfile> create_dba_profile(const DbaProfileSpec& spec);
    Expected<ProtectionGroup> create_protection_group(const ProtectionGroupSpec& spec);
    Expected<ChannelGroup> create_channel_group(const AttrList& extra = {});
    // A trap for every PON port of the OLT (API 0.4).
    Expected<Trap> create_trap(const TrapSpec& spec);

    Subscription subscribe(EventFilter filter = {}, std::size_t capacity = 8192);

    // Generic, metadata-validated object access.
    Expected<ObjectId> create(ObjectType type, ObjectId parent, const AttrList& attrs);
    std::vector<Expected<ObjectId>> create_bulk(ObjectType type, ObjectId parent,
                                                std::span<const AttrList> objects);
    Expected<void> remove(ObjectId oid);
    Expected<void> set(ObjectId oid, ObjectType type, AttrId attr, const Value& value);
    Expected<Value> get(ObjectId oid, ObjectType type, AttrId attr) const;
    Expected<Value> get(ObjectId oid, AttrId attr, ValueKind kind) const;
    Expected<std::vector<std::uint64_t>> stats(ObjectId oid, std::span<const StatId> ids) const;
    ObjectType type_of(ObjectId oid) const;

    bool supports(ObjectType type) const;
    Expected<pai_attr_capability_t> capability(ObjectType type, AttrId attr) const;

    Expected<void> omci_send(ObjectId onu, std::span<const std::uint8_t> frame);

    // Host path (API 0.4): traps deliver EventKind::PacketReceived;
    // packet_send transmits one frame downstream on a GEM port.
    bool supports_host_path() const;
    Expected<void> packet_send(ObjectId gem_port, std::span<const std::uint8_t> frame);
    Expected<ObjectId> create_trap(ObjectId scope, const TrapSpec& spec);

    // Multicast GEM ports on a PON port (API 0.5, optional).
    bool supports_multicast_gem() const;

    struct Impl;

private:
    explicit Context(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace pai
