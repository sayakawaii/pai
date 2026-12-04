// SPDX-License-Identifier: Apache-2.0
// C ABI entry points of the vpai driver library.
#include <new>

#include <pai/drv/pai_drv.h>

#include "driver.h"

struct pai_drv_ctx_t {
    vpai::Driver driver;
};

namespace {

vpai::Driver& drv(pai_drv_ctx_t* c) { return c->driver; }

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

pai_status_t create_object(pai_drv_ctx_t* ctx, pai_object_type_t type, pai_object_id_t parent, uint32_t count,
                           const pai_attribute_t* attrs, pai_object_id_t* oid) {
    return drv(ctx).create(type, parent, count, attrs, oid);
}

pai_status_t remove_object(pai_drv_ctx_t* ctx, pai_object_id_t oid) { return drv(ctx).remove(oid); }

pai_status_t set_attribute(pai_drv_ctx_t* ctx, pai_object_id_t oid, const pai_attribute_t* attr) {
    return drv(ctx).set(oid, attr);
}

pai_status_t get_attribute(pai_drv_ctx_t* ctx, pai_object_id_t oid, uint32_t count, pai_attribute_t* attrs) {
    return drv(ctx).get(oid, count, attrs);
}

pai_status_t get_stats(pai_drv_ctx_t* ctx, pai_object_id_t oid, uint32_t count, const pai_stat_id_t* ids,
                       uint64_t* counters) {
    return drv(ctx).stats(oid, count, ids, counters);
}

pai_object_type_t object_type_query(pai_drv_ctx_t* ctx, pai_object_id_t oid) { return drv(ctx).type_of(oid); }

pai_status_t query_object_support(pai_drv_ctx_t*, pai_object_type_t type, bool* supported) {
    if (!supported) return PAI_STATUS_INVALID_PARAMETER;
    *supported = type > PAI_OBJECT_TYPE_NULL && type < PAI_OBJECT_TYPE_MAX;
    return PAI_STATUS_SUCCESS;
}

pai_status_t query_attr_capability(pai_drv_ctx_t* ctx, pai_object_type_t type, pai_attr_id_t attr,
                                   pai_attr_capability_t* cap) {
    return drv(ctx).capability(type, attr, cap);
}

pai_status_t omci_send(pai_drv_ctx_t* ctx, pai_object_id_t onu, const uint8_t* data, uint32_t length) {
    return drv(ctx).omci_send(onu, data, length);
}

pai_status_t create_objects_bulk(pai_drv_ctx_t* ctx, pai_object_type_t type, pai_object_id_t parent,
                                 uint32_t n, const uint32_t* counts, const pai_attribute_t* const* lists,
                                 pai_status_t* statuses, pai_object_id_t* oids) {
    if (!counts || !lists || !statuses || !oids) return PAI_STATUS_INVALID_PARAMETER;
    pai_status_t overall = PAI_STATUS_SUCCESS;
    for (uint32_t i = 0; i < n; ++i) {
        statuses[i] = drv(ctx).create(type, parent, counts[i], lists[i], &oids[i]);
        if (statuses[i] != PAI_STATUS_SUCCESS) overall = PAI_STATUS_FAILURE;
    }
    return overall;
}

pai_status_t shutdown_warm(pai_drv_ctx_t* ctx) {
    if (!ctx) return PAI_STATUS_INVALID_PARAMETER;
    const pai_status_t rc = ctx->driver.stop_warm();
    if (rc == PAI_STATUS_SUCCESS) delete ctx;
    return rc;
}

pai_status_t reconcile_end(pai_drv_ctx_t* ctx, uint32_t* removed) { return drv(ctx).reconcile_end(removed); }

pai_status_t packet_send(pai_drv_ctx_t* ctx, pai_object_id_t gem, const uint8_t* data, uint32_t length) {
    return drv(ctx).packet_send(gem, data, length);
}

const pai_drv_api_t kApi = {
    PAI_API_VERSION,
    "vpai",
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
    create_objects_bulk,
    shutdown_warm,
    reconcile_end,
    packet_send,
};

}  // namespace

extern "C" __attribute__((visibility("default"))) const pai_drv_api_t* pai_drv_get_api(void) { return &kApi; }
