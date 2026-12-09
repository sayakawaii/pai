/*
 * PAI - PON Abstraction Interface
 * Southbound driver ABI (pure C, C99).
 *
 * A chip vendor implements this header in a shared library and exports
 * `pai_drv_get_api()`. The PAI core loads the library with dlopen() and talks
 * to the chip exclusively through the function table returned there.
 *
 * Abstraction level: the driver owns everything below the object boundary
 * (ONU activation, ranging, PLOAM, DBA, key exchange). The upper layer creates
 * and configures objects and receives notifications.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef PAI_DRV_H_
#define PAI_DRV_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------ */
/* Versioning                                                               */
/* ------------------------------------------------------------------------ */

#define PAI_API_VERSION_MAJOR 0
#define PAI_API_VERSION_MINOR 6
#define PAI_API_VERSION ((PAI_API_VERSION_MAJOR << 16) | PAI_API_VERSION_MINOR)

/* Minor version that introduced a feature; members of pai_drv_api_t added
 * after 0.1 may only be read when the driver's minor is at least this. */
#define PAI_API_MINOR_WARM_RESTART 2
#define PAI_API_MINOR_PM 3 /* PHY counters, SD/SF alarms, GEM port stats */
#define PAI_API_MINOR_TWDM 3 /* NG-PON2 channel groups and ONU tuning */
#define PAI_API_MINOR_HOST_PATH 4 /* protocol traps and packet I/O */
#define PAI_API_MINOR_MULTICAST 5 /* multicast GEM ports on a PON port */

/* Symbol every driver library must export. */
#define PAI_DRV_ENTRY_SYMBOL "pai_drv_get_api"

/* ------------------------------------------------------------------------ */
/* Status codes                                                             */
/* ------------------------------------------------------------------------ */

typedef int32_t pai_status_t;

#define PAI_STATUS_SUCCESS              0
#define PAI_STATUS_FAILURE             (-1)
#define PAI_STATUS_NOT_SUPPORTED       (-2)
#define PAI_STATUS_NO_MEMORY           (-3)
#define PAI_STATUS_INVALID_PARAMETER   (-4)
#define PAI_STATUS_INVALID_OBJECT_ID   (-5)
#define PAI_STATUS_INVALID_ATTRIBUTE   (-6)
#define PAI_STATUS_INVALID_ATTR_VALUE  (-7)
#define PAI_STATUS_MANDATORY_ATTR_MISSING (-8)
#define PAI_STATUS_ATTR_NOT_SETTABLE   (-9)
#define PAI_STATUS_ITEM_ALREADY_EXISTS (-10)
#define PAI_STATUS_ITEM_NOT_FOUND      (-11)
#define PAI_STATUS_OBJECT_IN_USE       (-12)
#define PAI_STATUS_TABLE_FULL          (-13)
#define PAI_STATUS_BUFFER_OVERFLOW     (-14)
#define PAI_STATUS_BUSY                (-15)
#define PAI_STATUS_UNINITIALIZED       (-16)
#define PAI_STATUS_TIMEOUT             (-17)
#define PAI_STATUS_VERSION_MISMATCH    (-18)

/* ------------------------------------------------------------------------ */
/* Identifiers                                                              */
/* ------------------------------------------------------------------------ */

/*
 * Object identifiers are opaque to the upper layer. Drivers are free to encode
 * whatever they like, but 0 is reserved for "null object" and the object type
 * must be recoverable through pai_drv_api_t::object_type_query.
 */
typedef uint64_t pai_object_id_t;
#define PAI_NULL_OBJECT_ID ((pai_object_id_t)0)

typedef enum pai_object_type_t {
    PAI_OBJECT_TYPE_NULL = 0,
    PAI_OBJECT_TYPE_OLT = 1,         /* the chip instance itself              */
    PAI_OBJECT_TYPE_PON_PORT = 2,    /* channel termination                   */
    PAI_OBJECT_TYPE_ONU = 3,
    PAI_OBJECT_TYPE_TCONT = 4,       /* one Alloc-ID                          */
    PAI_OBJECT_TYPE_GEM_PORT = 5,    /* GEM / XGEM port                       */
    PAI_OBJECT_TYPE_DBA_PROFILE = 6, /* bandwidth envelope shared by T-CONTs  */
    PAI_OBJECT_TYPE_TRANSCEIVER = 7, /* PON-side optics (DDM)                 */
    PAI_OBJECT_TYPE_FLOW = 8,        /* classifier + VLAN action (0.2)        */
    PAI_OBJECT_TYPE_PROTECTION_GROUP = 9, /* Type-B pair of PON ports (0.2)   */
    PAI_OBJECT_TYPE_CHANNEL_GROUP = 10,   /* NG-PON2 TWDM channels on one ODN (0.3) */
    PAI_OBJECT_TYPE_TRAP = 11,            /* frames from ONUs lifted to the host (0.4) */
    PAI_OBJECT_TYPE_MAX
} pai_object_type_t;

/* ------------------------------------------------------------------------ */
/* Enumerations                                                             */
/* ------------------------------------------------------------------------ */

typedef enum pai_pon_tech_t {
    PAI_PON_TECH_GPON = 0,     /* ITU-T G.984         */
    PAI_PON_TECH_XGPON = 1,    /* ITU-T G.987         */
    PAI_PON_TECH_XGSPON = 2,   /* ITU-T G.9807.1      */
    PAI_PON_TECH_NGPON2 = 3,   /* ITU-T G.989         */
    PAI_PON_TECH_50GPON = 4,   /* ITU-T G.9804        */
    PAI_PON_TECH_EPON = 16,    /* reserved: IEEE 802.3ah  */
    PAI_PON_TECH_10GEPON = 17  /* reserved: IEEE 802.3av  */
} pai_pon_tech_t;

/* ONU activation states as seen from the OLT (G.984.3 / G.9807.1 / G.989.3). */
typedef enum pai_onu_state_t {
    PAI_ONU_STATE_UNKNOWN = 0,
    PAI_ONU_STATE_O1 = 1, /* initial                      */
    PAI_ONU_STATE_O2 = 2, /* standby / serial number (O2-3) */
    PAI_ONU_STATE_O3 = 3, /* serial number (GPON)         */
    PAI_ONU_STATE_O4 = 4, /* ranging                      */
    PAI_ONU_STATE_O5 = 5, /* operation                    */
    PAI_ONU_STATE_O6 = 6, /* intermittent LODS            */
    PAI_ONU_STATE_O7 = 7, /* emergency stop               */
    PAI_ONU_STATE_O8 = 8, /* downstream tuning (NG-PON2)  */
    PAI_ONU_STATE_O9 = 9  /* upstream tuning (NG-PON2)    */
} pai_onu_state_t;

typedef enum pai_oper_status_t {
    PAI_OPER_STATUS_UNKNOWN = 0,
    PAI_OPER_STATUS_UP = 1,
    PAI_OPER_STATUS_DOWN = 2
} pai_oper_status_t;

typedef enum pai_auth_mode_t {
    PAI_AUTH_MODE_SERIAL_NUMBER = 0, /* SN match only                      */
    PAI_AUTH_MODE_PASSWORD = 1       /* SN + Registration ID (password)    */
} pai_auth_mode_t;

typedef enum pai_dba_additional_t {
    PAI_DBA_ADDITIONAL_NONE = 0,
    PAI_DBA_ADDITIONAL_NON_ASSURED = 1,
    PAI_DBA_ADDITIONAL_BEST_EFFORT = 2
} pai_dba_additional_t;

typedef enum pai_gem_direction_t {
    PAI_GEM_DIRECTION_BIDIRECTIONAL = 0,
    PAI_GEM_DIRECTION_DOWNSTREAM = 1  /* always, for a multicast GEM port */
} pai_gem_direction_t;

typedef enum pai_tcont_state_t {
    PAI_TCONT_STATE_PENDING = 0,  /* waiting for the ONU to reach O5   */
    PAI_TCONT_STATE_ASSIGNED = 1  /* Assign_Alloc-ID acknowledged       */
} pai_tcont_state_t;

typedef enum pai_omci_format_t {
    PAI_OMCI_FORMAT_G988_BINARY = 0, /* baseline/extended OMCI frames   */
    PAI_OMCI_FORMAT_JSON = 1         /* simulator envelope (vpai)        */
} pai_omci_format_t;

/* Defects detected at the OLT for one ONU (TR-385 items-detected-at-olt-for-v-ani). */
typedef enum pai_onu_alarm_t {
    PAI_ONU_ALARM_LOS = 0,        /* LOSi / LOBi: no upstream bursts from ONU */
    PAI_ONU_ALARM_DYING_GASP = 1, /* DGi                                     */
    PAI_ONU_ALARM_ROGUE = 2,      /* rogue ONU detected                       */
    PAI_ONU_ALARM_SUF = 3,        /* start-up failure                         */
    PAI_ONU_ALARM_DF = 4,         /* deactivation failure                     */
    PAI_ONU_ALARM_AUTH_FAIL = 5,  /* registration ID mismatch                 */
    PAI_ONU_ALARM_SD = 6,         /* SDi: upstream BER above SD threshold (0.3) */
    PAI_ONU_ALARM_SF = 7,         /* SFi: upstream BER above SF threshold (0.3) */
    PAI_ONU_ALARM_MAX
} pai_onu_alarm_t;

typedef enum pai_activation_fail_t {
    PAI_ACTIVATION_FAIL_NONE = 0,
    PAI_ACTIVATION_FAIL_TIMEOUT = 1,
    PAI_ACTIVATION_FAIL_AUTH = 2,
    PAI_ACTIVATION_FAIL_ADMIN_DOWN = 3,
    PAI_ACTIVATION_FAIL_ID_CONFLICT = 4
} pai_activation_fail_t;

/* ------------------------------------------------------------------------ */
/* Attributes                                                               */
/* ------------------------------------------------------------------------ */

typedef uint32_t pai_attr_id_t;

/* Range reserved for vendor extensions in every object type. */
#define PAI_ATTR_CUSTOM_RANGE_START 0x10000000u

typedef struct pai_u8_list_t {
    uint32_t count;
    uint8_t *list;
} pai_u8_list_t;

typedef struct pai_serial_number_t {
    uint8_t vendor_id[4]; /* ASCII, e.g. "ABCD" */
    uint8_t vssn[4];
} pai_serial_number_t;

#define PAI_CHARDATA_LEN 64

typedef union pai_attribute_value_t {
    bool booldata;
    uint8_t u8;
    uint16_t u16;
    uint32_t u32;
    uint64_t u64;
    int32_t s32;
    pai_object_id_t oid;
    pai_serial_number_t sn;
    char chardata[PAI_CHARDATA_LEN]; /* NUL terminated */
    pai_u8_list_t u8list;
} pai_attribute_value_t;

typedef struct pai_attribute_t {
    pai_attr_id_t id;
    pai_attribute_value_t value;
} pai_attribute_t;

/*
 * Attribute flag legend used in the comments below:
 *   MC  mandatory on create      CO  create only (not settable later)
 *   CS  create and set           RO  read only
 */

typedef enum pai_olt_attr_t {
    PAI_OLT_ATTR_VENDOR = 0,           /* chardata RO                        */
    PAI_OLT_ATTR_MODEL = 1,            /* chardata RO                        */
    PAI_OLT_ATTR_MAX_PON_PORTS = 2,    /* u32 RO                             */
    PAI_OLT_ATTR_OMCI_FORMAT = 3,      /* u32 pai_omci_format_t RO           */
    PAI_OLT_ATTR_DRIVER_VERSION = 4,   /* chardata RO                        */
    PAI_OLT_ATTR_WARM_BOOT = 5,        /* bool RO: started from saved state   (0.2) */
    PAI_OLT_ATTR_RECONCILING = 6,      /* bool RO: reconcile window is open   (0.2) */
    PAI_OLT_ATTR_MULTICAST_GEM = 7,    /* bool RO: multicast GEM ports        (0.5) */
    PAI_OLT_ATTR_CUSTOM_RANGE_START = PAI_ATTR_CUSTOM_RANGE_START
} pai_olt_attr_t;

typedef enum pai_pon_port_attr_t {
    PAI_PON_PORT_ATTR_INDEX = 0,            /* u32 MC CO                         */
    PAI_PON_PORT_ATTR_TECH = 1,             /* u32 pai_pon_tech_t MC CO          */
    PAI_PON_PORT_ATTR_ADMIN_STATE = 2,      /* bool CS, default false            */
    PAI_PON_PORT_ATTR_OPER_STATUS = 3,      /* u32 pai_oper_status_t RO          */
    PAI_PON_PORT_ATTR_AUTH_MODE = 4,        /* u32 pai_auth_mode_t CS            */
    PAI_PON_PORT_ATTR_ENCRYPTION = 5,       /* bool CS: run key exchange         */
    PAI_PON_PORT_ATTR_KEY_ROTATE_SEC = 6,   /* u32 CS, 0 = never                 */
    PAI_PON_PORT_ATTR_KEEPALIVE_MS = 7,     /* u32 CS: ONU liveness probe period */
    PAI_PON_PORT_ATTR_LOS_THRESHOLD = 8,    /* u32 CS: missed probes before LOS  */
    PAI_PON_PORT_ATTR_ONU_COUNT = 9,        /* u32 RO                            */
    PAI_PON_PORT_ATTR_MIN_ONU_ID = 10,      /* u16 RO                            */
    PAI_PON_PORT_ATTR_MAX_ONU_ID = 11,      /* u16 RO                            */
    PAI_PON_PORT_ATTR_MIN_ALLOC_ID = 12,    /* u16 RO                            */
    PAI_PON_PORT_ATTR_MAX_ALLOC_ID = 13,    /* u16 RO                            */
    PAI_PON_PORT_ATTR_MIN_GEM_ID = 14,      /* u16 RO                            */
    PAI_PON_PORT_ATTR_MAX_GEM_ID = 15,      /* u16 RO                            */
    /* u32 CS: signal fail at upstream BER >= 10^-value, 3..8, default 5 (0.3) */
    PAI_PON_PORT_ATTR_SF_THRESHOLD = 16,
    /* u32 CS: signal degrade at BER >= 10^-value, 4..10, default 9, greater
     * than SF_THRESHOLD (0.3) */
    PAI_PON_PORT_ATTR_SD_THRESHOLD = 17,
    /* oid CO: NG-PON2 channel group this channel termination belongs to (0.3) */
    PAI_PON_PORT_ATTR_CHANNEL_GROUP = 18,
    /* u32 CO: TWDM channel ID 0..15 (G.989.3), unique in the channel group;
     * mandatory with CHANNEL_GROUP (0.3) */
    PAI_PON_PORT_ATTR_CHANNEL_ID = 19,
    PAI_PON_PORT_ATTR_CUSTOM_RANGE_START = PAI_ATTR_CUSTOM_RANGE_START
} pai_pon_port_attr_t;

typedef enum pai_onu_attr_t {
    PAI_ONU_ATTR_PON_PORT = 0,        /* oid RO (parent)                       */
    PAI_ONU_ATTR_SERIAL_NUMBER = 1,   /* sn MC CO                              */
    PAI_ONU_ATTR_ONU_ID = 2,          /* u16 MC CO                             */
    PAI_ONU_ATTR_PASSWORD = 3,        /* chardata CS (registration ID)         */
    PAI_ONU_ATTR_ADMIN_STATE = 4,     /* bool CS: true = activate              */
    PAI_ONU_ATTR_STATE = 5,           /* u32 pai_onu_state_t RO                */
    PAI_ONU_ATTR_EQD = 6,             /* u32 RO: equalization delay (bits)     */
    PAI_ONU_ATTR_OMCC_GEM_ID = 7,     /* u16 RO: OMCI channel port-ID          */
    PAI_ONU_ATTR_POWER_MW = 8,        /* u32 RO: last power report             */
    PAI_ONU_ATTR_LAST_FAIL = 9,       /* u32 pai_activation_fail_t RO          */
    /* oid CS: channel termination of the ONU's channel group it should work
     * on; 0 = wherever it activates. Setting it on an operational ONU tunes
     * the ONU there (0.3) */
    PAI_ONU_ATTR_CHANNEL_TERMINATION = 10,
    /* oid RO: the channel termination (PON port) the ONU is on (0.3) */
    PAI_ONU_ATTR_ACTIVE_CHANNEL_TERMINATION = 11,
    /* bool CS: true = denied upstream access (Disable_Serial_Number); the ONU
     * stops in O7 until set false (0.6) */
    PAI_ONU_ATTR_DISABLED = 12,
    PAI_ONU_ATTR_CUSTOM_RANGE_START = PAI_ATTR_CUSTOM_RANGE_START
} pai_onu_attr_t;

typedef enum pai_tcont_attr_t {
    PAI_TCONT_ATTR_ONU = 0,           /* oid RO (parent)                       */
    PAI_TCONT_ATTR_ALLOC_ID = 1,      /* u16 MC CO                             */
    PAI_TCONT_ATTR_DBA_PROFILE = 2,   /* oid CS                                */
    PAI_TCONT_ATTR_STATE = 3,         /* u32 pai_tcont_state_t RO              */
    PAI_TCONT_ATTR_CUSTOM_RANGE_START = PAI_ATTR_CUSTOM_RANGE_START
} pai_tcont_attr_t;

/* A GEM port's parent is a T-CONT, or (0.5, optional) a PON port: a
 * multicast GEM port, downstream only, sent once to every ONU of the port.
 * Which ONUs pass it on to a UNI is set up through OMCI. */
typedef enum pai_gem_port_attr_t {
    PAI_GEM_PORT_ATTR_TCONT = 0,      /* oid RO (parent; null if multicast)    */
    PAI_GEM_PORT_ATTR_GEM_ID = 1,     /* u16 MC CO                             */
    PAI_GEM_PORT_ATTR_DIRECTION = 2,  /* u32 pai_gem_direction_t CO            */
    PAI_GEM_PORT_ATTR_ENCRYPTED = 3,  /* bool CS                               */
    /* u64 CS: sai_object_id_t of the SAI bridge port standing for this GEM
     * port, 0 = none. Opaque to the driver; unique per OLT.            (0.2) */
    PAI_GEM_PORT_ATTR_SAI_BRIDGE_PORT = 4,
    /* u16 CS: VID of a tag the PON MAC pushes as the outermost tag on every
     * upstream frame of this GEM port towards the switch, and expects and
     * removes downstream; identifies the GEM port to the switch when several
     * share a line VID (N:1). The switch then classifies the GEM port's
     * frames: those no flow of it matches pass unchanged, and its downstream
     * flows need only be unique on the GEM port. 0 = none, else 1..4094,
     * unique per PON port. Optional (query_attr_capability).          (0.4) */
    PAI_GEM_PORT_ATTR_INTERNAL_TAG = 5,
    PAI_GEM_PORT_ATTR_CUSTOM_RANGE_START = PAI_ATTR_CUSTOM_RANGE_START
} pai_gem_port_attr_t;

typedef enum pai_dba_profile_attr_t {
    PAI_DBA_PROFILE_ATTR_FIXED_BPS = 0,    /* u64 CS                           */
    PAI_DBA_PROFILE_ATTR_ASSURED_BPS = 1,  /* u64 CS                           */
    PAI_DBA_PROFILE_ATTR_MAX_BPS = 2,      /* u64 MC CS                        */
    PAI_DBA_PROFILE_ATTR_ADDITIONAL = 3,   /* u32 pai_dba_additional_t CS      */
    PAI_DBA_PROFILE_ATTR_CUSTOM_RANGE_START = PAI_ATTR_CUSTOM_RANGE_START
} pai_dba_profile_attr_t;

typedef enum pai_transceiver_attr_t {
    PAI_TRANSCEIVER_ATTR_PON_PORT = 0,      /* oid MC CO                       */
    PAI_TRANSCEIVER_ATTR_TEMPERATURE = 1,   /* s32 RO, 1/256 degC              */
    PAI_TRANSCEIVER_ATTR_VOLTAGE = 2,       /* u32 RO, 100 uV                  */
    PAI_TRANSCEIVER_ATTR_TX_BIAS = 3,       /* u32 RO, 2 uA                    */
    PAI_TRANSCEIVER_ATTR_TX_POWER = 4,      /* s32 RO, 0.01 dBm                */
    PAI_TRANSCEIVER_ATTR_CUSTOM_RANGE_START = PAI_ATTR_CUSTOM_RANGE_START
} pai_transceiver_attr_t;

/*
 * Type-B protection (G.984.1 / G.987.1 / G.9807.1 clause on PON protection):
 * two PON ports reaching the same ODN through a 2:N splitter. ONUs are created
 * with the group as parent and stay registered across a switchover; the
 * driver re-ranges them on the newly active port. Switching criteria and
 * commands follow G.808.1 linear protection.
 */
typedef enum pai_protection_command_t {
    PAI_PROTECTION_COMMAND_CLEAR = 0,
    PAI_PROTECTION_COMMAND_LOCKOUT = 1,       /* stay on working             */
    PAI_PROTECTION_COMMAND_FORCED_SWITCH = 2, /* to protect, even under SF-W */
    PAI_PROTECTION_COMMAND_MANUAL_SWITCH = 3  /* to protect if it is healthy */
} pai_protection_command_t;

typedef enum pai_protection_switch_reason_t {
    PAI_PROTECTION_SWITCH_SIGNAL_FAIL = 0, /* active port lost all upstream */
    PAI_PROTECTION_SWITCH_WTR_EXPIRED = 1, /* revertive return to working   */
    PAI_PROTECTION_SWITCH_COMMAND = 2      /* lockout, forced or manual     */
} pai_protection_switch_reason_t;

typedef enum pai_protection_group_attr_t {
    PAI_PROTECTION_GROUP_ATTR_WORKING_PORT = 0, /* oid MC CO                    */
    PAI_PROTECTION_GROUP_ATTR_PROTECT_PORT = 1, /* oid MC CO                    */
    PAI_PROTECTION_GROUP_ATTR_REVERTIVE = 2,    /* bool CS, default true        */
    PAI_PROTECTION_GROUP_ATTR_WTR_SEC = 3,      /* u32 CS, default 300          */
    PAI_PROTECTION_GROUP_ATTR_HOLD_OFF_MS = 4,  /* u32 CS, default 0            */
    PAI_PROTECTION_GROUP_ATTR_ACTIVE_PORT = 5,  /* oid RO                       */
    PAI_PROTECTION_GROUP_ATTR_COMMAND = 6,      /* u32 pai_protection_command_t CS */
    PAI_PROTECTION_GROUP_ATTR_SWITCH_COUNT = 7, /* u32 RO                       */
    PAI_PROTECTION_GROUP_ATTR_CUSTOM_RANGE_START = PAI_ATTR_CUSTOM_RANGE_START
} pai_protection_group_attr_t;

/*
 * Channel group (0.3): the NG-PON2 TWDM channel terminations sharing one ODN
 * (G.989.1 channel group). Member PON ports name the group at creation. ONUs
 * created under the group can move between its channel terminations
 * (G.989.3 Tuning_Control) keeping ONU-ID, Alloc-IDs, GEM ports, flows and
 * object IDs, so ONU-IDs, Alloc-IDs and GEM port IDs are unique per group.
 */
typedef enum pai_channel_group_attr_t {
    PAI_CHANNEL_GROUP_ATTR_PORT_COUNT = 0, /* u32 RO: member PON ports      */
    PAI_CHANNEL_GROUP_ATTR_ONU_COUNT = 1,  /* u32 RO                        */
    PAI_CHANNEL_GROUP_ATTR_CUSTOM_RANGE_START = PAI_ATTR_CUSTOM_RANGE_START
} pai_channel_group_attr_t;

/*
 * Flow (0.2): an IEEE 802.1Q classifier and VLAN tag operation bound to one
 * GEM port, i.e. which frames of a subscriber travel on that GEM port and how
 * their outer tag is rewritten at the OLT. Everything beyond the PON (NNI,
 * bridging, S-tag stacking, ACLs, policers) is SAI's; see docs/sai-mapping.md.
 *
 * Classifiers are unique per (direction, priority) within their scope: the
 * ONU for upstream flows, the PON port for downstream flows.
 */
#define PAI_VLAN_ANY      0xFFFFu /* match: don't care                      */
#define PAI_VLAN_UNTAGGED 0xFFFEu /* match outer: frame carries no tag      */
#define PAI_PCP_ANY       0xFFu   /* match: don't care; action: PCP 0       */

typedef enum pai_flow_direction_t {
    PAI_FLOW_DIRECTION_UPSTREAM = 0,
    PAI_FLOW_DIRECTION_DOWNSTREAM = 1
} pai_flow_direction_t;

typedef enum pai_flow_vlan_action_t {
    PAI_FLOW_VLAN_ACTION_NONE = 0,      /* tags unchanged                    */
    PAI_FLOW_VLAN_ACTION_PUSH = 1,      /* add an outer tag (ACTION_VID/PCP)  */
    PAI_FLOW_VLAN_ACTION_POP = 2,       /* remove the outer tag               */
    PAI_FLOW_VLAN_ACTION_TRANSLATE = 3  /* rewrite the outer VID (and PCP)    */
} pai_flow_vlan_action_t;

typedef enum pai_flow_attr_t {
    PAI_FLOW_ATTR_GEM_PORT = 0,        /* oid RO (parent)                     */
    PAI_FLOW_ATTR_DIRECTION = 1,       /* u32 pai_flow_direction_t MC CO      */
    PAI_FLOW_ATTR_MATCH_OUTER_VID = 2, /* u16 CO, default PAI_VLAN_ANY        */
    PAI_FLOW_ATTR_MATCH_INNER_VID = 3, /* u16 CO, default PAI_VLAN_ANY        */
    PAI_FLOW_ATTR_MATCH_OUTER_PCP = 4, /* u8 CO, default PAI_PCP_ANY          */
    PAI_FLOW_ATTR_MATCH_ETHERTYPE = 5, /* u16 CO, 0 = any                     */
    PAI_FLOW_ATTR_VLAN_ACTION = 6,     /* u32 pai_flow_vlan_action_t CO       */
    PAI_FLOW_ATTR_ACTION_VID = 7,      /* u16 CO: required by PUSH/TRANSLATE  */
    PAI_FLOW_ATTR_ACTION_PCP = 8,      /* u8 CO, default PAI_PCP_ANY          */
    PAI_FLOW_ATTR_PRIORITY = 9,        /* u32 CO: higher matches first        */
    PAI_FLOW_ATTR_ADMIN_STATE = 10,    /* bool CS, default true               */
    PAI_FLOW_ATTR_CUSTOM_RANGE_START = PAI_ATTR_CUSTOM_RANGE_START
} pai_flow_attr_t;

/*
 * Trap (0.4): which frames arriving from ONUs are lifted to the host, as
 * PAI_NOTIFICATION_PACKET_RX. The parent sets the scope: the OLT (every PON
 * port), a PON port, an ONU or a GEM port; for a frame the trap with the most
 * specific scope matching it applies (GEM port, ONU, PON port, OLT). Frames
 * are matched as received on the GEM port, before any flow's tag operation.
 * The switch side of an OLT (uplink traps) is SAI's; see docs/adr/0005.
 *
 * (scope, protocol, outer VID and the custom match) is unique.
 */
typedef enum pai_trap_protocol_t {
    PAI_TRAP_PROTOCOL_EAPOL = 0,           /* EtherType 0x888E                  */
    PAI_TRAP_PROTOCOL_DHCPV4 = 1,          /* IPv4 UDP port 67 or 68            */
    PAI_TRAP_PROTOCOL_DHCPV6 = 2,          /* IPv6 UDP port 546 or 547          */
    PAI_TRAP_PROTOCOL_IGMP = 3,            /* IPv4 protocol 2                   */
    PAI_TRAP_PROTOCOL_MLD = 4,             /* ICMPv6 types 130, 131, 132, 143   */
    PAI_TRAP_PROTOCOL_PPPOE_DISCOVERY = 5, /* EtherType 0x8863                  */
    PAI_TRAP_PROTOCOL_ARP = 6,             /* EtherType 0x0806                  */
    PAI_TRAP_PROTOCOL_ND = 7,              /* ICMPv6 types 133 to 137           */
    PAI_TRAP_PROTOCOL_CFM = 8,             /* EtherType 0x8902                  */
    PAI_TRAP_PROTOCOL_CUSTOM = 64          /* MATCH_ETHERTYPE / _IP_PROTOCOL / _L4_PORT */
} pai_trap_protocol_t;

typedef enum pai_trap_action_t {
    PAI_TRAP_ACTION_TRAP = 0, /* to the host only                       */
    PAI_TRAP_ACTION_COPY = 1, /* to the host and on through the flows   */
    PAI_TRAP_ACTION_DROP = 2  /* discarded, e.g. a protocol a UNI may not use */
} pai_trap_action_t;

typedef enum pai_trap_attr_t {
    PAI_TRAP_ATTR_SCOPE = 0,            /* oid RO (parent)                     */
    PAI_TRAP_ATTR_PROTOCOL = 1,         /* u32 pai_trap_protocol_t MC CO       */
    PAI_TRAP_ATTR_MATCH_OUTER_VID = 2,  /* u16 CO, default PAI_VLAN_ANY        */
    /* CUSTOM only: u16 CO, EtherType after any VLAN tags, mandatory with
     * CUSTOM; u8 CO, IPv4 protocol / IPv6 next header, 0 = any; u16 CO, UDP
     * or TCP source or destination port, 0 = any (needs an IP protocol). */
    PAI_TRAP_ATTR_MATCH_ETHERTYPE = 3,
    PAI_TRAP_ATTR_MATCH_IP_PROTOCOL = 4,
    PAI_TRAP_ATTR_MATCH_L4_PORT = 5,
    PAI_TRAP_ATTR_ACTION = 6,           /* u32 pai_trap_action_t CS, default TRAP */
    PAI_TRAP_ATTR_RATE_PPS = 7,         /* u32 CS: frames per second to the host,
                                           0 = unlimited; beyond it they are dropped */
    PAI_TRAP_ATTR_ADMIN_STATE = 8,      /* bool CS, default true               */
    PAI_TRAP_ATTR_CUSTOM_RANGE_START = PAI_ATTR_CUSTOM_RANGE_START
} pai_trap_attr_t;

/* ------------------------------------------------------------------------ */
/* Statistics                                                               */
/* ------------------------------------------------------------------------ */

typedef uint32_t pai_stat_id_t;

typedef enum pai_pon_port_stat_t {
    PAI_PON_PORT_STAT_DS_PLOAM_TX = 0,
    PAI_PON_PORT_STAT_US_PLOAM_RX = 1,
    PAI_PON_PORT_STAT_SN_RX = 2,
    PAI_PON_PORT_STAT_OMCI_TX = 3,
    PAI_PON_PORT_STAT_OMCI_RX = 4,
    PAI_PON_PORT_STAT_DBA_CYCLES = 5,
    /* 0.3: sums of the ONU PHY counters below over every ONU on the port. */
    PAI_PON_PORT_STAT_US_BITS = 6,
    PAI_PON_PORT_STAT_US_FEC_CODEWORDS = 7,
    PAI_PON_PORT_STAT_US_FEC_CORRECTED_CODEWORDS = 8,
    PAI_PON_PORT_STAT_US_FEC_UNCORRECTABLE_CODEWORDS = 9,
    PAI_PON_PORT_STAT_US_BIP_ERRORS = 10,
    PAI_PON_PORT_STAT_US_HEC_ERRORS = 11
} pai_pon_port_stat_t;

typedef enum pai_onu_stat_t {
    PAI_ONU_STAT_ACTIVATIONS = 0,
    PAI_ONU_STAT_LOS_EVENTS = 1,
    PAI_ONU_STAT_OMCI_TX = 2,
    PAI_ONU_STAT_OMCI_RX = 3,
    PAI_ONU_STAT_PLOAM_RX = 4,
    PAI_ONU_STAT_KEY_ROTATIONS = 5,
    /* 0.3: upstream PHY counters for this ONU's bursts, measured at the OLT. */
    PAI_ONU_STAT_US_BITS = 6,                    /* bits received               */
    PAI_ONU_STAT_FEC_CODEWORDS = 7,              /* FEC codewords received      */
    PAI_ONU_STAT_FEC_CORRECTED_CODEWORDS = 8,
    PAI_ONU_STAT_FEC_UNCORRECTABLE_CODEWORDS = 9,
    PAI_ONU_STAT_FEC_CORRECTED_SYMBOLS = 10,     /* bits for LDPC (G.9804)      */
    PAI_ONU_STAT_BIP_ERRORS = 11,                /* BIP-8, G-PON only           */
    PAI_ONU_STAT_HEC_ERRORS = 12                 /* GEM / XGEM header errors    */
} pai_onu_stat_t;

typedef enum pai_tcont_stat_t {
    PAI_TCONT_STAT_GRANTED_BYTES = 0,
    PAI_TCONT_STAT_REPORTED_BYTES = 1
} pai_tcont_stat_t;

/* 0.3; G.988 GEM port network CTP PM, seen from the OLT. */
typedef enum pai_gem_port_stat_t {
    PAI_GEM_PORT_STAT_US_FRAMES = 0,  /* GEM frames received              */
    PAI_GEM_PORT_STAT_US_BYTES = 1,   /* payload bytes received           */
    PAI_GEM_PORT_STAT_DS_FRAMES = 2,  /* GEM frames transmitted           */
    PAI_GEM_PORT_STAT_DS_BYTES = 3,   /* payload bytes transmitted        */
    PAI_GEM_PORT_STAT_KEY_ERRORS = 4  /* frames with an unknown key index */
} pai_gem_port_stat_t;

/* 0.4 */
typedef enum pai_trap_stat_t {
    PAI_TRAP_STAT_PACKETS = 0,    /* frames lifted to the host              */
    PAI_TRAP_STAT_RATE_DROPS = 1, /* frames matched but over RATE_PPS        */
    PAI_TRAP_STAT_DROPS = 2       /* frames discarded by ACTION DROP         */
} pai_trap_stat_t;

/* ------------------------------------------------------------------------ */
/* Capabilities                                                             */
/* ------------------------------------------------------------------------ */

typedef struct pai_attr_capability_t {
    bool create_implemented;
    bool set_implemented;
    bool get_implemented;
    bool has_range;
    uint64_t min_value;
    uint64_t max_value;
} pai_attr_capability_t;

/* ------------------------------------------------------------------------ */
/* Notifications                                                            */
/* ------------------------------------------------------------------------ */

typedef enum pai_notification_type_t {
    PAI_NOTIFICATION_ONU_DISCOVERED = 0,     /* SN seen with no matching ONU  */
    PAI_NOTIFICATION_ONU_STATE_CHANGE = 1,
    PAI_NOTIFICATION_ONU_ACTIVATION_FAILED = 2,
    PAI_NOTIFICATION_ONU_ALARM = 3,
    PAI_NOTIFICATION_OMCI_RX = 4,
    PAI_NOTIFICATION_KEY_ROTATED = 5,
    PAI_NOTIFICATION_PON_STATE_CHANGE = 6,
    PAI_NOTIFICATION_TCONT_STATE_CHANGE = 7,
    PAI_NOTIFICATION_PROTECTION_SWITCH = 8,  /* 0.2; pon_port = new active  */
    PAI_NOTIFICATION_ONU_TUNED = 9,          /* 0.3; pon_port = CT now used */
    PAI_NOTIFICATION_PACKET_RX = 10          /* 0.4; object = GEM port      */
} pai_notification_type_t;

typedef struct pai_notification_t {
    pai_notification_type_t type;
    pai_object_id_t pon_port; /* always set                                */
    pai_object_id_t object;   /* ONU / T-CONT / protection group, NULL for
                                 PON-level events. ONUs under a protection
                                 group report the working port.           */
    union {
        struct {
            pai_serial_number_t sn;
            uint8_t us_line_rate;
        } onu_discovered;
        struct {
            pai_onu_state_t from;
            pai_onu_state_t to;
        } onu_state;
        struct {
            pai_activation_fail_t reason;
        } activation_failed;
        struct {
            pai_onu_alarm_t alarm;
            bool raised;
        } onu_alarm;
        struct {
            const uint8_t *data; /* valid only for the duration of the callback */
            uint32_t length;
        } omci_rx;
        struct {
            uint8_t key_index;
        } key_rotated;
        struct {
            pai_oper_status_t status;
        } pon_state;
        struct {
            pai_tcont_state_t state;
        } tcont_state;
        struct {
            pai_object_id_t from; /* previously active port */
            pai_protection_switch_reason_t reason;
        } protection_switch;
        struct {
            pai_object_id_t from; /* channel termination before tuning */
            bool success;         /* false: rolled back to `from`       */
        } onu_tuned;
        struct {
            const uint8_t *data;  /* the frame as received on the GEM port, from
                                     the destination MAC address to the end of
                                     the payload; valid only for the duration
                                     of the callback */
            uint32_t length;
            pai_object_id_t onu;
            pai_object_id_t trap; /* the trap that lifted it */
        } packet_rx;
        /* Fixes the union's size so new notification payloads fit without
         * changing sizeof(pai_notification_t). */
        uint8_t reserved[64];
    } data;
} pai_notification_t;

/*
 * Notification callback. Drivers may call it from any thread, but never
 * concurrently with itself for the same driver instance, and never while
 * holding a lock that an API entry point also takes.
 */
typedef void (*pai_notification_fn)(void *user_data, const pai_notification_t *n);

/* ------------------------------------------------------------------------ */
/* Driver API                                                               */
/* ------------------------------------------------------------------------ */

typedef struct pai_kv_t {
    const char *key;
    const char *value;
} pai_kv_t;

/*
 * Configuration keys with a meaning defined by PAI (all others are
 * driver-specific).
 *
 * Warm restart (0.2): a driver stopped with shutdown_warm() saves its object
 * table and leaves the PON running. The next initialize() with
 * PAI_CONFIG_WARM_BOOT = "1" restores it: object IDs are unchanged and active
 * ONUs stay in O5. Until reconcile_end() (or the reconcile window expiring)
 * every restored object is unconfirmed; create_object() with attributes that
 * identify an unconfirmed object returns that object's ID instead of creating
 * a new one, applying any differing create-and-set attributes. Objects still
 * unconfirmed when reconciliation ends are removed. If no saved state exists
 * the driver starts cold and reports PAI_OLT_ATTR_WARM_BOOT = false.
 */
#define PAI_CONFIG_WARM_BOOT "pai.warm_boot"                   /* "1" = restore    */
#define PAI_CONFIG_STATE_PATH "pai.state_path"                 /* saved-state file */
#define PAI_CONFIG_RECONCILE_WINDOW_MS "pai.reconcile_window_ms" /* 0 = explicit end only */

typedef struct pai_drv_init_t {
    uint32_t api_version;     /* PAI_API_VERSION the core was built with */
    uint32_t config_count;
    const pai_kv_t *config;   /* driver-specific key/value pairs         */
    pai_notification_fn notify;
    void *notify_user_data;
} pai_drv_init_t;

typedef struct pai_drv_ctx_t pai_drv_ctx_t; /* opaque per-instance state */

typedef struct pai_drv_api_t {
    uint32_t api_version;     /* PAI_API_VERSION the driver was built with */
    const char *name;

    pai_status_t (*initialize)(const pai_drv_init_t *init, pai_drv_ctx_t **ctx,
                               pai_object_id_t *olt);
    void (*shutdown)(pai_drv_ctx_t *ctx);

    pai_status_t (*create_object)(pai_drv_ctx_t *ctx, pai_object_type_t type,
                                  pai_object_id_t parent, uint32_t attr_count,
                                  const pai_attribute_t *attrs, pai_object_id_t *oid);
    pai_status_t (*remove_object)(pai_drv_ctx_t *ctx, pai_object_id_t oid);
    pai_status_t (*set_attribute)(pai_drv_ctx_t *ctx, pai_object_id_t oid,
                                  const pai_attribute_t *attr);
    /* For u8list values the caller provides the buffer; on overflow the driver
     * sets count to the required size and returns PAI_STATUS_BUFFER_OVERFLOW. */
    pai_status_t (*get_attribute)(pai_drv_ctx_t *ctx, pai_object_id_t oid,
                                  uint32_t attr_count, pai_attribute_t *attrs);
    pai_status_t (*get_stats)(pai_drv_ctx_t *ctx, pai_object_id_t oid, uint32_t count,
                              const pai_stat_id_t *ids, uint64_t *counters);
    pai_object_type_t (*object_type_query)(pai_drv_ctx_t *ctx, pai_object_id_t oid);

    pai_status_t (*query_object_support)(pai_drv_ctx_t *ctx, pai_object_type_t type,
                                         bool *supported);
    pai_status_t (*query_attr_capability)(pai_drv_ctx_t *ctx, pai_object_type_t type,
                                          pai_attr_id_t attr, pai_attr_capability_t *cap);

    /* Raw OMCI towards one ONU, in the format reported by PAI_OLT_ATTR_OMCI_FORMAT. */
    pai_status_t (*omci_send)(pai_drv_ctx_t *ctx, pai_object_id_t onu,
                              const uint8_t *data, uint32_t length);

    /* Optional (may be NULL): create many objects of one type in one call.
     * statuses[i]/oids[i] report per-object results. */
    pai_status_t (*create_objects_bulk)(pai_drv_ctx_t *ctx, pai_object_type_t type,
                                        pai_object_id_t parent, uint32_t object_count,
                                        const uint32_t *attr_counts,
                                        const pai_attribute_t *const *attr_lists,
                                        pai_status_t *statuses, pai_object_id_t *oids);

    /* ---- 0.2 (PAI_API_MINOR_WARM_RESTART); optional, may be NULL ---- */

    /* Save state and release `ctx` without disturbing ONUs. On failure the
     * context stays valid and the caller may fall back to shutdown(). */
    pai_status_t (*shutdown_warm)(pai_drv_ctx_t *ctx);
    /* Close the reconcile window; `removed` (may be NULL) receives the number
     * of unconfirmed objects that were deleted. */
    pai_status_t (*reconcile_end)(pai_drv_ctx_t *ctx, uint32_t *removed);

    /* ---- 0.4 (PAI_API_MINOR_HOST_PATH); optional, may be NULL ---- */

    /* Transmit one frame downstream on a GEM port, from the destination MAC
     * address to the end of the payload, tagged as it should appear on the
     * PON (no flow's tag operation is applied). */
    pai_status_t (*packet_send)(pai_drv_ctx_t *ctx, pai_object_id_t gem_port,
                                const uint8_t *data, uint32_t length);
} pai_drv_api_t;

typedef const pai_drv_api_t *(*pai_drv_get_api_fn)(void);

#ifdef __cplusplus
}
#endif

#endif /* PAI_DRV_H_ */
