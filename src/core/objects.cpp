// SPDX-License-Identifier: Apache-2.0
module;
#include <coroutine>
#include <expected>

#include <chrono>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <pai/drv/pai_drv.h>

module pai;

namespace pai {

std::string_view to_string(EventKind k) noexcept {
    switch (k) {
    case EventKind::OnuDiscovered: return "onu-discovered";
    case EventKind::OnuStateChanged: return "onu-state";
    case EventKind::OnuActivationFailed: return "onu-activation-failed";
    case EventKind::OnuAlarmChanged: return "onu-alarm";
    case EventKind::OmciReceived: return "omci-rx";
    case EventKind::KeyRotated: return "key-rotated";
    case EventKind::PonStateChanged: return "pon-state";
    case EventKind::TcontStateChanged: return "tcont-state";
    case EventKind::ProtectionSwitched: return "protection-switch";
    case EventKind::OnuTuned: return "onu-tuned";
    case EventKind::PacketReceived: return "packet-rx";
    }
    return "unknown";
}

std::string describe(const Event& e) {
    std::string head = std::format("{} pon=0x{:x} obj=0x{:x}", to_string(e.kind), e.pon.raw, e.object.raw);
    if (auto* d = e.as<OnuDiscovered>()) return std::format("{} sn={}", head, d->serial.to_string());
    if (auto* s = e.as<OnuStateChanged>())
        return std::format("{} {} -> {}", head, to_string(s->from), to_string(s->to));
    if (auto* f = e.as<OnuActivationFailed>())
        return std::format("{} reason={}", head, static_cast<std::uint32_t>(f->reason));
    if (auto* a = e.as<OnuAlarmChanged>())
        return std::format("{} {} {}", head, to_string(a->alarm), a->raised ? "raised" : "cleared");
    if (auto* o = e.as<OmciReceived>()) return std::format("{} {} bytes", head, o->data.size());
    if (auto* k = e.as<KeyRotated>()) return std::format("{} key_index={}", head, k->key_index);
    if (auto* p = e.as<PonStateChanged>())
        return std::format("{} oper={}", head, p->status == OperStatus::Up ? "up" : "down");
    if (auto* t = e.as<TcontStateChanged>())
        return std::format("{} {}", head, t->state == TcontState::Assigned ? "assigned" : "pending");
    if (auto* p = e.as<ProtectionSwitched>()) {
        constexpr std::string_view reasons[] = {"signal-fail", "wtr-expired", "command"};
        const auto r = static_cast<std::size_t>(p->reason);
        return std::format("{} from=0x{:x} reason={}", head, p->from.raw, r < 3 ? reasons[r] : "unknown");
    }
    if (auto* t = e.as<OnuTuned>())
        return std::format("{} from=0x{:x} {}", head, t->from.raw, t->success ? "tuned" : "rolled-back");
    if (auto* p = e.as<PacketReceived>())
        return std::format("{} {} bytes onu=0x{:x} trap=0x{:x}", head, p->data.size(), p->onu.raw, p->trap.raw);
    return head;
}

// --- ObjectHandle ---------------------------------------------------------

Expected<Value> ObjectHandle::get(AttrId attr) const { return ctx_->get(id_, type_, attr); }

Expected<void> ObjectHandle::set(AttrId attr, Value value) { return ctx_->set(id_, type_, attr, value); }

Expected<void> ObjectHandle::remove() { return ctx_->remove(id_); }

Expected<std::vector<std::uint64_t>> ObjectHandle::stats(std::span<const StatId> ids) const {
    return ctx_->stats(id_, ids);
}

// --- PonPort --------------------------------------------------------------

namespace {
AttrList onu_attrs(const OnuSpec& s) {
    AttrList a{{PAI_ONU_ATTR_SERIAL_NUMBER, s.serial},
               {PAI_ONU_ATTR_ONU_ID, s.onu_id}};
    if (s.admin_up) a.emplace_back(PAI_ONU_ATTR_ADMIN_STATE, *s.admin_up);
    if (!s.password.empty()) a.emplace_back(PAI_ONU_ATTR_PASSWORD, s.password);
    if (!s.channel_termination.is_null()) a.emplace_back(PAI_ONU_ATTR_CHANNEL_TERMINATION, s.channel_termination);
    a.insert(a.end(), s.extra.begin(), s.extra.end());
    return a;
}
}  // namespace

Expected<Onu> PonPort::create_onu(const OnuSpec& spec) {
    auto id = ctx_->create(ObjectType::Onu, id_, onu_attrs(spec));
    if (!id) return std::unexpected(id.error());
    return Onu(ctx_, *id);
}

std::vector<Expected<Onu>> PonPort::create_onus(std::span<const OnuSpec> specs) {
    std::vector<AttrList> lists;
    lists.reserve(specs.size());
    for (const auto& s : specs) lists.push_back(onu_attrs(s));
    std::vector<Expected<Onu>> out;
    out.reserve(specs.size());
    for (auto& r : ctx_->create_bulk(ObjectType::Onu, id_, lists)) {
        if (r) out.emplace_back(Onu(ctx_, *r));
        else out.emplace_back(std::unexpected(r.error()));
    }
    return out;
}

Expected<void> PonPort::set_admin_state(bool up) { return set(PAI_PON_PORT_ATTR_ADMIN_STATE, up); }

Expected<OperStatus> PonPort::oper_status() const {
    auto v = get_as<std::uint32_t>(PAI_PON_PORT_ATTR_OPER_STATUS);
    if (!v) return std::unexpected(v.error());
    return static_cast<OperStatus>(*v);
}

Expected<std::uint32_t> PonPort::index() const { return get_as<std::uint32_t>(PAI_PON_PORT_ATTR_INDEX); }

Expected<Trap> PonPort::create_trap(const TrapSpec& spec) {
    auto id = ctx_->create_trap(id_, spec);
    if (!id) return std::unexpected(id.error());
    return Trap(ctx_, *id);
}

Subscription PonPort::subscribe(EventFilter filter) {
    filter.pon = id_;
    return ctx_->subscribe(filter);
}

// --- ChannelGroup ---------------------------------------------------------

Expected<Onu> ChannelGroup::create_onu(const OnuSpec& spec) {
    auto id = ctx_->create(ObjectType::Onu, id_, onu_attrs(spec));
    if (!id) return std::unexpected(id.error());
    return Onu(ctx_, *id);
}

// --- ProtectionGroup ------------------------------------------------------

Expected<Onu> ProtectionGroup::create_onu(const OnuSpec& spec) {
    auto id = ctx_->create(ObjectType::Onu, id_, onu_attrs(spec));
    if (!id) return std::unexpected(id.error());
    return Onu(ctx_, *id);
}

Expected<ObjectId> ProtectionGroup::active_port() const {
    return get_as<ObjectId>(PAI_PROTECTION_GROUP_ATTR_ACTIVE_PORT);
}

Expected<void> ProtectionGroup::command(ProtectionCommand cmd) {
    return set(PAI_PROTECTION_GROUP_ATTR_COMMAND, static_cast<std::uint32_t>(cmd));
}

Expected<std::uint32_t> ProtectionGroup::switch_count() const {
    return get_as<std::uint32_t>(PAI_PROTECTION_GROUP_ATTR_SWITCH_COUNT);
}

// --- Onu ------------------------------------------------------------------

Task<Expected<void>> Onu::activate(Clock::duration timeout) {
    auto sub = ctx_->subscribe(EventFilter{
        .kinds = EventFilter::mask({EventKind::OnuStateChanged, EventKind::OnuActivationFailed}),
        .object = id_});
    if (auto st = state(); st && *st == OnuState::O5) co_return Expected<void>{};
    if (auto r = set(PAI_ONU_ATTR_ADMIN_STATE, true); !r) co_return std::unexpected(r.error());

    const auto deadline = Clock::now() + timeout;
    ActivationFailure last = ActivationFailure::None;
    for (;;) {
        const auto left = deadline - Clock::now();
        auto ev = co_await sub.next(std::max(left, Clock::duration::zero()));
        if (!ev) {
            co_return fail(Status::Timeout,
                           std::format("ONU 0x{:x} not in O5 after timeout (last failure {})", id_.raw,
                                       static_cast<std::uint32_t>(last)));
        }
        if (auto* f = ev->as<OnuActivationFailed>()) {
            last = f->reason;
            if (last == ActivationFailure::Auth || last == ActivationFailure::AdminDown)
                co_return fail(Status::Failure, std::format("ONU 0x{:x} activation rejected (reason {})",
                                                            id_.raw, static_cast<std::uint32_t>(last)));
            continue;
        }
        if (auto* s = ev->as<OnuStateChanged>(); s && s->to == OnuState::O5) co_return Expected<void>{};
    }
}

Expected<void> Onu::deactivate() { return set(PAI_ONU_ATTR_ADMIN_STATE, false); }

Expected<void> Onu::set_disabled(bool disabled) { return set(PAI_ONU_ATTR_DISABLED, disabled); }

Expected<bool> Onu::disabled() const { return get_as<bool>(PAI_ONU_ATTR_DISABLED); }

Task<Expected<void>> Onu::tune(ObjectId ct, Clock::duration timeout) {
    auto sub = ctx_->subscribe(EventFilter{.kinds = EventFilter::bit(EventKind::OnuTuned), .object = id_});
    if (auto at = active_channel_termination(); at && *at == ct) {
        if (auto r = set(PAI_ONU_ATTR_CHANNEL_TERMINATION, ct); !r) co_return std::unexpected(r.error());
        co_return Expected<void>{};
    }
    if (auto r = set(PAI_ONU_ATTR_CHANNEL_TERMINATION, ct); !r) co_return std::unexpected(r.error());
    auto ev = co_await sub.next(timeout);
    if (!ev) co_return fail(Status::Timeout, std::format("ONU 0x{:x} not tuned after timeout", id_.raw));
    if (!ev->as<OnuTuned>()->success)
        co_return fail(Status::Failure, std::format("ONU 0x{:x} tuning rolled back", id_.raw));
    co_return Expected<void>{};
}

Expected<ObjectId> Onu::active_channel_termination() const {
    return get_as<ObjectId>(PAI_ONU_ATTR_ACTIVE_CHANNEL_TERMINATION);
}

Expected<OnuState> Onu::state() const {
    auto v = get_as<std::uint32_t>(PAI_ONU_ATTR_STATE);
    if (!v) return std::unexpected(v.error());
    return static_cast<OnuState>(*v);
}

Expected<SerialNumber> Onu::serial_number() const { return get_as<SerialNumber>(PAI_ONU_ATTR_SERIAL_NUMBER); }

Expected<std::uint16_t> Onu::onu_id() const { return get_as<std::uint16_t>(PAI_ONU_ATTR_ONU_ID); }

Expected<Tcont> Onu::create_tcont(const TcontSpec& s) {
    AttrList a{{PAI_TCONT_ATTR_ALLOC_ID, s.alloc_id}};
    if (s.dba_profile) a.emplace_back(PAI_TCONT_ATTR_DBA_PROFILE, s.dba_profile);
    a.insert(a.end(), s.extra.begin(), s.extra.end());
    auto id = ctx_->create(ObjectType::Tcont, id_, a);
    if (!id) return std::unexpected(id.error());
    return Tcont(ctx_, *id);
}

Expected<Trap> Onu::create_trap(const TrapSpec& spec) {
    auto id = ctx_->create_trap(id_, spec);
    if (!id) return std::unexpected(id.error());
    return Trap(ctx_, *id);
}

OmciChannel Onu::open_omci(std::size_t queue_depth) {
    auto sub = ctx_->subscribe(
        EventFilter{.kinds = EventFilter::bit(EventKind::OmciReceived), .object = id_}, queue_depth);
    return OmciChannel(ctx_, id_, std::move(sub));
}

// --- Tcont ----------------------------------------------------------------

namespace {

AttrList gem_attrs(const GemPortSpec& s, GemDirection direction) {
    AttrList a{{PAI_GEM_PORT_ATTR_GEM_ID, s.gem_id},
               {PAI_GEM_PORT_ATTR_DIRECTION, static_cast<std::uint32_t>(direction)},
               {PAI_GEM_PORT_ATTR_ENCRYPTED, s.encrypted}};
    if (s.sai_bridge_port) a.emplace_back(PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT, *s.sai_bridge_port);
    if (s.internal_tag) a.emplace_back(PAI_GEM_PORT_ATTR_INTERNAL_TAG, *s.internal_tag);
    a.insert(a.end(), s.extra.begin(), s.extra.end());
    return a;
}

}  // namespace

Expected<GemPort> Tcont::create_gem_port(const GemPortSpec& s) {
    auto id = ctx_->create(ObjectType::GemPort, id_, gem_attrs(s, s.direction));
    if (!id) return std::unexpected(id.error());
    return GemPort(ctx_, *id);
}

Expected<GemPort> PonPort::create_multicast_gem_port(const GemPortSpec& s) {
    if (!ctx_->supports_multicast_gem())
        return fail(Status::NotSupported, "driver has no multicast GEM ports (API 0.5)");
    auto id = ctx_->create(ObjectType::GemPort, id_, gem_attrs(s, GemDirection::Downstream));
    if (!id) return std::unexpected(id.error());
    return GemPort(ctx_, *id);
}

Expected<TcontState> Tcont::state() const {
    auto v = get_as<std::uint32_t>(PAI_TCONT_ATTR_STATE);
    if (!v) return std::unexpected(v.error());
    return static_cast<TcontState>(*v);
}

// --- GemPort / Flow -------------------------------------------------------

Expected<Flow> GemPort::create_flow(const FlowSpec& s) {
    AttrList a{{PAI_FLOW_ATTR_DIRECTION, static_cast<std::uint32_t>(s.direction)}};
    if (s.match_outer_vid) a.emplace_back(PAI_FLOW_ATTR_MATCH_OUTER_VID, *s.match_outer_vid);
    if (s.match_inner_vid) a.emplace_back(PAI_FLOW_ATTR_MATCH_INNER_VID, *s.match_inner_vid);
    if (s.match_outer_pcp) a.emplace_back(PAI_FLOW_ATTR_MATCH_OUTER_PCP, *s.match_outer_pcp);
    if (s.match_ethertype) a.emplace_back(PAI_FLOW_ATTR_MATCH_ETHERTYPE, *s.match_ethertype);
    if (s.action != VlanAction::None)
        a.emplace_back(PAI_FLOW_ATTR_VLAN_ACTION, static_cast<std::uint32_t>(s.action));
    if (s.action_vid) a.emplace_back(PAI_FLOW_ATTR_ACTION_VID, *s.action_vid);
    if (s.action_pcp) a.emplace_back(PAI_FLOW_ATTR_ACTION_PCP, *s.action_pcp);
    if (s.priority) a.emplace_back(PAI_FLOW_ATTR_PRIORITY, s.priority);
    if (s.admin_up) a.emplace_back(PAI_FLOW_ATTR_ADMIN_STATE, *s.admin_up);
    a.insert(a.end(), s.extra.begin(), s.extra.end());
    auto id = ctx_->create(ObjectType::Flow, id_, a);
    if (!id) return std::unexpected(id.error());
    return Flow(ctx_, *id);
}

Expected<void> GemPort::set_sai_bridge_port(std::uint64_t sai_oid) {
    return set(PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT, sai_oid);
}

Expected<std::uint64_t> GemPort::sai_bridge_port() const {
    return get_as<std::uint64_t>(PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT);
}

Expected<Trap> GemPort::create_trap(const TrapSpec& spec) {
    auto id = ctx_->create_trap(id_, spec);
    if (!id) return std::unexpected(id.error());
    return Trap(ctx_, *id);
}

Expected<void> GemPort::send_packet(std::span<const std::uint8_t> frame) { return ctx_->packet_send(id_, frame); }

Expected<void> Flow::set_admin_state(bool up) { return set(PAI_FLOW_ATTR_ADMIN_STATE, up); }

Expected<void> Trap::set_admin_state(bool up) { return set(PAI_TRAP_ATTR_ADMIN_STATE, up); }

Expected<void> Trap::set_rate_pps(std::uint32_t pps) { return set(PAI_TRAP_ATTR_RATE_PPS, pps); }

// --- OmciChannel ----------------------------------------------------------

Expected<void> OmciChannel::send(std::span<const std::uint8_t> frame) { return ctx_->omci_send(onu_, frame); }

Task<std::optional<std::vector<std::uint8_t>>> OmciChannel::receive(Clock::duration timeout) {
    auto ev = co_await sub_.next(timeout);
    if (!ev) co_return std::nullopt;
    co_return std::move(std::get<OmciReceived>(ev->data).data);
}

}  // namespace pai
