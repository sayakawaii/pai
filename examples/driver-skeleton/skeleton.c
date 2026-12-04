/*
 * Minimal PAI driver in C99: a starting point for chip vendors.
 *
 * It loads, reports its identity through the OLT object and answers every
 * other call with PAI_STATUS_NOT_SUPPORTED. Grow it one object type at a
 * time, enable each in query_object_support(), and run pai-conformance
 * against it after every step.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <pai/drv/pai_drv.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Object IDs: object type in the top 16 bits, as vpai does. Any scheme works
 * as long as 0 is never used and object_type_query() can recover the type. */
#define OID(type, n) (((pai_object_id_t)(type) << 48) | (pai_object_id_t)(n))

struct pai_drv_ctx_t {
    pai_object_id_t olt;
    pai_notification_fn notify; /* call from your event thread */
    void *notify_user_data;
    char chip[PAI_CHARDATA_LEN];
};

static const char *config_value(const pai_drv_init_t *init, const char *key, const char *fallback) {
    for (uint32_t i = 0; i < init->config_count; ++i)
        if (strcmp(init->config[i].key, key) == 0) return init->config[i].value;
    return fallback;
}

static pai_status_t initialize(const pai_drv_init_t *init, pai_drv_ctx_t **ctx, pai_object_id_t *olt) {
    if (!init || !ctx || !olt) return PAI_STATUS_INVALID_PARAMETER;
    if ((init->api_version >> 16) != PAI_API_VERSION_MAJOR) return PAI_STATUS_VERSION_MISMATCH;
    pai_drv_ctx_t *c = calloc(1, sizeof *c);
    if (!c) return PAI_STATUS_NO_MEMORY;
    c->olt = OID(PAI_OBJECT_TYPE_OLT, 1);
    c->notify = init->notify;
    c->notify_user_data = init->notify_user_data;
    /* Which chip instance to open: a PCI address, a device node, an index. */
    snprintf(c->chip, sizeof c->chip, "%s", config_value(init, "chip", "0"));
    *ctx = c;
    *olt = c->olt;
    return PAI_STATUS_SUCCESS;
}

static void drv_shutdown(pai_drv_ctx_t *ctx) { free(ctx); }

static pai_status_t create_object(pai_drv_ctx_t *ctx, pai_object_type_t type, pai_object_id_t parent,
                                  uint32_t attr_count, const pai_attribute_t *attrs, pai_object_id_t *oid) {
    (void)ctx, (void)type, (void)parent, (void)attr_count, (void)attrs, (void)oid;
    return PAI_STATUS_NOT_SUPPORTED;
}

static pai_status_t remove_object(pai_drv_ctx_t *ctx, pai_object_id_t oid) {
    (void)ctx, (void)oid;
    return PAI_STATUS_NOT_SUPPORTED;
}

static pai_status_t set_attribute(pai_drv_ctx_t *ctx, pai_object_id_t oid, const pai_attribute_t *attr) {
    if (!attr) return PAI_STATUS_INVALID_PARAMETER;
    return oid == ctx->olt ? PAI_STATUS_ATTR_NOT_SETTABLE : PAI_STATUS_INVALID_OBJECT_ID;
}

static void put_chars(pai_attribute_t *a, const char *s) {
    snprintf(a->value.chardata, PAI_CHARDATA_LEN, "%s", s);
}

static pai_status_t get_attribute(pai_drv_ctx_t *ctx, pai_object_id_t oid, uint32_t attr_count,
                                  pai_attribute_t *attrs) {
    if (attr_count && !attrs) return PAI_STATUS_INVALID_PARAMETER;
    if (oid != ctx->olt) return PAI_STATUS_INVALID_OBJECT_ID;
    for (uint32_t i = 0; i < attr_count; ++i) {
        pai_attribute_t *a = &attrs[i];
        switch (a->id) {
        case PAI_OLT_ATTR_VENDOR: put_chars(a, "Example"); break;
        case PAI_OLT_ATTR_MODEL: put_chars(a, ctx->chip); break;
        case PAI_OLT_ATTR_MAX_PON_PORTS: a->value.u32 = 0; break;
        case PAI_OLT_ATTR_OMCI_FORMAT: a->value.u32 = PAI_OMCI_FORMAT_G988_BINARY; break;
        case PAI_OLT_ATTR_DRIVER_VERSION: put_chars(a, "0.0.1"); break;
        case PAI_OLT_ATTR_WARM_BOOT:
        case PAI_OLT_ATTR_RECONCILING:
        case PAI_OLT_ATTR_MULTICAST_GEM: a->value.booldata = false; break;
        default: return PAI_STATUS_INVALID_ATTRIBUTE;
        }
    }
    return PAI_STATUS_SUCCESS;
}

static pai_status_t get_stats(pai_drv_ctx_t *ctx, pai_object_id_t oid, uint32_t count, const pai_stat_id_t *ids,
                              uint64_t *counters) {
    (void)ctx, (void)oid, (void)count, (void)ids, (void)counters;
    return PAI_STATUS_NOT_SUPPORTED;
}

static pai_object_type_t object_type_query(pai_drv_ctx_t *ctx, pai_object_id_t oid) {
    return oid == ctx->olt ? PAI_OBJECT_TYPE_OLT : PAI_OBJECT_TYPE_NULL;
}

static pai_status_t query_object_support(pai_drv_ctx_t *ctx, pai_object_type_t type, bool *supported) {
    (void)ctx;
    if (!supported) return PAI_STATUS_INVALID_PARAMETER;
    *supported = type == PAI_OBJECT_TYPE_OLT;
    return PAI_STATUS_SUCCESS;
}

static pai_status_t query_attr_capability(pai_drv_ctx_t *ctx, pai_object_type_t type, pai_attr_id_t attr,
                                          pai_attr_capability_t *cap) {
    (void)ctx;
    if (!cap) return PAI_STATUS_INVALID_PARAMETER;
    if (type != PAI_OBJECT_TYPE_OLT) return PAI_STATUS_NOT_SUPPORTED;
    if (attr > PAI_OLT_ATTR_MULTICAST_GEM) return PAI_STATUS_INVALID_ATTRIBUTE;
    memset(cap, 0, sizeof *cap);
    cap->get_implemented = true;
    return PAI_STATUS_SUCCESS;
}

static pai_status_t omci_send(pai_drv_ctx_t *ctx, pai_object_id_t onu, const uint8_t *data, uint32_t length) {
    (void)ctx, (void)onu, (void)data, (void)length;
    return PAI_STATUS_NOT_SUPPORTED;
}

static const pai_drv_api_t api = {
    .api_version = PAI_API_VERSION,
    .name = "skeleton",
    .initialize = initialize,
    .shutdown = drv_shutdown,
    .create_object = create_object,
    .remove_object = remove_object,
    .set_attribute = set_attribute,
    .get_attribute = get_attribute,
    .get_stats = get_stats,
    .object_type_query = object_type_query,
    .query_object_support = query_object_support,
    .query_attr_capability = query_attr_capability,
    .omci_send = omci_send,
    /* Optional members left NULL: create_objects_bulk, shutdown_warm, reconcile_end. */
};

__attribute__((visibility("default"))) const pai_drv_api_t *pai_drv_get_api(void) { return &api; }
