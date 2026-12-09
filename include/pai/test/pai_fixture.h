/*
 * PAI conformance test fixture (C99).
 *
 * Some conformance tests need a physical-layer stimulus that no PAI function
 * produces: an ONU losing signal, an ONU losing power, the feeder fibre of a
 * PON port being cut. A fixture produces them. In a lab that means an optical
 * switch or attenuator per fibre and a power relay per ONU; for a simulated
 * chip it is a vendor test hook. The conformance runner loads the fixture as
 * libpai_fixture_<driver name>.so (or PAI_CONFORMANCE_FIXTURE) and skips the
 * tests whose actions it does not support.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef PAI_TEST_PAI_FIXTURE_H_
#define PAI_TEST_PAI_FIXTURE_H_

#include <pai/drv/pai_drv.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 2 appends send_upstream; the runner accepts fixtures of version 1 too. */
#define PAI_FIXTURE_VERSION 2

typedef enum pai_fixture_action_t {
    /* The ONU loses downstream signal for less than a second and then
     * recovers on its own (LOSi in G.984.3 / G.9807.1, cleared once the ONU
     * is ranged again). */
    PAI_FIXTURE_ONU_LOS = 0,
    /* The ONU loses power: it sends dying gasp, then goes silent. */
    PAI_FIXTURE_ONU_POWER_OFF = 1,
    /* Power comes back; the ONU starts again from O1. */
    PAI_FIXTURE_ONU_POWER_ON = 2,
    /* The feeder fibre between the PON port and the splitter is cut. */
    PAI_FIXTURE_FEEDER_CUT = 3,
    PAI_FIXTURE_FEEDER_RESTORE = 4,
    /* The ONU's upstream path degrades to a pre-FEC bit error rate of about
     * 10^-7: above the default SD threshold (10^-9), below SF (10^-5). */
    PAI_FIXTURE_ONU_SIGNAL_DEGRADE = 5,
    /* Upstream bit error rate of about 10^-4: above the default SF threshold. */
    PAI_FIXTURE_ONU_SIGNAL_FAIL = 6,
    /* The upstream path is clean again. */
    PAI_FIXTURE_ONU_SIGNAL_RESTORE = 7,
    /* The ONU's transmitter stays on outside its grants (rogue ONU). */
    PAI_FIXTURE_ONU_ROGUE_START = 8,
    PAI_FIXTURE_ONU_ROGUE_STOP = 9,
    /* The ONU stops acting on Deactivate_ONU-ID, and starts again. */
    PAI_FIXTURE_ONU_IGNORE_DEACTIVATE = 10,
    PAI_FIXTURE_ONU_OBEY_DEACTIVATE = 11
} pai_fixture_action_t;

/* What an action applies to. The ONU fields are unset for feeder actions. */
typedef struct pai_fixture_target_t {
    uint32_t pon_index;          /* PAI_PON_PORT_ATTR_INDEX                  */
    pai_object_id_t pon_port;    /* the PON port object                      */
    uint16_t onu_id;             /* ONU-ID assigned by the test              */
    pai_serial_number_t serial;  /* the physical ONU                         */
} pai_fixture_target_t;

/*
 * Services the runner offers. A fixture for a simulated chip uses them to
 * reach the driver's own test hooks; a lab fixture normally ignores them.
 */
typedef struct pai_fixture_host_t {
    void *user;
    pai_object_id_t olt;
    /* Set a vendor attribute (PAI_ATTR_CUSTOM_RANGE_START and up) through
     * the driver under test. */
    pai_status_t (*set_bool)(void *user, pai_object_id_t oid, pai_attr_id_t attr, bool value);
    pai_status_t (*set_u8list)(void *user, pai_object_id_t oid, pai_attr_id_t attr, const uint8_t *data,
                               uint32_t count);
} pai_fixture_host_t;

typedef struct pai_fixture_ctx_t pai_fixture_ctx_t;

typedef struct pai_fixture_api_t {
    uint32_t version; /* PAI_FIXTURE_VERSION */
    const char *name;

    /* Called once per test with the driver under test already initialised.
     * config is PAI_CONFORMANCE_FIXTURE_CONFIG ("k=v,k=v"). */
    pai_status_t (*open)(const pai_fixture_host_t *host, uint32_t config_count, const pai_kv_t *config,
                         pai_fixture_ctx_t **ctx);
    /* Called before the driver is shut down. Undoes any action still in
     * effect (powers ONUs back on, restores fibres). */
    void (*close)(pai_fixture_ctx_t *ctx);

    bool (*supports)(pai_fixture_ctx_t *ctx, pai_fixture_action_t action);
    /* Returns once the stimulus is applied; the effects follow
     * asynchronously. */
    pai_status_t (*apply)(pai_fixture_ctx_t *ctx, pai_fixture_action_t action, const pai_fixture_target_t *target);

    /* ---- version 2; may be NULL ---- */

    /* The ONU sends one Ethernet frame upstream on its GEM port gem_id, as a
     * subscriber device behind a UNI would (host path tests, spec S-8.25).
     * Called with target NULL, returns PAI_STATUS_NOT_SUPPORTED when the
     * fixture cannot send frames after all; any other status means it can. */
    pai_status_t (*send_upstream)(pai_fixture_ctx_t *ctx, const pai_fixture_target_t *target, uint16_t gem_id,
                                  const uint8_t *frame, uint32_t length);
} pai_fixture_api_t;

const pai_fixture_api_t *pai_fixture_get_api(void);

#ifdef __cplusplus
}
#endif

#endif /* PAI_TEST_PAI_FIXTURE_H_ */
