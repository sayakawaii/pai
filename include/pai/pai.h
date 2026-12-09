/*
 * PAI northbound C API (API 0.6).
 *
 * A C binding of the PAI core for applications that are not written in
 * C++26: Go through cgo, Python through ctypes or cffi, or plain C. It uses
 * the object model, attribute IDs, value union and status codes of the
 * southbound header, and the core checks every call against the attribute
 * metadata before it reaches the driver, exactly as for the C++ API.
 *
 * Every function may be called from any thread. Notifications are queued
 * per handle and read with pai_next_event().
 *
 * Library: libpai_c (pkg-config: pai). Plain C99.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef PAI_PAI_H
#define PAI_PAI_H

#include <pai/drv/pai_drv.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__)
#define PAI_C_API __attribute__((visibility("default")))
#else
#define PAI_C_API
#endif

typedef struct pai_handle pai_handle_t;

/* The pai_attribute_value_t member an attribute uses. */
typedef enum pai_value_kind_t {
    PAI_VALUE_BOOL = 0,    /* booldata */
    PAI_VALUE_U8 = 1,      /* u8       */
    PAI_VALUE_U16 = 2,     /* u16      */
    PAI_VALUE_U32 = 3,     /* u32      */
    PAI_VALUE_U64 = 4,     /* u64      */
    PAI_VALUE_S32 = 5,     /* s32      */
    PAI_VALUE_OID = 6,     /* oid      */
    PAI_VALUE_SN = 7,      /* sn       */
    PAI_VALUE_CHARDATA = 8, /* chardata */
    PAI_VALUE_U8LIST = 9   /* u8list   */
} pai_value_kind_t;

#define PAI_ATTR_FLAG_MANDATORY_ON_CREATE 0x01u
#define PAI_ATTR_FLAG_CREATE_ONLY 0x02u
#define PAI_ATTR_FLAG_CREATE_AND_SET 0x04u
#define PAI_ATTR_FLAG_READ_ONLY 0x08u

typedef struct pai_attr_info_t {
    pai_attr_id_t id;
    const char *name; /* static storage, e.g. "admin_state" */
    pai_value_kind_t kind;
    uint32_t flags;   /* PAI_ATTR_FLAG_* */
} pai_attr_info_t;

/* --- Library ------------------------------------------------------------ */

/* PAI_API_VERSION the library was built with. */
PAI_C_API uint32_t pai_version(void);
/* "SUCCESS", "INVALID_ATTR_VALUE", ...; static storage. */
PAI_C_API const char *pai_status_name(pai_status_t status);
/* Description of the last failure on the calling thread, "" if none. Valid
 * until the next call on this thread. */
PAI_C_API const char *pai_last_error(void);

/* --- Instance ----------------------------------------------------------- */

/* Loads `driver` (a short name resolved through $PAI_DRIVER_PATH and the
 * install libdir, or a path to the shared library) and initializes it with
 * the key/value configuration. */
PAI_C_API pai_status_t pai_open(const char *driver, uint32_t config_count, const pai_kv_t *config,
                                pai_handle_t **handle);
/* Shuts the driver down (cold) unless pai_shutdown_warm() was called, and
 * frees the handle. No call may be in progress on it. */
PAI_C_API void pai_close(pai_handle_t *handle);
PAI_C_API const char *pai_driver_name(const pai_handle_t *handle);
PAI_C_API pai_object_id_t pai_olt(const pai_handle_t *handle);

/* Warm restart (spec section 3). */
PAI_C_API bool pai_supports_warm_restart(const pai_handle_t *handle);
PAI_C_API bool pai_warm_booted(const pai_handle_t *handle);
PAI_C_API bool pai_reconciling(const pai_handle_t *handle);
PAI_C_API pai_status_t pai_shutdown_warm(pai_handle_t *handle);
PAI_C_API pai_status_t pai_end_reconcile(pai_handle_t *handle, uint32_t *removed);

/* --- Objects ------------------------------------------------------------ */

/* Standard attributes only; set custom ones after creation with
 * pai_set_custom(). */
PAI_C_API pai_status_t pai_create(pai_handle_t *handle, pai_object_type_t type, pai_object_id_t parent,
                                  uint32_t count, const pai_attribute_t *attrs, pai_object_id_t *oid);
PAI_C_API pai_status_t pai_remove(pai_handle_t *handle, pai_object_id_t oid);
PAI_C_API pai_status_t pai_set(pai_handle_t *handle, pai_object_id_t oid, const pai_attribute_t *attr);
/* As the southbound get_attribute: chardata is NUL-terminated; for u8list
 * the caller provides list/count, and when it is too small the call sets
 * count to the required size and returns PAI_STATUS_BUFFER_OVERFLOW. */
PAI_C_API pai_status_t pai_get(pai_handle_t *handle, pai_object_id_t oid, uint32_t count, pai_attribute_t *attrs);
/* Driver extension attributes (>= PAI_ATTR_CUSTOM_RANGE_START), which have
 * no metadata: the caller names the value kind. */
PAI_C_API pai_status_t pai_set_custom(pai_handle_t *handle, pai_object_id_t oid, const pai_attribute_t *attr,
                                      pai_value_kind_t kind);
PAI_C_API pai_status_t pai_get_custom(pai_handle_t *handle, pai_object_id_t oid, pai_attribute_t *attr,
                                      pai_value_kind_t kind);
PAI_C_API pai_status_t pai_stats(pai_handle_t *handle, pai_object_id_t oid, uint32_t count, const pai_stat_id_t *ids,
                                 uint64_t *values);
/* PAI_OBJECT_TYPE_NULL for an ID that is not a live object. */
PAI_C_API pai_object_type_t pai_object_type(pai_handle_t *handle, pai_object_id_t oid);
PAI_C_API bool pai_supports(pai_handle_t *handle, pai_object_type_t type);
PAI_C_API pai_status_t pai_capability(pai_handle_t *handle, pai_object_type_t type, pai_attr_id_t attr,
                                      pai_attr_capability_t *cap);
/* One OMCI message in the format PAI_OLT_ATTR_OMCI_FORMAT names. */
PAI_C_API pai_status_t pai_omci_send(pai_handle_t *handle, pai_object_id_t onu, const uint8_t *data,
                                     uint32_t length);
/* Host path (API 0.4): PAI_OBJECT_TYPE_TRAP objects lift frames from ONUs as
 * PAI_NOTIFICATION_PACKET_RX; pai_packet_send transmits one frame downstream
 * on a GEM port, tagged as it should appear on the PON. */
PAI_C_API bool pai_supports_host_path(pai_handle_t *handle);
PAI_C_API pai_status_t pai_packet_send(pai_handle_t *handle, pai_object_id_t gem_port, const uint8_t *data,
                                       uint32_t length);

/* Multicast GEM ports (API 0.5, optional): a GEM port created on a PON port,
 * downstream only, sent to every ONU of the port. */
PAI_C_API bool pai_supports_multicast_gem(pai_handle_t *handle);

/* --- Metadata ----------------------------------------------------------- */

/* "pon_port", "onu", ...; "" for an unknown type. */
PAI_C_API const char *pai_object_type_name(pai_object_type_t type);
/* Standard attributes of `type`, index 0 .. pai_attr_count() - 1. */
PAI_C_API uint32_t pai_attr_count(pai_object_type_t type);
PAI_C_API pai_status_t pai_attr_info(pai_object_type_t type, uint32_t index, pai_attr_info_t *info);
/* By name ("admin_state") or by ID. */
PAI_C_API pai_status_t pai_attr_find(pai_object_type_t type, const char *name, pai_attr_info_t *info);
PAI_C_API pai_status_t pai_attr_lookup(pai_object_type_t type, pai_attr_id_t id, pai_attr_info_t *info);
PAI_C_API pai_status_t pai_stat_find(pai_object_type_t type, const char *name, pai_stat_id_t *id);

/* --- Events ------------------------------------------------------------- */

/* Which notifications are queued: bit (1u << pai_notification_type_t).
 * All by default; filtered events are discarded. */
PAI_C_API void pai_set_event_mask(pai_handle_t *handle, uint32_t mask);
/* Takes the oldest queued notification. Waits up to timeout_ms (negative:
 * forever, 0: just poll) and returns PAI_STATUS_TIMEOUT when none came.
 * The OMCI_RX and PACKET_RX payloads are copied into buf (*buf_len bytes
 * available) and event->data.omci_rx.data / packet_rx.data points there; if
 * it does not fit, *buf_len is set
 * to the size needed, the event stays queued and the call returns
 * PAI_STATUS_BUFFER_OVERFLOW. buf may be NULL when *buf_len is 0. */
PAI_C_API pai_status_t pai_next_event(pai_handle_t *handle, int32_t timeout_ms, pai_notification_t *event,
                                      uint8_t *buf, uint32_t *buf_len);
/* The queue holds 65536 notifications; beyond that the oldest are dropped
 * and counted here. */
PAI_C_API uint64_t pai_events_dropped(const pai_handle_t *handle);

#ifdef __cplusplus
}
#endif

#endif /* PAI_PAI_H */
