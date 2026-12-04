/*
 * The northbound C API (pai/pai.h) end to end against vpai's loopback:
 * metadata, error reporting, activation driven by events, OMCI, custom
 * attributes. Plain C99.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pai/pai.h>
#include <vpai_ext.h>

static int failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: CHECK(%s) failed: %s\n", __FILE__, __LINE__, \
                    #cond, pai_last_error());                                    \
            ++failures;                                                          \
        }                                                                        \
    } while (0)

#define REQUIRE(cond)                                                            \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: REQUIRE(%s) failed: %s\n", __FILE__, __LINE__, \
                    #cond, pai_last_error());                                    \
            return 1;                                                            \
        }                                                                        \
    } while (0)

/* Waits for a notification of `type` (and `object` unless NULL). */
static int wait_for(pai_handle_t *h, pai_notification_type_t type, pai_object_id_t object,
                    pai_notification_t *out, uint8_t *buf, uint32_t cap, int32_t timeout_ms) {
    int32_t waited;
    for (waited = 0; waited < timeout_ms; waited += 100) {
        uint32_t len = cap;
        pai_status_t rc = pai_next_event(h, 100, out, buf, &len);
        if (rc == PAI_STATUS_TIMEOUT) continue;
        if (rc != PAI_STATUS_SUCCESS) return 0;
        if (out->type == type && (object == PAI_NULL_OBJECT_ID || out->object == object)) return 1;
    }
    return 0;
}

int main(void) {
    static const pai_kv_t config[] = {
        {"transport", "loopback"},       {"loopback.onus", "2"},    {"loopback.sn_interval_ms", "50"},
        {"beacon_ms", "200"},            {"dba_cycle_ms", "100"},   {"step_timeout_ms", "300"},
        {"discovery_holdoff_ms", "500"}, {"omci.format", "g988"},
    };
    pai_handle_t *h = NULL;
    pai_attr_info_t info;
    pai_attribute_t a[3];
    pai_object_id_t pon = 0, onu = 0, bad = 0, tcont = 0, gem = 0, trap = 0;
    pai_notification_t ev;
    pai_serial_number_t sn;
    uint8_t buf[64];
    uint8_t frame[44];
    uint32_t len;
    pai_stat_id_t stat;
    uint64_t value;

    CHECK(pai_version() == PAI_API_VERSION);
    CHECK(strcmp(pai_status_name(PAI_STATUS_OBJECT_IN_USE), "OBJECT_IN_USE") == 0);
    CHECK(strcmp(pai_object_type_name(PAI_OBJECT_TYPE_ONU), "onu") == 0);
    CHECK(pai_attr_find(PAI_OBJECT_TYPE_PON_PORT, "admin_state", &info) == PAI_STATUS_SUCCESS);
    CHECK(info.id == PAI_PON_PORT_ATTR_ADMIN_STATE && info.kind == PAI_VALUE_BOOL &&
          (info.flags & PAI_ATTR_FLAG_CREATE_AND_SET));
    CHECK(pai_attr_lookup(PAI_OBJECT_TYPE_ONU, PAI_ONU_ATTR_SERIAL_NUMBER, &info) == PAI_STATUS_SUCCESS);
    CHECK(strcmp(info.name, "serial_number") == 0 && (info.flags & PAI_ATTR_FLAG_MANDATORY_ON_CREATE));
    CHECK(pai_attr_count(PAI_OBJECT_TYPE_ONU) > PAI_ONU_ATTR_LAST_FAIL);
    CHECK(pai_attr_find(PAI_OBJECT_TYPE_ONU, "no_such", &info) == PAI_STATUS_ITEM_NOT_FOUND);
    CHECK(pai_stat_find(PAI_OBJECT_TYPE_ONU, "us_bits", &stat) == PAI_STATUS_SUCCESS &&
          stat == PAI_ONU_STAT_US_BITS);

    CHECK(pai_open("no-such-driver", 0, NULL, &h) == PAI_STATUS_ITEM_NOT_FOUND && h == NULL);
    CHECK(strlen(pai_last_error()) > 0);
    REQUIRE(pai_open("vpai", sizeof config / sizeof config[0], config, &h) == PAI_STATUS_SUCCESS);
    CHECK(strcmp(pai_driver_name(h), "vpai") == 0);
    CHECK(pai_supports(h, PAI_OBJECT_TYPE_ONU));
    CHECK(pai_object_type(h, pai_olt(h)) == PAI_OBJECT_TYPE_OLT);

    memset(a, 0, sizeof a);
    a[0].id = PAI_PON_PORT_ATTR_INDEX;
    a[0].value.u32 = 0;
    a[1].id = PAI_PON_PORT_ATTR_TECH;
    a[1].value.u32 = PAI_PON_TECH_XGSPON;
    a[2].id = PAI_PON_PORT_ATTR_ADMIN_STATE;
    a[2].value.booldata = true;
    REQUIRE(pai_create(h, PAI_OBJECT_TYPE_PON_PORT, pai_olt(h), 3, a, &pon) == PAI_STATUS_SUCCESS);

    /* The core's metadata checks apply: state is read-only. */
    a[0].id = PAI_PON_PORT_ATTR_OPER_STATUS;
    a[0].value.u32 = 0;
    CHECK(pai_set(h, pon, &a[0]) == PAI_STATUS_ATTR_NOT_SETTABLE);

    REQUIRE(wait_for(h, PAI_NOTIFICATION_ONU_DISCOVERED, PAI_NULL_OBJECT_ID, &ev, buf, sizeof buf, 10000));
    CHECK(ev.pon_port == pon);
    sn = ev.data.onu_discovered.sn;

    memset(a, 0, sizeof a);
    a[0].id = PAI_ONU_ATTR_SERIAL_NUMBER;
    a[0].value.sn = sn;
    a[1].id = PAI_ONU_ATTR_ONU_ID;
    a[1].value.u16 = 2000;
    CHECK(pai_create(h, PAI_OBJECT_TYPE_ONU, pon, 2, a, &bad) == PAI_STATUS_INVALID_ATTR_VALUE);
    CHECK(strlen(pai_last_error()) > 0);
    a[1].value.u16 = 1;
    a[2].id = PAI_ONU_ATTR_ADMIN_STATE;
    a[2].value.booldata = true;
    REQUIRE(pai_create(h, PAI_OBJECT_TYPE_ONU, pon, 3, a, &onu) == PAI_STATUS_SUCCESS);
    CHECK(strcmp(pai_last_error(), "") == 0);

    for (;;) {
        if (!wait_for(h, PAI_NOTIFICATION_ONU_STATE_CHANGE, onu, &ev, buf, sizeof buf, 10000)) break;
        if (ev.data.onu_state.to == PAI_ONU_STATE_O5) break;
    }
    REQUIRE(ev.type == PAI_NOTIFICATION_ONU_STATE_CHANGE && ev.data.onu_state.to == PAI_ONU_STATE_O5);

    memset(a, 0, sizeof a);
    a[0].id = PAI_ONU_ATTR_STATE;
    a[1].id = PAI_ONU_ATTR_SERIAL_NUMBER;
    CHECK(pai_get(h, onu, 2, a) == PAI_STATUS_SUCCESS);
    CHECK(a[0].value.u32 == PAI_ONU_STATE_O5);
    CHECK(memcmp(&a[1].value.sn, &sn, sizeof sn) == 0);
    a[0].id = PAI_OLT_ATTR_VENDOR;
    CHECK(pai_get(h, pai_olt(h), 1, a) == PAI_STATUS_SUCCESS && strlen(a[0].value.chardata) > 0);

    CHECK(pai_stat_find(PAI_OBJECT_TYPE_ONU, "activations", &stat) == PAI_STATUS_SUCCESS);
    CHECK(pai_stats(h, onu, 1, &stat, &value) == PAI_STATUS_SUCCESS && value >= 1);

    /* G.988 MIB reset; the response's payload goes through the caller's buffer. */
    memset(frame, 0, sizeof frame);
    frame[0] = 0x80;
    frame[1] = 0x01;
    frame[2] = 0x40 | 0x0F;
    frame[3] = 0x0A;
    frame[5] = 2;
    frame[43] = 0x28;
    CHECK(pai_omci_send(h, onu, frame, sizeof frame) == PAI_STATUS_SUCCESS);
    for (;;) {
        len = 4;
        pai_status_t rc = pai_next_event(h, 5000, &ev, buf, &len);
        if (rc == PAI_STATUS_BUFFER_OVERFLOW) {
            CHECK(len >= 40);
            CHECK(len <= sizeof buf);
            len = sizeof buf;
            rc = pai_next_event(h, 0, &ev, buf, &len);
            CHECK(rc == PAI_STATUS_SUCCESS && ev.type == PAI_NOTIFICATION_OMCI_RX);
            CHECK(ev.data.omci_rx.data == buf && ev.data.omci_rx.length == len);
            CHECK(buf[0] == 0x80 && buf[1] == 0x01 && (buf[2] & 0x20));
            break;
        }
        if (rc != PAI_STATUS_SUCCESS) {
            CHECK(!"no OMCI response");
            break;
        }
    }

    /* Host path: an EAPOL-Start from the ONU is lifted, its frame copied into
     * the caller's buffer; a frame goes back down on the GEM port. */
    CHECK(pai_supports_host_path(h));
    CHECK(pai_supports_multicast_gem(h));
    memset(a, 0, sizeof a);
    a[0].id = PAI_TCONT_ATTR_ALLOC_ID;
    a[0].value.u16 = 1024;
    REQUIRE(pai_create(h, PAI_OBJECT_TYPE_TCONT, onu, 1, a, &tcont) == PAI_STATUS_SUCCESS);
    a[0].id = PAI_GEM_PORT_ATTR_GEM_ID;
    a[0].value.u16 = 1024;
    REQUIRE(pai_create(h, PAI_OBJECT_TYPE_GEM_PORT, tcont, 1, a, &gem) == PAI_STATUS_SUCCESS);
    a[0].id = PAI_TRAP_ATTR_PROTOCOL;
    a[0].value.u32 = PAI_TRAP_PROTOCOL_EAPOL;
    REQUIRE(pai_create(h, PAI_OBJECT_TYPE_TRAP, pai_olt(h), 1, a, &trap) == PAI_STATUS_SUCCESS);
    {
        static const char inject[] =
            "{\"kind\":\"onu_send_packet\",\"pon\":0,\"onu\":1,\"params\":{\"gem\":1024,"
            "\"frame\":\"0180c2000003025e00000001888e01010000\"}}";
        a[0].id = VPAI_OLT_ATTR_INJECT_COMMAND;
        a[0].value.u8list.count = sizeof inject - 1;
        a[0].value.u8list.list = (uint8_t *)inject;
        CHECK(pai_set_custom(h, pai_olt(h), &a[0], PAI_VALUE_U8LIST) == PAI_STATUS_SUCCESS);
    }
    if (wait_for(h, PAI_NOTIFICATION_PACKET_RX, gem, &ev, buf, sizeof buf, 5000)) {
        CHECK(ev.pon_port == pon && ev.data.packet_rx.onu == onu && ev.data.packet_rx.trap == trap);
        CHECK(ev.data.packet_rx.data == buf && ev.data.packet_rx.length == 18);
        CHECK(buf[12] == 0x88 && buf[13] == 0x8e);
    } else {
        CHECK(!"no PACKET_RX");
    }
    CHECK(pai_packet_send(h, gem, buf, 18) == PAI_STATUS_SUCCESS);
    CHECK(pai_packet_send(h, gem, buf, 4) == PAI_STATUS_INVALID_PARAMETER);
    CHECK(pai_remove(h, gem) == PAI_STATUS_SUCCESS);
    CHECK(pai_remove(h, tcont) == PAI_STATUS_SUCCESS);
    CHECK(pai_remove(h, trap) == PAI_STATUS_SUCCESS);

    /* A driver extension attribute needs its kind spelled out. */
    memset(a, 0, sizeof a);
    a[0].id = VPAI_PON_ATTR_TRUNK_FAIL;
    a[0].value.booldata = true;
    CHECK(pai_set(h, pon, &a[0]) == PAI_STATUS_INVALID_PARAMETER);
    CHECK(pai_set_custom(h, pon, &a[0], PAI_VALUE_BOOL) == PAI_STATUS_SUCCESS);
    a[0].value.booldata = false;
    CHECK(pai_get_custom(h, pon, &a[0], PAI_VALUE_BOOL) == PAI_STATUS_SUCCESS && a[0].value.booldata);
    a[0].value.booldata = false;
    CHECK(pai_set_custom(h, pon, &a[0], PAI_VALUE_BOOL) == PAI_STATUS_SUCCESS);

    CHECK(pai_remove(h, pon) == PAI_STATUS_OBJECT_IN_USE);
    CHECK(pai_remove(h, onu) == PAI_STATUS_SUCCESS);
    CHECK(pai_object_type(h, onu) == PAI_OBJECT_TYPE_NULL);
    CHECK(pai_events_dropped(h) == 0);

    /* Only PON state changes from here on. */
    pai_set_event_mask(h, 1u << PAI_NOTIFICATION_PON_STATE_CHANGE);
    do {
        len = sizeof buf;
    } while (pai_next_event(h, 0, &ev, buf, &len) == PAI_STATUS_SUCCESS);
    a[0].id = PAI_PON_PORT_ATTR_ADMIN_STATE;
    a[0].value.booldata = false;
    CHECK(pai_set(h, pon, &a[0]) == PAI_STATUS_SUCCESS);
    len = 0;
    CHECK(pai_next_event(h, 2000, &ev, NULL, &len) == PAI_STATUS_SUCCESS);
    CHECK(ev.type == PAI_NOTIFICATION_PON_STATE_CHANGE && ev.object == PAI_NULL_OBJECT_ID && ev.pon_port == pon);
    pai_close(h);

    if (failures) fprintf(stderr, "%d check(s) failed\n", failures);
    else printf("C API: all checks passed\n");
    return failures ? 1 : 0;
}
