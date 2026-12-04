// SPDX-License-Identifier: Apache-2.0
module;
#include <coroutine>
#include <expected>

#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <pai/drv/pai_drv.h>

module pai;

namespace pai {

struct Context::Impl {
    std::string name;
    void* dl = nullptr;
    const pai_drv_api_t* api = nullptr;
    pai_drv_ctx_t* drv = nullptr;
    ObjectId olt{};

    std::unique_ptr<RunLoop> owned_loop;
    RunLoop* loop = nullptr;

    // Outlives the Impl in callbacks already queued on a shared loop.
    // Subscriptions filtering on one object are indexed by it, so per-ONU
    // channels cost O(1) per event instead of a scan over every channel.
    struct Hub {
        using Subs = std::vector<std::weak_ptr<detail::SubState>>;
        std::mutex mu;
        Subs any;
        std::unordered_map<std::uint64_t, Subs> by_object;
        std::size_t adds = 0;
        void add(const std::shared_ptr<detail::SubState>& s);
        void dispatch(const Event& e);
    };
    std::shared_ptr<Hub> hub = std::make_shared<Hub>();

    ~Impl() {
        if (drv && api && api->shutdown) api->shutdown(drv);
        if (dl) dlclose(dl);
    }

    bool has(std::uint32_t minor) const noexcept { return (api->api_version & 0xffff) >= minor; }

    static void on_notify(void* user, const pai_notification_t* n);
};

namespace {

Event to_event(const pai_notification_t& n) {
    Event e{.kind = static_cast<EventKind>(n.type),
            .pon = ObjectId{n.pon_port},
            .object = ObjectId{n.object},
            .at = Clock::now(),
            .data = OnuDiscovered{}};
    switch (n.type) {
    case PAI_NOTIFICATION_ONU_DISCOVERED:
        e.data = OnuDiscovered{SerialNumber::from_c(n.data.onu_discovered.sn),
                               n.data.onu_discovered.us_line_rate};
        break;
    case PAI_NOTIFICATION_ONU_STATE_CHANGE:
        e.data = OnuStateChanged{static_cast<OnuState>(n.data.onu_state.from),
                                 static_cast<OnuState>(n.data.onu_state.to)};
        break;
    case PAI_NOTIFICATION_ONU_ACTIVATION_FAILED:
        e.data = OnuActivationFailed{static_cast<ActivationFailure>(n.data.activation_failed.reason)};
        break;
    case PAI_NOTIFICATION_ONU_ALARM:
        e.data = OnuAlarmChanged{static_cast<OnuAlarm>(n.data.onu_alarm.alarm), n.data.onu_alarm.raised};
        break;
    case PAI_NOTIFICATION_OMCI_RX: {
        const auto* p = n.data.omci_rx.data;
        e.data = OmciReceived{std::vector<std::uint8_t>(p, p + n.data.omci_rx.length)};
        break;
    }
    case PAI_NOTIFICATION_KEY_ROTATED:
        e.data = KeyRotated{n.data.key_rotated.key_index};
        break;
    case PAI_NOTIFICATION_PON_STATE_CHANGE:
        e.data = PonStateChanged{static_cast<OperStatus>(n.data.pon_state.status)};
        break;
    case PAI_NOTIFICATION_TCONT_STATE_CHANGE:
        e.data = TcontStateChanged{static_cast<TcontState>(n.data.tcont_state.state)};
        break;
    case PAI_NOTIFICATION_PROTECTION_SWITCH:
        e.data = ProtectionSwitched{ObjectId{n.data.protection_switch.from},
                                    static_cast<SwitchReason>(n.data.protection_switch.reason)};
        break;
    case PAI_NOTIFICATION_ONU_TUNED:
        e.data = OnuTuned{ObjectId{n.data.onu_tuned.from}, n.data.onu_tuned.success};
        break;
    case PAI_NOTIFICATION_PACKET_RX: {
        const auto& p = n.data.packet_rx;
        e.data = PacketReceived{std::vector<std::uint8_t>(p.data, p.data + p.length), ObjectId{p.onu},
                                ObjectId{p.trap}};
        break;
    }
    }
    return e;
}

std::vector<std::string> driver_candidates(std::string_view driver) {
    std::vector<std::string> out;
    const bool is_path = driver.find('/') != std::string_view::npos || driver.ends_with(".so");
    if (is_path) {
        out.emplace_back(driver);
        return out;
    }
    const std::string file = std::format("libpai_drv_{}.so", driver);
    if (const char* env = std::getenv("PAI_DRIVER_PATH")) {
        std::string_view paths(env);
        while (!paths.empty()) {
            const auto colon = paths.find(':');
            const auto dir = paths.substr(0, colon);
            if (!dir.empty()) out.push_back((std::filesystem::path(dir) / file).string());
            if (colon == std::string_view::npos) break;
            paths.remove_prefix(colon + 1);
        }
    }
#ifdef PAI_DEFAULT_DRIVER_DIR
    out.push_back((std::filesystem::path(PAI_DEFAULT_DRIVER_DIR) / file).string());
#endif
    out.push_back(file);  // let the dynamic linker search LD_LIBRARY_PATH / rpath
    return out;
}

Expected<void> validate_for_create(ObjectType type, const AttrList& attrs) {
    for (const auto& [id, value] : attrs) {
        const AttrMeta* m = find_attr(type, id);
        if (!m) {
            if (id >= kCustomAttrStart) continue;
            return fail(Status::InvalidAttribute,
                        std::format("{} has no attribute {}", to_string(type), id));
        }
        if (!m->creatable())
            return fail(Status::AttrNotSettable, std::format("{}.{} is read-only", to_string(type), m->name));
        if (kind_of(value) != m->kind)
            return fail(Status::InvalidAttrValue, std::format("{}.{} has the wrong value type",
                                                              to_string(type), m->name));
    }
    for (const auto& m : attrs_of(type)) {
        if (!m.mandatory()) continue;
        const bool present = std::ranges::any_of(attrs, [&](const auto& kv) { return kv.first == m.id; });
        if (!present)
            return fail(Status::MandatoryAttrMissing, std::format("{}.{}", to_string(type), m.name));
    }
    return {};
}

// Installed after shutdown_warm(): every call reports an uninitialized driver.
namespace closed {
pai_status_t create(pai_drv_ctx_t*, pai_object_type_t, pai_object_id_t, uint32_t, const pai_attribute_t*,
                    pai_object_id_t*) { return PAI_STATUS_UNINITIALIZED; }
pai_status_t remove(pai_drv_ctx_t*, pai_object_id_t) { return PAI_STATUS_UNINITIALIZED; }
pai_status_t set(pai_drv_ctx_t*, pai_object_id_t, const pai_attribute_t*) { return PAI_STATUS_UNINITIALIZED; }
pai_status_t get(pai_drv_ctx_t*, pai_object_id_t, uint32_t, pai_attribute_t*) { return PAI_STATUS_UNINITIALIZED; }
pai_status_t stats(pai_drv_ctx_t*, pai_object_id_t, uint32_t, const pai_stat_id_t*, uint64_t*) {
    return PAI_STATUS_UNINITIALIZED;
}
pai_object_type_t type(pai_drv_ctx_t*, pai_object_id_t) { return PAI_OBJECT_TYPE_NULL; }
pai_status_t support(pai_drv_ctx_t*, pai_object_type_t, bool*) { return PAI_STATUS_UNINITIALIZED; }
pai_status_t cap(pai_drv_ctx_t*, pai_object_type_t, pai_attr_id_t, pai_attr_capability_t*) {
    return PAI_STATUS_UNINITIALIZED;
}
pai_status_t omci(pai_drv_ctx_t*, pai_object_id_t, const uint8_t*, uint32_t) { return PAI_STATUS_UNINITIALIZED; }

const pai_drv_api_t kApi = {PAI_API_VERSION, "closed", nullptr, nullptr, create, remove, set, get, stats,
                            type, support, cap, omci, nullptr, nullptr, nullptr, nullptr};
}  // namespace closed

}  // namespace

void Context::Impl::on_notify(void* user, const pai_notification_t* n) {
    auto* self = static_cast<Impl*>(user);
    self->loop->post([hub = std::weak_ptr<Hub>(self->hub), e = to_event(*n)] {
        if (auto h = hub.lock()) h->dispatch(e);
    });
}

namespace {
constexpr auto expired = [](const auto& w) { return w.expired(); };
}

void Context::Impl::Hub::add(const std::shared_ptr<detail::SubState>& s) {
    std::lock_guard lk(mu);
    if (++adds % 1024 == 0)
        std::erase_if(by_object, [](auto& kv) {
            std::erase_if(kv.second, expired);
            return kv.second.empty();
        });
    if (s->filter.object.is_null()) any.push_back(s);
    else by_object[s->filter.object.raw].push_back(s);
}

void Context::Impl::Hub::dispatch(const Event& e) {
    std::vector<std::shared_ptr<detail::SubState>> targets;
    auto collect = [&](Subs& subs) {
        std::erase_if(subs, expired);
        for (const auto& w : subs)
            if (auto s = w.lock(); s && s->filter.matches(e)) targets.push_back(std::move(s));
    };
    {
        std::lock_guard lk(mu);
        collect(any);
        if (!e.object.is_null())
            if (auto it = by_object.find(e.object.raw); it != by_object.end()) collect(it->second);
    }
    for (auto& s : targets) s->deliver(e);
}

Context::Context(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Context::~Context() = default;

Expected<std::unique_ptr<Context>> Context::open(std::string_view driver, Config config, RunLoop* loop) {
    std::string errors;
    for (const auto& path : driver_candidates(driver)) {
        void* dl = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!dl) {
            errors += std::format("\n  {}: {}", path, dlerror());
            continue;
        }
        auto entry = reinterpret_cast<pai_drv_get_api_fn>(dlsym(dl, PAI_DRV_ENTRY_SYMBOL));
        if (!entry) {
            dlclose(dl);
            return fail(Status::Failure, std::format("{} does not export {}", path, PAI_DRV_ENTRY_SYMBOL));
        }
        auto ctx = open(entry(), std::move(config), loop);
        if (ctx) (*ctx)->impl_->dl = dl;
        else dlclose(dl);
        return ctx;
    }
    return fail(Status::ItemNotFound, std::format("cannot load driver '{}':{}", driver, errors));
}

Expected<std::unique_ptr<Context>> Context::open(const pai_drv_api_t* api, Config config, RunLoop* loop) {
    if (!api || !api->initialize)
        return fail(Status::InvalidParameter, "driver API table is null");
    if ((api->api_version >> 16) != PAI_API_VERSION_MAJOR)
        return fail(Status::VersionMismatch,
                    std::format("driver '{}' speaks PAI {}.{}, core is {}.{}", api->name ? api->name : "?",
                                api->api_version >> 16, api->api_version & 0xffff, PAI_API_VERSION_MAJOR,
                                PAI_API_VERSION_MINOR));

    auto impl = std::make_unique<Impl>();
    impl->api = api;
    impl->name = api->name ? api->name : "unnamed";
    if (!loop) {
        impl->owned_loop = std::make_unique<RunLoop>();
        loop = impl->owned_loop.get();
    }
    impl->loop = loop;

    std::vector<pai_kv_t> kv;
    kv.reserve(config.size());
    for (const auto& [k, v] : config) kv.push_back({k.c_str(), v.c_str()});
    pai_drv_init_t init{.api_version = PAI_API_VERSION,
                        .config_count = static_cast<std::uint32_t>(kv.size()),
                        .config = kv.data(),
                        .notify = &Impl::on_notify,
                        .notify_user_data = impl.get()};
    pai_object_id_t olt = PAI_NULL_OBJECT_ID;
    if (auto rc = check(api->initialize(&init, &impl->drv, &olt), "driver initialize"); !rc)
        return std::unexpected(rc.error());
    impl->olt = ObjectId{olt};
    return std::unique_ptr<Context>(new Context(std::move(impl)));
}

RunLoop& Context::loop() noexcept { return *impl_->loop; }

bool Context::supports_warm_restart() const noexcept {
    return impl_->has(PAI_API_MINOR_WARM_RESTART) && impl_->api->shutdown_warm && impl_->api->reconcile_end;
}

bool Context::warm_booted() const {
    if (!impl_->has(PAI_API_MINOR_WARM_RESTART)) return false;
    auto v = olt_attr(PAI_OLT_ATTR_WARM_BOOT);
    return v && std::get<bool>(*v);
}

bool Context::reconciling() const {
    if (!impl_->has(PAI_API_MINOR_WARM_RESTART)) return false;
    auto v = olt_attr(PAI_OLT_ATTR_RECONCILING);
    return v && std::get<bool>(*v);
}

Expected<std::uint32_t> Context::end_reconcile() {
    if (!supports_warm_restart()) return fail(Status::NotSupported, "driver has no warm restart");
    std::uint32_t removed = 0;
    if (auto r = check(impl_->api->reconcile_end(impl_->drv, &removed), "reconcile_end"); !r)
        return std::unexpected(r.error());
    return removed;
}

Expected<void> Context::shutdown_warm() {
    if (!supports_warm_restart()) return fail(Status::NotSupported, "driver has no warm restart");
    if (!impl_->drv) return fail(Status::Uninitialized, "driver already shut down");
    if (auto r = check(impl_->api->shutdown_warm(impl_->drv), "shutdown_warm"); !r) return r;
    impl_->drv = nullptr;
    impl_->api = &closed::kApi;
    return {};
}
std::string_view Context::driver_name() const noexcept { return impl_->name; }
ObjectId Context::olt() const noexcept { return impl_->olt; }

Expected<Value> Context::olt_attr(AttrId attr) const { return get(impl_->olt, ObjectType::Olt, attr); }

Expected<OmciFormat> Context::omci_format() const {
    auto v = olt_attr(PAI_OLT_ATTR_OMCI_FORMAT);
    if (!v) return std::unexpected(v.error());
    return static_cast<OmciFormat>(std::get<std::uint32_t>(*v));
}

Subscription Context::subscribe(EventFilter filter, std::size_t capacity) {
    auto st = std::make_shared<detail::SubState>();
    st->loop = impl_->loop;
    st->filter = filter;
    st->capacity = std::max<std::size_t>(capacity, 1);
    impl_->hub->add(st);
    return Subscription(std::move(st));
}

Expected<ObjectId> Context::create(ObjectType type, ObjectId parent, const AttrList& attrs) {
    if (auto v = validate_for_create(type, attrs); !v) return std::unexpected(v.error());
    std::vector<pai_attribute_t> c;
    c.reserve(attrs.size());
    for (const auto& [id, value] : attrs) c.push_back(to_c_attr(id, value));
    pai_object_id_t oid = PAI_NULL_OBJECT_ID;
    auto rc = impl_->api->create_object(impl_->drv, static_cast<pai_object_type_t>(type), parent.raw,
                                        static_cast<std::uint32_t>(c.size()), c.data(), &oid);
    if (auto r = check(rc, std::format("create {}", to_string(type))); !r) return std::unexpected(r.error());
    return ObjectId{oid};
}

std::vector<Expected<ObjectId>> Context::create_bulk(ObjectType type, ObjectId parent,
                                                     std::span<const AttrList> objects) {
    std::vector<Expected<ObjectId>> out;
    out.reserve(objects.size());
    if (!impl_->api->create_objects_bulk) {
        for (const auto& attrs : objects) out.push_back(create(type, parent, attrs));
        return out;
    }
    std::vector<std::vector<pai_attribute_t>> c(objects.size());
    std::vector<bool> valid(objects.size());
    std::vector<Error> errors(objects.size());
    for (std::size_t i = 0; i < objects.size(); ++i) {
        if (auto v = validate_for_create(type, objects[i]); !v) {
            errors[i] = v.error();
            continue;
        }
        valid[i] = true;
        for (const auto& [id, value] : objects[i]) c[i].push_back(to_c_attr(id, value));
    }
    // Only well-formed objects reach the driver.
    std::vector<std::size_t> index;
    std::vector<const pai_attribute_t*> send_lists;
    std::vector<std::uint32_t> send_counts;
    for (std::size_t i = 0; i < objects.size(); ++i) {
        if (!valid[i]) continue;
        index.push_back(i);
        send_lists.push_back(c[i].data());
        send_counts.push_back(static_cast<std::uint32_t>(c[i].size()));
    }
    std::vector<pai_status_t> statuses(index.size(), PAI_STATUS_FAILURE);
    std::vector<pai_object_id_t> oids(index.size(), PAI_NULL_OBJECT_ID);
    if (!index.empty())
        impl_->api->create_objects_bulk(impl_->drv, static_cast<pai_object_type_t>(type), parent.raw,
                                        static_cast<std::uint32_t>(index.size()), send_counts.data(),
                                        send_lists.data(), statuses.data(), oids.data());
    std::vector<Expected<ObjectId>> results(objects.size(), fail(Status::Failure));
    for (std::size_t i = 0; i < objects.size(); ++i)
        if (!valid[i]) results[i] = std::unexpected(errors[i]);
    for (std::size_t k = 0; k < index.size(); ++k) {
        if (statuses[k] == PAI_STATUS_SUCCESS) results[index[k]] = ObjectId{oids[k]};
        else results[index[k]] = fail(static_cast<Status>(statuses[k]), "bulk create");
    }
    return results;
}

Expected<void> Context::remove(ObjectId oid) {
    return check(impl_->api->remove_object(impl_->drv, oid.raw), "remove");
}

Expected<void> Context::set(ObjectId oid, ObjectType type, AttrId attr, const Value& value) {
    if (const AttrMeta* m = find_attr(type, attr)) {
        if (!m->settable())
            return fail(Status::AttrNotSettable, std::format("{}.{}", to_string(type), m->name));
        if (kind_of(value) != m->kind)
            return fail(Status::InvalidAttrValue, std::format("{}.{} has the wrong value type",
                                                              to_string(type), m->name));
    } else if (attr < kCustomAttrStart) {
        return fail(Status::InvalidAttribute, std::format("{} has no attribute {}", to_string(type), attr));
    }
    const auto c = to_c_attr(attr, value);
    return check(impl_->api->set_attribute(impl_->drv, oid.raw, &c), "set");
}

Expected<Value> Context::get(ObjectId oid, ObjectType type, AttrId attr) const {
    const AttrMeta* m = find_attr(type, attr);
    if (!m) return fail(Status::InvalidAttribute, std::format("{} has no attribute {}", to_string(type), attr));
    return get(oid, attr, m->kind);
}

Expected<Value> Context::get(ObjectId oid, AttrId attr, ValueKind kind) const {
    std::vector<std::uint8_t> buf(kind == ValueKind::U8List ? 256 : 0);
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto c = empty_c_attr(attr, kind, &buf);
        const auto rc = impl_->api->get_attribute(impl_->drv, oid.raw, 1, &c);
        if (rc == PAI_STATUS_BUFFER_OVERFLOW && kind == ValueKind::U8List) {
            buf.resize(c.value.u8list.count);
            continue;
        }
        if (auto r = check(rc, "get"); !r) return std::unexpected(r.error());
        return from_c_attr(c, kind);
    }
    return fail(Status::BufferOverflow);
}

Expected<std::vector<std::uint64_t>> Context::stats(ObjectId oid, std::span<const StatId> ids) const {
    std::vector<std::uint64_t> out(ids.size());
    if (auto r = check(impl_->api->get_stats(impl_->drv, oid.raw, static_cast<std::uint32_t>(ids.size()),
                                             ids.data(), out.data()),
                       "get_stats");
        !r)
        return std::unexpected(r.error());
    return out;
}

ObjectType Context::type_of(ObjectId oid) const {
    return static_cast<ObjectType>(impl_->api->object_type_query(impl_->drv, oid.raw));
}

bool Context::supports(ObjectType type) const {
    bool ok = false;
    return impl_->api->query_object_support(impl_->drv, static_cast<pai_object_type_t>(type), &ok) ==
               PAI_STATUS_SUCCESS &&
           ok;
}

Expected<pai_attr_capability_t> Context::capability(ObjectType type, AttrId attr) const {
    pai_attr_capability_t cap{};
    if (auto r = check(impl_->api->query_attr_capability(impl_->drv, static_cast<pai_object_type_t>(type),
                                                         attr, &cap),
                       "query_attr_capability");
        !r)
        return std::unexpected(r.error());
    return cap;
}

Expected<void> Context::omci_send(ObjectId onu, std::span<const std::uint8_t> frame) {
    return check(impl_->api->omci_send(impl_->drv, onu.raw, frame.data(),
                                       static_cast<std::uint32_t>(frame.size())),
                 "omci_send");
}

bool Context::supports_host_path() const {
    return impl_->has(PAI_API_MINOR_HOST_PATH) && impl_->api->packet_send && supports(ObjectType::Trap);
}

Expected<void> Context::packet_send(ObjectId gem_port, std::span<const std::uint8_t> frame) {
    if (!impl_->has(PAI_API_MINOR_HOST_PATH) || !impl_->api->packet_send)
        return fail(Status::NotSupported, "driver has no packet_send");
    return check(impl_->api->packet_send(impl_->drv, gem_port.raw, frame.data(),
                                         static_cast<std::uint32_t>(frame.size())),
                 "packet_send");
}

bool Context::supports_multicast_gem() const {
    if (!impl_->has(PAI_API_MINOR_MULTICAST)) return false;
    auto v = olt_attr(PAI_OLT_ATTR_MULTICAST_GEM);
    return v && std::get<bool>(*v);
}

Expected<ObjectId> Context::create_trap(ObjectId scope, const TrapSpec& s) {
    AttrList a{{PAI_TRAP_ATTR_PROTOCOL, static_cast<std::uint32_t>(s.protocol)}};
    if (s.match_outer_vid) a.emplace_back(PAI_TRAP_ATTR_MATCH_OUTER_VID, *s.match_outer_vid);
    if (s.match_ethertype) a.emplace_back(PAI_TRAP_ATTR_MATCH_ETHERTYPE, *s.match_ethertype);
    if (s.match_ip_protocol) a.emplace_back(PAI_TRAP_ATTR_MATCH_IP_PROTOCOL, *s.match_ip_protocol);
    if (s.match_l4_port) a.emplace_back(PAI_TRAP_ATTR_MATCH_L4_PORT, *s.match_l4_port);
    if (s.action) a.emplace_back(PAI_TRAP_ATTR_ACTION, static_cast<std::uint32_t>(*s.action));
    if (s.rate_pps) a.emplace_back(PAI_TRAP_ATTR_RATE_PPS, *s.rate_pps);
    if (s.admin_up) a.emplace_back(PAI_TRAP_ATTR_ADMIN_STATE, *s.admin_up);
    a.insert(a.end(), s.extra.begin(), s.extra.end());
    return create(ObjectType::Trap, scope, a);
}

Expected<Trap> Context::create_trap(const TrapSpec& s) {
    auto id = create_trap(impl_->olt, s);
    if (!id) return std::unexpected(id.error());
    return Trap(this, *id);
}

Expected<ProtectionGroup> Context::create_protection_group(const ProtectionGroupSpec& s) {
    AttrList a{{PAI_PROTECTION_GROUP_ATTR_WORKING_PORT, s.working}, {PAI_PROTECTION_GROUP_ATTR_PROTECT_PORT, s.protect}};
    if (s.revertive) a.emplace_back(PAI_PROTECTION_GROUP_ATTR_REVERTIVE, *s.revertive);
    if (s.wtr_sec) a.emplace_back(PAI_PROTECTION_GROUP_ATTR_WTR_SEC, *s.wtr_sec);
    if (s.hold_off_ms) a.emplace_back(PAI_PROTECTION_GROUP_ATTR_HOLD_OFF_MS, *s.hold_off_ms);
    a.insert(a.end(), s.extra.begin(), s.extra.end());
    auto id = create(ObjectType::ProtectionGroup, impl_->olt, a);
    if (!id) return std::unexpected(id.error());
    return ProtectionGroup(this, *id);
}

Expected<PonPort> Context::create_pon_port(const PonPortSpec& s) {
    AttrList a{{PAI_PON_PORT_ATTR_INDEX, s.index},
               {PAI_PON_PORT_ATTR_TECH, static_cast<std::uint32_t>(s.tech)}};
    if (s.admin_up) a.emplace_back(PAI_PON_PORT_ATTR_ADMIN_STATE, *s.admin_up);
    if (s.auth) a.emplace_back(PAI_PON_PORT_ATTR_AUTH_MODE, static_cast<std::uint32_t>(*s.auth));
    if (s.encryption) a.emplace_back(PAI_PON_PORT_ATTR_ENCRYPTION, *s.encryption);
    if (s.keepalive_ms) a.emplace_back(PAI_PON_PORT_ATTR_KEEPALIVE_MS, *s.keepalive_ms);
    if (s.los_threshold) a.emplace_back(PAI_PON_PORT_ATTR_LOS_THRESHOLD, *s.los_threshold);
    if (s.key_rotate_sec) a.emplace_back(PAI_PON_PORT_ATTR_KEY_ROTATE_SEC, *s.key_rotate_sec);
    if (!s.channel_group.is_null()) a.emplace_back(PAI_PON_PORT_ATTR_CHANNEL_GROUP, s.channel_group);
    if (s.channel_id) a.emplace_back(PAI_PON_PORT_ATTR_CHANNEL_ID, *s.channel_id);
    a.insert(a.end(), s.extra.begin(), s.extra.end());
    auto id = create(ObjectType::PonPort, impl_->olt, a);
    if (!id) return std::unexpected(id.error());
    return PonPort(this, *id);
}

Expected<ChannelGroup> Context::create_channel_group(const AttrList& extra) {
    auto id = create(ObjectType::ChannelGroup, impl_->olt, extra);
    if (!id) return std::unexpected(id.error());
    return ChannelGroup(this, *id);
}

Expected<DbaProfile> Context::create_dba_profile(const DbaProfileSpec& s) {
    AttrList a{{PAI_DBA_PROFILE_ATTR_FIXED_BPS, s.fixed_bps},
               {PAI_DBA_PROFILE_ATTR_ASSURED_BPS, s.assured_bps},
               {PAI_DBA_PROFILE_ATTR_MAX_BPS, s.max_bps},
               {PAI_DBA_PROFILE_ATTR_ADDITIONAL, static_cast<std::uint32_t>(s.additional)}};
    a.insert(a.end(), s.extra.begin(), s.extra.end());
    auto id = create(ObjectType::DbaProfile, impl_->olt, a);
    if (!id) return std::unexpected(id.error());
    return DbaProfile(this, *id);
}

}  // namespace pai
