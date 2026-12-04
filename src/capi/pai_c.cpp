// PAI northbound C API (include/pai/pai.h) over the C++ core.
// SPDX-License-Identifier: Apache-2.0
#include <coroutine>
#include <expected>
#include <variant>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <pai/pai.h>

import pai;

using namespace pai;

namespace {

constexpr std::size_t kQueueCapacity = 65536;

thread_local std::string g_error;

pai_status_t fail_with(const Error& e) {
    g_error = e.describe();
    return static_cast<pai_status_t>(e.status);
}

pai_status_t fail_with(pai_status_t s, std::string message) {
    g_error = std::move(message);
    return s;
}

pai_status_t ok() {
    g_error.clear();
    return PAI_STATUS_SUCCESS;
}

template <class T>
pai_status_t status_of(const Expected<T>& r) {
    return r ? ok() : fail_with(r.error());
}

struct Queued {
    pai_notification_t n{};
    std::vector<std::uint8_t> payload;
};

pai_notification_t to_c(const Event& e, std::vector<std::uint8_t>& payload) {
    pai_notification_t n{};
    n.type = static_cast<pai_notification_type_t>(e.kind);
    n.pon_port = e.pon.raw;
    n.object = e.object.raw;
    auto& d = n.data;
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, OnuDiscovered>) {
                d.onu_discovered.sn = v.serial.to_c();
                d.onu_discovered.us_line_rate = v.us_line_rate;
            } else if constexpr (std::is_same_v<T, OnuStateChanged>) {
                d.onu_state.from = static_cast<pai_onu_state_t>(v.from);
                d.onu_state.to = static_cast<pai_onu_state_t>(v.to);
            } else if constexpr (std::is_same_v<T, OnuActivationFailed>) {
                d.activation_failed.reason = static_cast<pai_activation_fail_t>(v.reason);
            } else if constexpr (std::is_same_v<T, OnuAlarmChanged>) {
                d.onu_alarm.alarm = static_cast<pai_onu_alarm_t>(v.alarm);
                d.onu_alarm.raised = v.raised;
            } else if constexpr (std::is_same_v<T, OmciReceived>) {
                payload = v.data;
                d.omci_rx.length = static_cast<std::uint32_t>(payload.size());
            } else if constexpr (std::is_same_v<T, KeyRotated>) {
                d.key_rotated.key_index = v.key_index;
            } else if constexpr (std::is_same_v<T, PonStateChanged>) {
                d.pon_state.status = static_cast<pai_oper_status_t>(v.status);
            } else if constexpr (std::is_same_v<T, TcontStateChanged>) {
                d.tcont_state.state = static_cast<pai_tcont_state_t>(v.state);
            } else if constexpr (std::is_same_v<T, ProtectionSwitched>) {
                d.protection_switch.from = v.from.raw;
                d.protection_switch.reason = static_cast<pai_protection_switch_reason_t>(v.reason);
            } else if constexpr (std::is_same_v<T, OnuTuned>) {
                d.onu_tuned.from = v.from.raw;
                d.onu_tuned.success = v.success;
            } else if constexpr (std::is_same_v<T, PacketReceived>) {
                payload = v.data;
                d.packet_rx.length = static_cast<std::uint32_t>(payload.size());
                d.packet_rx.onu = v.onu.raw;
                d.packet_rx.trap = v.trap.raw;
            }
        },
        e.data);
    return n;
}

pai_status_t to_value(const pai_attribute_t& a, ValueKind kind, Value& out) {
    if (kind == ValueKind::U8List && a.value.u8list.count && !a.value.u8list.list)
        return fail_with(PAI_STATUS_INVALID_PARAMETER, "u8list without a buffer");
    out = from_c_attr(a, kind);
    return PAI_STATUS_SUCCESS;
}

// Copies `v` into the caller's slot, honouring its u8list buffer.
pai_status_t put_value(const Value& v, pai_attribute_t& a) {
    if (const auto* list = std::get_if<std::vector<std::uint8_t>>(&v)) {
        const auto n = static_cast<std::uint32_t>(list->size());
        if (n > a.value.u8list.count || (n && !a.value.u8list.list)) {
            a.value.u8list.count = n;
            return fail_with(PAI_STATUS_BUFFER_OVERFLOW, "u8list buffer too small");
        }
        if (n) std::memcpy(a.value.u8list.list, list->data(), n);
        a.value.u8list.count = n;
        return PAI_STATUS_SUCCESS;
    }
    const auto id = a.id;
    a = to_c_attr(id, v);
    return PAI_STATUS_SUCCESS;
}

void fill_info(const AttrMeta& m, pai_attr_info_t* info) {
    info->id = m.id;
    info->name = m.name.data();  // the metadata table holds string literals
    info->kind = static_cast<pai_value_kind_t>(m.kind);
    info->flags = m.flags;
}

}  // namespace

struct pai_handle {
    std::unique_ptr<Context> ctx;
    std::thread pump;
    std::atomic<bool> stopping{false};
    std::atomic<std::uint32_t> mask{~0u};

    std::mutex mu;
    std::condition_variable cv;
    std::deque<Queued> queue;
    std::uint64_t dropped = 0;

    void push(const Event& e) {
        if (!(mask.load() & (1u << static_cast<std::uint32_t>(e.kind)))) return;
        Queued q;
        q.n = to_c(e, q.payload);
        {
            std::lock_guard lk(mu);
            if (queue.size() >= kQueueCapacity) {
                queue.pop_front();
                ++dropped;
            }
            queue.push_back(std::move(q));
        }
        cv.notify_one();
    }

    // Runs the context's loop, moving every event into the queue.
    Task<void> forward(Subscription sub) {
        while (!stopping.load()) {
            if (auto e = co_await sub.next(std::chrono::milliseconds(100))) push(*e);
            while (auto e = sub.try_next()) push(*e);
        }
    }
};

extern "C" {

PAI_C_API uint32_t pai_version(void) { return PAI_API_VERSION; }

PAI_C_API const char* pai_status_name(pai_status_t s) {
    switch (s) {
    case PAI_STATUS_SUCCESS: return "SUCCESS";
    case PAI_STATUS_FAILURE: return "FAILURE";
    case PAI_STATUS_NOT_SUPPORTED: return "NOT_SUPPORTED";
    case PAI_STATUS_NO_MEMORY: return "NO_MEMORY";
    case PAI_STATUS_INVALID_PARAMETER: return "INVALID_PARAMETER";
    case PAI_STATUS_INVALID_OBJECT_ID: return "INVALID_OBJECT_ID";
    case PAI_STATUS_INVALID_ATTRIBUTE: return "INVALID_ATTRIBUTE";
    case PAI_STATUS_INVALID_ATTR_VALUE: return "INVALID_ATTR_VALUE";
    case PAI_STATUS_MANDATORY_ATTR_MISSING: return "MANDATORY_ATTR_MISSING";
    case PAI_STATUS_ATTR_NOT_SETTABLE: return "ATTR_NOT_SETTABLE";
    case PAI_STATUS_ITEM_ALREADY_EXISTS: return "ITEM_ALREADY_EXISTS";
    case PAI_STATUS_ITEM_NOT_FOUND: return "ITEM_NOT_FOUND";
    case PAI_STATUS_OBJECT_IN_USE: return "OBJECT_IN_USE";
    case PAI_STATUS_TABLE_FULL: return "TABLE_FULL";
    case PAI_STATUS_BUFFER_OVERFLOW: return "BUFFER_OVERFLOW";
    case PAI_STATUS_BUSY: return "BUSY";
    case PAI_STATUS_UNINITIALIZED: return "UNINITIALIZED";
    case PAI_STATUS_TIMEOUT: return "TIMEOUT";
    case PAI_STATUS_VERSION_MISMATCH: return "VERSION_MISMATCH";
    default: return "UNKNOWN";
    }
}

PAI_C_API const char* pai_last_error(void) { return g_error.c_str(); }

PAI_C_API pai_status_t pai_open(const char* driver, uint32_t count, const pai_kv_t* config, pai_handle_t** out) {
    if (!driver || !out || (count && !config)) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    *out = nullptr;
    Config cfg;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!config[i].key || !config[i].value) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null config entry");
        cfg.emplace_back(config[i].key, config[i].value);
    }
    auto ctx = Context::open(driver, std::move(cfg));
    if (!ctx) return fail_with(ctx.error());
    auto h = std::make_unique<pai_handle>();
    h->ctx = std::move(*ctx);
    // Subscribed before returning, so nothing after pai_open is missed.
    auto sub = h->ctx->subscribe({}, kQueueCapacity);
    h->pump = std::thread([self = h.get(), sub = std::move(sub)]() mutable {
        self->ctx->loop().block_on(self->forward(std::move(sub)));
    });
    *out = h.release();
    return ok();
}

PAI_C_API void pai_close(pai_handle_t* h) {
    if (!h) return;
    h->stopping = true;
    if (h->pump.joinable()) h->pump.join();
    delete h;
}

PAI_C_API const char* pai_driver_name(const pai_handle_t* h) { return h ? h->ctx->driver_name().data() : ""; }

PAI_C_API pai_object_id_t pai_olt(const pai_handle_t* h) { return h ? h->ctx->olt().raw : PAI_NULL_OBJECT_ID; }

PAI_C_API bool pai_supports_warm_restart(const pai_handle_t* h) { return h && h->ctx->supports_warm_restart(); }

PAI_C_API bool pai_warm_booted(const pai_handle_t* h) { return h && h->ctx->warm_booted(); }

PAI_C_API bool pai_reconciling(const pai_handle_t* h) { return h && h->ctx->reconciling(); }

PAI_C_API pai_status_t pai_shutdown_warm(pai_handle_t* h) {
    if (!h) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null handle");
    return status_of(h->ctx->shutdown_warm());
}

PAI_C_API pai_status_t pai_end_reconcile(pai_handle_t* h, uint32_t* removed) {
    if (!h) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null handle");
    auto r = h->ctx->end_reconcile();
    if (r && removed) *removed = *r;
    return status_of(r);
}

PAI_C_API pai_status_t pai_create(pai_handle_t* h, pai_object_type_t type, pai_object_id_t parent, uint32_t count,
                                  const pai_attribute_t* attrs, pai_object_id_t* oid) {
    if (!h || !oid || (count && !attrs)) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    const auto t = static_cast<ObjectType>(type);
    AttrList list;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto* m = find_attr(t, attrs[i].id);
        if (!m)
            return fail_with(PAI_STATUS_INVALID_ATTRIBUTE,
                             std::format("{} has no standard attribute {}", to_string(t), attrs[i].id));
        Value v;
        if (auto rc = to_value(attrs[i], m->kind, v); rc != PAI_STATUS_SUCCESS) return rc;
        list.emplace_back(attrs[i].id, std::move(v));
    }
    auto r = h->ctx->create(t, ObjectId{parent}, list);
    if (r) *oid = r->raw;
    return status_of(r);
}

PAI_C_API pai_status_t pai_remove(pai_handle_t* h, pai_object_id_t oid) {
    if (!h) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null handle");
    return status_of(h->ctx->remove(ObjectId{oid}));
}

PAI_C_API pai_status_t pai_set(pai_handle_t* h, pai_object_id_t oid, const pai_attribute_t* attr) {
    if (!h || !attr) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    const auto t = h->ctx->type_of(ObjectId{oid});
    if (t == ObjectType::Null) return fail_with(PAI_STATUS_INVALID_OBJECT_ID, std::format("no object 0x{:x}", oid));
    const auto* m = find_attr(t, attr->id);
    if (!m)
        return fail_with(attr->id >= kCustomAttrStart ? PAI_STATUS_INVALID_PARAMETER : PAI_STATUS_INVALID_ATTRIBUTE,
                         std::format("{} has no standard attribute {} (custom ones: pai_set_custom)",
                                     to_string(t), attr->id));
    Value v;
    if (auto rc = to_value(*attr, m->kind, v); rc != PAI_STATUS_SUCCESS) return rc;
    return status_of(h->ctx->set(ObjectId{oid}, t, attr->id, v));
}

PAI_C_API pai_status_t pai_get(pai_handle_t* h, pai_object_id_t oid, uint32_t count, pai_attribute_t* attrs) {
    if (!h || (count && !attrs)) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    const auto t = h->ctx->type_of(ObjectId{oid});
    if (t == ObjectType::Null) return fail_with(PAI_STATUS_INVALID_OBJECT_ID, std::format("no object 0x{:x}", oid));
    for (std::uint32_t i = 0; i < count; ++i) {
        auto v = h->ctx->get(ObjectId{oid}, t, attrs[i].id);
        if (!v) return fail_with(v.error());
        if (auto rc = put_value(*v, attrs[i]); rc != PAI_STATUS_SUCCESS) return rc;
    }
    return ok();
}

PAI_C_API pai_status_t pai_set_custom(pai_handle_t* h, pai_object_id_t oid, const pai_attribute_t* attr,
                                      pai_value_kind_t kind) {
    if (!h || !attr || kind > PAI_VALUE_U8LIST) return fail_with(PAI_STATUS_INVALID_PARAMETER, "bad argument");
    if (attr->id < kCustomAttrStart)
        return fail_with(PAI_STATUS_INVALID_PARAMETER, "not a custom attribute (use pai_set)");
    Value v;
    if (auto rc = to_value(*attr, static_cast<ValueKind>(kind), v); rc != PAI_STATUS_SUCCESS) return rc;
    return status_of(h->ctx->set(ObjectId{oid}, h->ctx->type_of(ObjectId{oid}), attr->id, v));
}

PAI_C_API pai_status_t pai_get_custom(pai_handle_t* h, pai_object_id_t oid, pai_attribute_t* attr,
                                      pai_value_kind_t kind) {
    if (!h || !attr || kind > PAI_VALUE_U8LIST) return fail_with(PAI_STATUS_INVALID_PARAMETER, "bad argument");
    if (attr->id < kCustomAttrStart)
        return fail_with(PAI_STATUS_INVALID_PARAMETER, "not a custom attribute (use pai_get)");
    auto v = h->ctx->get(ObjectId{oid}, attr->id, static_cast<ValueKind>(kind));
    if (!v) return fail_with(v.error());
    if (auto rc = put_value(*v, *attr); rc != PAI_STATUS_SUCCESS) return rc;
    return ok();
}

PAI_C_API pai_status_t pai_stats(pai_handle_t* h, pai_object_id_t oid, uint32_t count, const pai_stat_id_t* ids,
                                 uint64_t* values) {
    if (!h || (count && (!ids || !values))) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    auto r = h->ctx->stats(ObjectId{oid}, std::span<const StatId>(ids, count));
    if (r) std::copy(r->begin(), r->end(), values);
    return status_of(r);
}

PAI_C_API pai_object_type_t pai_object_type(pai_handle_t* h, pai_object_id_t oid) {
    return h ? static_cast<pai_object_type_t>(h->ctx->type_of(ObjectId{oid})) : PAI_OBJECT_TYPE_NULL;
}

PAI_C_API bool pai_supports(pai_handle_t* h, pai_object_type_t type) {
    return h && h->ctx->supports(static_cast<ObjectType>(type));
}

PAI_C_API pai_status_t pai_capability(pai_handle_t* h, pai_object_type_t type, pai_attr_id_t attr,
                                      pai_attr_capability_t* cap) {
    if (!h || !cap) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    auto r = h->ctx->capability(static_cast<ObjectType>(type), attr);
    if (r) *cap = *r;
    return status_of(r);
}

PAI_C_API pai_status_t pai_omci_send(pai_handle_t* h, pai_object_id_t onu, const uint8_t* data, uint32_t length) {
    if (!h || (length && !data)) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    return status_of(h->ctx->omci_send(ObjectId{onu}, std::span<const std::uint8_t>(data, length)));
}

PAI_C_API bool pai_supports_host_path(pai_handle_t* h) { return h && h->ctx->supports_host_path(); }

PAI_C_API pai_status_t pai_packet_send(pai_handle_t* h, pai_object_id_t gem_port, const uint8_t* data,
                                       uint32_t length) {
    if (!h || !data || !length) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    return status_of(h->ctx->packet_send(ObjectId{gem_port}, std::span<const std::uint8_t>(data, length)));
}

PAI_C_API bool pai_supports_multicast_gem(pai_handle_t* h) { return h && h->ctx->supports_multicast_gem(); }

PAI_C_API const char* pai_object_type_name(pai_object_type_t type) {
    const auto name = to_string(static_cast<ObjectType>(type));
    return name == "unknown" ? "" : name.data();
}

PAI_C_API uint32_t pai_attr_count(pai_object_type_t type) {
    return static_cast<std::uint32_t>(attrs_of(static_cast<ObjectType>(type)).size());
}

PAI_C_API pai_status_t pai_attr_info(pai_object_type_t type, uint32_t index, pai_attr_info_t* info) {
    const auto attrs = attrs_of(static_cast<ObjectType>(type));
    if (!info || index >= attrs.size()) return fail_with(PAI_STATUS_INVALID_PARAMETER, "index out of range");
    fill_info(attrs[index], info);
    return ok();
}

PAI_C_API pai_status_t pai_attr_find(pai_object_type_t type, const char* name, pai_attr_info_t* info) {
    if (!name || !info) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    const auto* m = find_attr(static_cast<ObjectType>(type), std::string_view(name));
    if (!m) return fail_with(PAI_STATUS_ITEM_NOT_FOUND, std::format("no attribute '{}'", name));
    fill_info(*m, info);
    return ok();
}

PAI_C_API pai_status_t pai_attr_lookup(pai_object_type_t type, pai_attr_id_t id, pai_attr_info_t* info) {
    if (!info) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    const auto* m = find_attr(static_cast<ObjectType>(type), id);
    if (!m) return fail_with(PAI_STATUS_ITEM_NOT_FOUND, std::format("no attribute {}", id));
    fill_info(*m, info);
    return ok();
}

PAI_C_API pai_status_t pai_stat_find(pai_object_type_t type, const char* name, pai_stat_id_t* id) {
    if (!name || !id) return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    for (const auto& s : stats_of(static_cast<ObjectType>(type))) {
        if (s.name == name) {
            *id = s.id;
            return ok();
        }
    }
    return fail_with(PAI_STATUS_ITEM_NOT_FOUND, std::format("no statistic '{}'", name));
}

PAI_C_API void pai_set_event_mask(pai_handle_t* h, uint32_t mask) {
    if (h) h->mask = mask;
}

PAI_C_API pai_status_t pai_next_event(pai_handle_t* h, int32_t timeout_ms, pai_notification_t* event, uint8_t* buf,
                                      uint32_t* buf_len) {
    if (!h || !event || !buf_len || (*buf_len && !buf))
        return fail_with(PAI_STATUS_INVALID_PARAMETER, "null argument");
    std::unique_lock lk(h->mu);
    const auto ready = [&] { return !h->queue.empty(); };
    if (timeout_ms < 0) h->cv.wait(lk, ready);
    else if (!h->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), ready))
        return fail_with(PAI_STATUS_TIMEOUT, "no event");
    auto& q = h->queue.front();
    const auto need = static_cast<std::uint32_t>(q.payload.size());
    if (need > *buf_len) {
        *buf_len = need;
        return fail_with(PAI_STATUS_BUFFER_OVERFLOW, "event payload does not fit");
    }
    *event = q.n;
    if (q.n.type == PAI_NOTIFICATION_OMCI_RX) {
        if (need) std::memcpy(buf, q.payload.data(), need);
        event->data.omci_rx.data = need ? buf : nullptr;
    } else if (q.n.type == PAI_NOTIFICATION_PACKET_RX) {
        if (need) std::memcpy(buf, q.payload.data(), need);
        event->data.packet_rx.data = need ? buf : nullptr;
    }
    *buf_len = need;
    h->queue.pop_front();
    return ok();
}

PAI_C_API uint64_t pai_events_dropped(const pai_handle_t* h) {
    if (!h) return 0;
    std::lock_guard lk(const_cast<pai_handle_t*>(h)->mu);
    return h->dropped;
}

}  // extern "C"
