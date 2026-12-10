// The SAI PON API library over vpai's loopback, used as a SAI application
// would: through sai_api_query() and the method tables only.
//
// SPDX-License-Identifier: Apache-2.0
extern "C" {
#include <sai.h>
#include <saiextensions.h>
}

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace {

std::map<std::string, std::string> g_profile;

const char* profile_get_value(sai_switch_profile_id_t, const char* key) {
    auto it = g_profile.find(key);
    return it == g_profile.end() ? nullptr : it->second.c_str();
}
int profile_get_next_value(sai_switch_profile_id_t, const char**, const char**) { return -1; }
const sai_service_method_table_t kServices = {profile_get_value, profile_get_next_value};

struct Seen {
    sai_object_type_t type;
    sai_common_api_t op;
    sai_object_id_t oid;
    std::map<sai_attr_id_t, sai_attribute_value_t> values;
};

std::mutex g_mu;
std::condition_variable g_cv;
std::vector<Seen> g_seen;

void on_pon_state(uint32_t count, const sai_pon_state_change_event_data_t* data) {
    std::lock_guard lk(g_mu);
    for (uint32_t i = 0; i < count; ++i) {
        Seen s{data[i].object_type, data[i].op_type, data[i].object_id, {}};
        for (uint32_t k = 0; k < data[i].attr_count; ++k) s.values[data[i].attr_list[k].id] = data[i].attr_list[k].value;
        g_seen.push_back(s);
    }
    g_cv.notify_all();
}

bool wait_seen(const std::function<bool(const Seen&)>& match, int timeout_ms = 15000) {
    std::unique_lock lk(g_mu);
    return g_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
        for (const auto& s : g_seen)
            if (match(s)) return true;
        return false;
    });
}

sai_attribute_t text(sai_attr_id_t id, const char* s) {
    sai_attribute_t a{};
    a.id = id;
    a.value.s8list.count = static_cast<uint32_t>(std::strlen(s));
    a.value.s8list.list = reinterpret_cast<int8_t*>(const_cast<char*>(s));
    return a;
}
sai_attribute_t u16(sai_attr_id_t id, uint16_t v) {
    sai_attribute_t a{};
    a.id = id;
    a.value.u16 = v;
    return a;
}
sai_attribute_t u32(sai_attr_id_t id, uint32_t v) {
    sai_attribute_t a{};
    a.id = id;
    a.value.u32 = v;
    return a;
}
sai_attribute_t s32(sai_attr_id_t id, int32_t v) {
    sai_attribute_t a{};
    a.id = id;
    a.value.s32 = v;
    return a;
}
sai_attribute_t flag(sai_attr_id_t id, bool v) {
    sai_attribute_t a{};
    a.id = id;
    a.value.booldata = v;
    return a;
}

constexpr sai_status_t at(sai_status_t base, int i) { return base + SAI_STATUS_CODE(i); }

class SaiPon : public ::testing::Test {
protected:
    void SetUp() override {
        g_profile = {{"PAI_DRIVER", "vpai"},
                     {"PAI_CONFIG", "transport=loopback,loopback.onus=2,loopback.sn_interval_ms=50"}};
        {
            std::lock_guard lk(g_mu);
            g_seen.clear();
        }
        ASSERT_EQ(sai_api_initialize(0, &kServices), SAI_STATUS_SUCCESS);
        ASSERT_EQ(sai_api_query(SAI_API_SWITCH, reinterpret_cast<void**>(&sw_api)), SAI_STATUS_SUCCESS);
        ASSERT_EQ(sai_api_query(static_cast<sai_api_t>(SAI_API_PON), reinterpret_cast<void**>(&pon)),
                  SAI_STATUS_SUCCESS);
        sai_attribute_t a[2] = {flag(SAI_SWITCH_ATTR_INIT_SWITCH, true), {}};
        a[1].id = SAI_SWITCH_ATTR_PON_STATE_CHANGE_NOTIFY;
        a[1].value.ptr = reinterpret_cast<sai_pointer_t>(on_pon_state);
        ASSERT_EQ(sw_api->create_switch(&sw, 2, a), SAI_STATUS_SUCCESS);
    }
    void TearDown() override {
        EXPECT_EQ(sw_api->remove_switch(sw), SAI_STATUS_SUCCESS);
        EXPECT_EQ(sai_api_uninitialize(), SAI_STATUS_SUCCESS);
    }

    sai_object_id_t intf(const char* name, const char* port, bool enable = true) {
        sai_attribute_t a[3] = {text(SAI_PON_OLT_INTF_ATTR_OLT_INTF_NAME, name),
                                text(SAI_PON_OLT_INTF_ATTR_PORT_ID, port),
                                flag(SAI_PON_OLT_INTF_ATTR_PON_ENABLE, enable)};
        sai_object_id_t oid = SAI_NULL_OBJECT_ID;
        EXPECT_EQ(pon->create_pon_olt_intf(&oid, sw, 3, a), SAI_STATUS_SUCCESS);
        return oid;
    }
    sai_object_id_t onu(const char* name, const char* sn, uint16_t onu_id) {
        sai_attribute_t a[3] = {text(SAI_PON_OLT_INTF_ONU_ATTR_OLT_INTF_NAME, name),
                                text(SAI_PON_OLT_INTF_ONU_ATTR_ONU_SERIAL_NUMBER, sn),
                                u16(SAI_PON_OLT_INTF_ONU_ATTR_ONU_ID, onu_id)};
        sai_object_id_t oid = SAI_NULL_OBJECT_ID;
        EXPECT_EQ(pon->create_pon_olt_intf_onu(&oid, sw, 3, a), SAI_STATUS_SUCCESS);
        return oid;
    }
    // The one state object of `type` there is.
    sai_object_id_t only(sai_object_type_t type) {
        sai_object_key_t key{};
        uint32_t n = 1;
        EXPECT_EQ(sai_get_object_key(sw, type, &n, &key), SAI_STATUS_SUCCESS);
        EXPECT_EQ(n, 1u);
        return key.key.object_id;
    }

    sai_switch_api_t* sw_api = nullptr;
    sai_pon_api_t* pon = nullptr;
    sai_object_id_t sw = SAI_NULL_OBJECT_ID;
};

TEST_F(SaiPon, EveryEntryExistsAndTheRestIsNotImplemented) {
    void* entries[sizeof(sai_pon_api_t) / sizeof(void*)];
    std::memcpy(entries, pon, sizeof entries);
    for (std::size_t i = 0; i < std::size(entries); ++i) EXPECT_NE(entries[i], nullptr) << "member " << i;

    sai_object_id_t oid = SAI_NULL_OBJECT_ID;
    EXPECT_EQ(pon->create_pon_olt_protection_group(&oid, sw, 0, nullptr), SAI_STATUS_NOT_IMPLEMENTED);
    EXPECT_EQ(pon->create_pon_sla_profile(&oid, sw, 0, nullptr), SAI_STATUS_NOT_IMPLEMENTED);
    sai_attribute_t a{};
    EXPECT_EQ(pon->get_pon_onu_state_attribute(oid, 1, &a), SAI_STATUS_NOT_IMPLEMENTED);
    EXPECT_EQ(pon->execute_pon_action(sw, static_cast<sai_pon_action_type_t>(0), 0, nullptr),
              SAI_STATUS_NOT_IMPLEMENTED);
}

TEST_F(SaiPon, AnOnuReachesOperationWithItsTcontAndGemPort) {
    const auto port = intf("pon-0", "0");
    const auto o = onu("pon-0", "LOOP00000001", 1);

    // The operational state object follows the ONU to O5.
    const auto oper = only(static_cast<sai_object_type_t>(SAI_OBJECT_TYPE_PON_OLT_INTF_ONU_OPERATIONAL_STATE));
    ASSERT_TRUE(wait_seen([&](const Seen& s) {
        auto it = s.values.find(SAI_PON_OLT_INTF_ONU_OPERATIONAL_STATE_ATTR_OPERATIONAL_STATE);
        return s.oid == oper && s.op == SAI_COMMON_API_SET && it != s.values.end() && it->second.s32 == 5;
    }));
    sai_attribute_t st = s32(SAI_PON_OLT_INTF_ONU_OPERATIONAL_STATE_ATTR_OPERATIONAL_STATE, 0);
    ASSERT_EQ(pon->get_pon_olt_intf_onu_operational_state_attribute(oper, 1, &st), SAI_STATUS_SUCCESS);
    EXPECT_EQ(st.value.s32, 5);
    char buf[16] = {};
    sai_attribute_t id = text(SAI_PON_OLT_INTF_ONU_OPERATIONAL_STATE_ATTR_ID, "");
    id.value.s8list.list = reinterpret_cast<int8_t*>(buf);
    id.value.s8list.count = 4;
    EXPECT_EQ(pon->get_pon_olt_intf_onu_operational_state_attribute(oper, 1, &id), SAI_STATUS_BUFFER_OVERFLOW);
    EXPECT_EQ(id.value.s8list.count, 12u);
    ASSERT_EQ(pon->get_pon_olt_intf_onu_operational_state_attribute(oper, 1, &id), SAI_STATUS_SUCCESS);
    EXPECT_EQ(std::string(buf, id.value.s8list.count), "LOOP00000001");

    sai_attribute_t los = flag(SAI_PON_OLT_INTF_STATE_ATTR_LOSS_OF_SIGNAL, true);
    sai_attribute_t enabled = flag(SAI_PON_OLT_INTF_STATE_ATTR_PON_ENABLE, false);
    const auto port_state = only(static_cast<sai_object_type_t>(SAI_OBJECT_TYPE_PON_OLT_INTF_STATE));
    ASSERT_EQ(pon->get_pon_olt_intf_state_attribute(port_state, 1, &los), SAI_STATUS_SUCCESS);
    ASSERT_EQ(pon->get_pon_olt_intf_state_attribute(port_state, 1, &enabled), SAI_STATUS_SUCCESS);
    EXPECT_FALSE(los.value.booldata);
    EXPECT_TRUE(enabled.value.booldata);
    sai_attribute_t reach = s32(SAI_PON_OLT_INTF_STATE_ATTR_FIBER_REACH, 0);
    EXPECT_EQ(pon->get_pon_olt_intf_state_attribute(port_state, 1, &reach),
              at(SAI_STATUS_ATTR_NOT_IMPLEMENTED_0, 0));

    // A service: T-CONT 1024 and GEM port 1024 on it.
    sai_attribute_t t[4] = {text(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_OLT_INTF_NAME, "pon-0"),
                            text(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ONU_SERIAL_NUMBER, "LOOP00000001"),
                            u32(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_OLT_SERVICE_ID, 7),
                            u16(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ALLOC_ID, 1024)};
    sai_object_id_t tcont = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(pon->create_pon_olt_intf_onu_service_tcont(&tcont, sw, 4, t), SAI_STATUS_SUCCESS);
    sai_attribute_t g[5] = {text(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_OLT_INTF_NAME, "pon-0"),
                            text(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_ONU_SERIAL_NUMBER, "LOOP00000001"),
                            u32(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_OLT_SERVICE_ID, 7),
                            u16(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_GEMPORT_ID, 1024),
                            u32(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_TCONT_REF, 1025)};
    sai_object_id_t gem = SAI_NULL_OBJECT_ID;
    EXPECT_EQ(pon->create_pon_olt_intf_onu_service_gemport(&gem, sw, 5, g), at(SAI_STATUS_INVALID_ATTR_VALUE_0, 4));
    g[4].value.u32 = 1024;
    ASSERT_EQ(pon->create_pon_olt_intf_onu_service_gemport(&gem, sw, 5, g), SAI_STATUS_SUCCESS);

    const auto tcont_state = only(static_cast<sai_object_type_t>(SAI_OBJECT_TYPE_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE));
    sai_attribute_t ts[2] = {u16(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE_ATTR_ALLOC_ID, 0),
                             u32(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE_ATTR_SERVICE_PORT_ID, 0)};
    ASSERT_EQ(pon->get_pon_olt_intf_onu_service_tcont_state_attribute(tcont_state, 2, ts), SAI_STATUS_SUCCESS);
    EXPECT_EQ(ts[0].value.u16, 1024);
    EXPECT_EQ(ts[1].value.u32, 7u);
    const auto gem_state = only(static_cast<sai_object_type_t>(SAI_OBJECT_TYPE_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE));
    sai_attribute_t gs[2] = {u16(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_GEMPORT_ID, 0),
                             u32(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_TCONT_REF, 0)};
    sai_object_id_t ids[1] = {gem_state};
    uint32_t counts[1] = {2};
    sai_attribute_t* lists[1] = {gs};
    sai_status_t statuses[1] = {};
    ASSERT_EQ(pon->get_pon_olt_intf_onu_service_gemport_states_attribute(1, ids, counts, lists,
                                                                         SAI_BULK_OP_ERROR_MODE_STOP_ON_ERROR, statuses),
              SAI_STATUS_SUCCESS);
    EXPECT_EQ(gs[0].value.u16, 1024);
    EXPECT_EQ(gs[1].value.u32, 1024u);

    // Encryption on the interface; broadcast encryption has no PAI form.
    sai_attribute_t e = s32(SAI_PON_OLT_INTF_ATTR_ENCRYPTION, SAI_PON_OLT_INTF_ENCRYPTION_BROADCAST);
    EXPECT_EQ(pon->set_pon_olt_intf_attribute(port, &e), at(SAI_STATUS_ATTR_NOT_SUPPORTED_0, 0));
    e.value.s32 = SAI_PON_OLT_INTF_ENCRYPTION_DOWNSTREAM;
    EXPECT_EQ(pon->set_pon_olt_intf_attribute(port, &e), SAI_STATUS_SUCCESS);
    sai_attribute_t se = s32(SAI_PON_OLT_INTF_STATE_ATTR_ENCRYPTION, 0);
    ASSERT_EQ(pon->get_pon_olt_intf_state_attribute(port_state, 1, &se), SAI_STATUS_SUCCESS);
    EXPECT_EQ(se.value.s32, SAI_PON_OLT_INTF_STATE_ENCRYPTION_DOWNSTREAM);

    // Disabling the ONU reads back on its state object.
    sai_attribute_t d = flag(SAI_PON_OLT_INTF_ONU_ATTR_DISABLE, true);
    ASSERT_EQ(pon->set_pon_olt_intf_onu_attribute(o, &d), SAI_STATUS_SUCCESS);
    const auto onu_state = only(static_cast<sai_object_type_t>(SAI_OBJECT_TYPE_PON_OLT_INTF_ONU_STATE));
    sai_attribute_t ds = flag(SAI_PON_OLT_INTF_ONU_STATE_ATTR_DISABLE, false);
    ASSERT_EQ(pon->get_pon_olt_intf_onu_state_attribute(onu_state, 1, &ds), SAI_STATUS_SUCCESS);
    EXPECT_TRUE(ds.value.booldata);
    sai_attribute_t onu_id = u16(SAI_PON_OLT_INTF_ONU_ATTR_ONU_ID, 2);
    EXPECT_EQ(pon->set_pon_olt_intf_onu_attribute(o, &onu_id), at(SAI_STATUS_INVALID_ATTR_VALUE_0, 0));

    // Removal goes from the leaves up.
    EXPECT_EQ(pon->remove_pon_olt_intf(port), SAI_STATUS_OBJECT_IN_USE);
    EXPECT_EQ(pon->remove_pon_olt_intf_onu(o), SAI_STATUS_OBJECT_IN_USE);
    EXPECT_EQ(pon->remove_pon_olt_intf_onu_service_tcont(tcont), SAI_STATUS_OBJECT_IN_USE);
    EXPECT_EQ(pon->remove_pon_olt_intf_onu_service_gemport(gem), SAI_STATUS_SUCCESS);
    EXPECT_EQ(pon->remove_pon_olt_intf_onu_service_tcont(tcont), SAI_STATUS_SUCCESS);
    EXPECT_EQ(pon->remove_pon_olt_intf_onu(o), SAI_STATUS_SUCCESS);
    EXPECT_EQ(pon->remove_pon_olt_intf(port), SAI_STATUS_SUCCESS);
    EXPECT_TRUE(wait_seen([&](const Seen& s) { return s.oid == oper && s.op == SAI_COMMON_API_REMOVE; }));
    EXPECT_EQ(sai_object_type_query(oper), SAI_OBJECT_TYPE_NULL);
    uint32_t n = 0;
    EXPECT_EQ(sai_get_object_count(sw, static_cast<sai_object_type_t>(SAI_OBJECT_TYPE_PON_OLT_INTF_STATE), &n),
              SAI_STATUS_SUCCESS);
    EXPECT_EQ(n, 0u);
}

TEST_F(SaiPon, AttributesAreCheckedBeforeAnythingIsCreated) {
    sai_object_id_t oid = SAI_NULL_OBJECT_ID;
    sai_attribute_t a[3] = {text(SAI_PON_OLT_INTF_ATTR_OLT_INTF_NAME, "pon-0"),
                            u32(SAI_PON_OLT_INTF_ATTR_GUARD_TIME, 64), text(SAI_PON_OLT_INTF_ATTR_PORT_ID, "0")};
    EXPECT_EQ(pon->create_pon_olt_intf(&oid, sw, 3, a), at(SAI_STATUS_ATTR_NOT_SUPPORTED_0, 1));
    EXPECT_EQ(pon->create_pon_olt_intf(&oid, sw, 1, a), SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING);
    a[1] = text(SAI_PON_OLT_INTF_ATTR_PORT_ID, "zero");
    EXPECT_EQ(pon->create_pon_olt_intf(&oid, sw, 2, a), at(SAI_STATUS_INVALID_ATTR_VALUE_0, 1));
    a[1].id = 0x7777;
    EXPECT_EQ(pon->create_pon_olt_intf(&oid, sw, 2, a), at(SAI_STATUS_UNKNOWN_ATTRIBUTE_0, 1));

    sai_attribute_t c = flag(SAI_PON_CONTROLLER_ATTR_ALLOW_UNPROVISIONED_ONUS, true);
    EXPECT_EQ(pon->create_pon_controller(&oid, sw, 1, &c), at(SAI_STATUS_ATTR_NOT_SUPPORTED_0, 0));
    sai_attribute_t name = text(SAI_PON_CONTROLLER_ATTR_CONTROLLER_NAME, "olt");
    ASSERT_EQ(pon->create_pon_controller(&oid, sw, 1, &name), SAI_STATUS_SUCCESS);
    EXPECT_EQ(pon->remove_pon_controller(oid), SAI_STATUS_SUCCESS);

    intf("pon-0", "0", false);
    sai_attribute_t o[2] = {text(SAI_PON_OLT_INTF_ONU_ATTR_OLT_INTF_NAME, "pon-1"),
                            text(SAI_PON_OLT_INTF_ONU_ATTR_ONU_SERIAL_NUMBER, "LOOP00000001")};
    EXPECT_EQ(pon->create_pon_olt_intf_onu(&oid, sw, 2, o), at(SAI_STATUS_INVALID_ATTR_VALUE_0, 0));
    o[0] = text(SAI_PON_OLT_INTF_ONU_ATTR_OLT_INTF_NAME, "pon-0");
    o[1] = text(SAI_PON_OLT_INTF_ONU_ATTR_ONU_SERIAL_NUMBER, "LOOP0000000G");
    EXPECT_EQ(pon->create_pon_olt_intf_onu(&oid, sw, 2, o), at(SAI_STATUS_INVALID_ATTR_VALUE_0, 1));
    sai_attribute_t again[2] = {text(SAI_PON_OLT_INTF_ATTR_OLT_INTF_NAME, "pon-0"),
                                text(SAI_PON_OLT_INTF_ATTR_PORT_ID, "1")};
    EXPECT_EQ(pon->create_pon_olt_intf(&oid, sw, 2, again), SAI_STATUS_ITEM_ALREADY_EXISTS);
}

}  // namespace
