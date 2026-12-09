// Pins the binary layout of the driver ABI (LP64). A failure here means a
// change would break drivers built against an earlier header; see
// docs/abi-policy.md for what may change and how.
#include <cstddef>

#include <gtest/gtest.h>

#include <pai/drv/pai_drv.h>

namespace {

constexpr std::size_t kPtr = sizeof(void*);

static_assert(sizeof(void*) == 8, "layout pinned for LP64 targets");

static_assert(sizeof(pai_object_id_t) == 8);
static_assert(sizeof(pai_status_t) == 4);
static_assert(sizeof(pai_object_type_t) == 4);
static_assert(sizeof(pai_attribute_value_t) == 64);
static_assert(sizeof(pai_attribute_t) == 72 && offsetof(pai_attribute_t, value) == 8);
static_assert(sizeof(pai_attr_capability_t) == 24);
static_assert(sizeof(pai_notification_t) == 88 && offsetof(pai_notification_t, data) == 24);
static_assert(sizeof(pai_drv_init_t) == 32);

// Function table: members are only ever appended.
static_assert(offsetof(pai_drv_api_t, api_version) == 0);
static_assert(offsetof(pai_drv_api_t, name) == 1 * kPtr);
static_assert(offsetof(pai_drv_api_t, initialize) == 2 * kPtr);
static_assert(offsetof(pai_drv_api_t, shutdown) == 3 * kPtr);
static_assert(offsetof(pai_drv_api_t, create_object) == 4 * kPtr);
static_assert(offsetof(pai_drv_api_t, remove_object) == 5 * kPtr);
static_assert(offsetof(pai_drv_api_t, set_attribute) == 6 * kPtr);
static_assert(offsetof(pai_drv_api_t, get_attribute) == 7 * kPtr);
static_assert(offsetof(pai_drv_api_t, get_stats) == 8 * kPtr);
static_assert(offsetof(pai_drv_api_t, object_type_query) == 9 * kPtr);
static_assert(offsetof(pai_drv_api_t, query_object_support) == 10 * kPtr);
static_assert(offsetof(pai_drv_api_t, query_attr_capability) == 11 * kPtr);
static_assert(offsetof(pai_drv_api_t, omci_send) == 12 * kPtr);
static_assert(offsetof(pai_drv_api_t, create_objects_bulk) == 13 * kPtr);
static_assert(offsetof(pai_drv_api_t, shutdown_warm) == 14 * kPtr);
static_assert(offsetof(pai_drv_api_t, reconcile_end) == 15 * kPtr);
static_assert(offsetof(pai_drv_api_t, packet_send) == 16 * kPtr);
static_assert(sizeof(pai_drv_api_t) == 17 * kPtr);

// Enumerator values are part of the ABI and are never renumbered.
static_assert(PAI_OBJECT_TYPE_FLOW == 8 && PAI_OBJECT_TYPE_PROTECTION_GROUP == 9);
static_assert(PAI_NOTIFICATION_PROTECTION_SWITCH == 8);
// 0.3
static_assert(PAI_OBJECT_TYPE_CHANNEL_GROUP == 10 && PAI_NOTIFICATION_ONU_TUNED == 9);
static_assert(PAI_ONU_ALARM_SD == 6 && PAI_ONU_ALARM_SF == 7);
static_assert(PAI_ONU_STAT_US_BITS == 6 && PAI_ONU_STAT_HEC_ERRORS == 12);
static_assert(PAI_PON_PORT_STAT_US_BITS == 6 && PAI_PON_PORT_STAT_US_HEC_ERRORS == 11);
static_assert(PAI_PON_PORT_ATTR_SF_THRESHOLD == 16 && PAI_PON_PORT_ATTR_CHANNEL_ID == 19);
static_assert(PAI_ONU_ATTR_CHANNEL_TERMINATION == 10 && PAI_ONU_ATTR_ACTIVE_CHANNEL_TERMINATION == 11);
static_assert(PAI_ONU_ATTR_DISABLED == 12);
// 0.4
static_assert(PAI_OBJECT_TYPE_TRAP == 11 && PAI_NOTIFICATION_PACKET_RX == 10);
static_assert(PAI_GEM_PORT_ATTR_INTERNAL_TAG == 5 && PAI_TRAP_ATTR_ADMIN_STATE == 8);
static_assert(PAI_TRAP_PROTOCOL_CUSTOM == 64 && PAI_TRAP_STAT_DROPS == 2);
static_assert(PAI_ATTR_CUSTOM_RANGE_START == 0x10000000u);
// 0.5
static_assert(PAI_OLT_ATTR_MULTICAST_GEM == 7 && PAI_API_MINOR_MULTICAST == 5);

TEST(AbiLayout, PinnedAtCompileTime) { SUCCEED(); }

}  // namespace
