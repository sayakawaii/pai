// Core behaviour against a minimal in-process driver.
#include <coroutine>
#include <expected>
#include <optional>
#include <string>
#include <variant>
#include <cstdint>
#include <chrono>
#include <cstring>
#include <map>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <pai/drv/pai_drv.h>

import pai;

using namespace std::chrono_literals;

namespace {

struct MockDriver {
    pai_notification_fn notify = nullptr;
    void* user = nullptr;
    pai_object_id_t next = 100;
    std::map<pai_object_id_t, pai_object_type_t> types;
    std::map<pai_object_id_t, std::map<pai_attr_id_t, pai_attribute_t>> attrs;
    int creates = 0;
};

MockDriver* g_mock = nullptr;

pai_status_t mock_init(const pai_drv_init_t* init, pai_drv_ctx_t** ctx, pai_object_id_t* olt) {
    g_mock->notify = init->notify;
    g_mock->user = init->notify_user_data;
    *ctx = reinterpret_cast<pai_drv_ctx_t*>(g_mock);
    *olt = 1;
    g_mock->types[1] = PAI_OBJECT_TYPE_OLT;
    pai_attribute_t fmt{};
    fmt.id = PAI_OLT_ATTR_OMCI_FORMAT;
    fmt.value.u32 = PAI_OMCI_FORMAT_JSON;
    g_mock->attrs[1][fmt.id] = fmt;
    return PAI_STATUS_SUCCESS;
}
void mock_shutdown(pai_drv_ctx_t*) {}
pai_status_t mock_create(pai_drv_ctx_t*, pai_object_type_t t, pai_object_id_t, uint32_t n, const pai_attribute_t* a,
                         pai_object_id_t* oid) {
    ++g_mock->creates;
    *oid = g_mock->next++;
    g_mock->types[*oid] = t;
    for (uint32_t i = 0; i < n; ++i) g_mock->attrs[*oid][a[i].id] = a[i];
    return PAI_STATUS_SUCCESS;
}
pai_status_t mock_remove(pai_drv_ctx_t*, pai_object_id_t oid) {
    return g_mock->types.erase(oid) ? PAI_STATUS_SUCCESS : PAI_STATUS_ITEM_NOT_FOUND;
}
pai_status_t mock_set(pai_drv_ctx_t*, pai_object_id_t oid, const pai_attribute_t* a) {
    if (!g_mock->types.contains(oid)) return PAI_STATUS_ITEM_NOT_FOUND;
    g_mock->attrs[oid][a->id] = *a;
    return PAI_STATUS_SUCCESS;
}
pai_status_t mock_get(pai_drv_ctx_t*, pai_object_id_t oid, uint32_t n, pai_attribute_t* a) {
    for (uint32_t i = 0; i < n; ++i) {
        auto it = g_mock->attrs[oid].find(a[i].id);
        if (it == g_mock->attrs[oid].end()) return PAI_STATUS_NOT_SUPPORTED;
        a[i] = it->second;
    }
    return PAI_STATUS_SUCCESS;
}
pai_status_t mock_stats(pai_drv_ctx_t*, pai_object_id_t, uint32_t n, const pai_stat_id_t*, uint64_t* c) {
    for (uint32_t i = 0; i < n; ++i) c[i] = i + 1;
    return PAI_STATUS_SUCCESS;
}
pai_object_type_t mock_type(pai_drv_ctx_t*, pai_object_id_t oid) {
    auto it = g_mock->types.find(oid);
    return it == g_mock->types.end() ? PAI_OBJECT_TYPE_NULL : it->second;
}
pai_status_t mock_support(pai_drv_ctx_t*, pai_object_type_t t, bool* s) {
    *s = t != PAI_OBJECT_TYPE_FLOW;
    return PAI_STATUS_SUCCESS;
}
pai_status_t mock_cap(pai_drv_ctx_t*, pai_object_type_t, pai_attr_id_t, pai_attr_capability_t* c) {
    *c = {};
    c->get_implemented = true;
    return PAI_STATUS_SUCCESS;
}
pai_status_t mock_omci(pai_drv_ctx_t*, pai_object_id_t, const uint8_t*, uint32_t) { return PAI_STATUS_SUCCESS; }

pai_drv_api_t make_api(uint32_t version = PAI_API_VERSION) {
    return pai_drv_api_t{version,     "mock",      mock_init,  mock_shutdown, mock_create, mock_remove,
                         mock_set,    mock_get,    mock_stats, mock_type,     mock_support, mock_cap,
                         mock_omci,   nullptr};
}

class ContextTest : public ::testing::Test {
protected:
    void SetUp() override {
        g_mock = &mock_;
        api_ = make_api();
        auto c = pai::Context::open(&api_);
        ASSERT_TRUE(c) << c.error().describe();
        ctx_ = std::move(*c);
    }
    void TearDown() override {
        ctx_.reset();
        g_mock = nullptr;
    }

    MockDriver mock_;
    pai_drv_api_t api_{};
    std::unique_ptr<pai::Context> ctx_;
};

TEST(ContextOpen, RejectsMajorVersionMismatch) {
    MockDriver m;
    g_mock = &m;
    auto api = make_api((PAI_API_VERSION_MAJOR + 1) << 16);
    auto c = pai::Context::open(&api);
    ASSERT_FALSE(c);
    EXPECT_EQ(c.error().status, pai::Status::VersionMismatch);
    g_mock = nullptr;
}

TEST(ContextOpen, ReportsMissingLibrary) {
    auto c = pai::Context::open("/nonexistent/libpai_drv_nothing.so");
    ASSERT_FALSE(c);
    EXPECT_EQ(c.error().status, pai::Status::ItemNotFound);
}

TEST_F(ContextTest, MandatoryAttributeMissing) {
    auto r = ctx_->create(pai::ObjectType::PonPort, ctx_->olt(), {{PAI_PON_PORT_ATTR_INDEX, std::uint32_t{0}}});
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().status, pai::Status::MandatoryAttrMissing);
    EXPECT_EQ(mock_.creates, 0);
}

TEST_F(ContextTest, ReadOnlyAndWrongKindRejected) {
    auto ro = ctx_->create(pai::ObjectType::PonPort, ctx_->olt(),
                           {{PAI_PON_PORT_ATTR_INDEX, std::uint32_t{0}},
                            {PAI_PON_PORT_ATTR_TECH, std::uint32_t{PAI_PON_TECH_XGSPON}},
                            {PAI_PON_PORT_ATTR_ONU_COUNT, std::uint32_t{3}}});
    ASSERT_FALSE(ro);
    EXPECT_EQ(ro.error().status, pai::Status::AttrNotSettable);

    auto kind = ctx_->create(pai::ObjectType::PonPort, ctx_->olt(),
                             {{PAI_PON_PORT_ATTR_INDEX, true}, {PAI_PON_PORT_ATTR_TECH, std::uint32_t{0}}});
    ASSERT_FALSE(kind);
    EXPECT_EQ(kind.error().status, pai::Status::InvalidAttrValue);

    auto unknown = ctx_->create(pai::ObjectType::PonPort, ctx_->olt(),
                                {{PAI_PON_PORT_ATTR_INDEX, std::uint32_t{0}},
                                 {PAI_PON_PORT_ATTR_TECH, std::uint32_t{0}},
                                 {0x7777, std::uint32_t{0}}});
    ASSERT_FALSE(unknown);
    EXPECT_EQ(unknown.error().status, pai::Status::InvalidAttribute);
    EXPECT_EQ(mock_.creates, 0);
}

TEST_F(ContextTest, CustomAttributesPassThrough) {
    auto r = ctx_->create(pai::ObjectType::PonPort, ctx_->olt(),
                          {{PAI_PON_PORT_ATTR_INDEX, std::uint32_t{0}},
                           {PAI_PON_PORT_ATTR_TECH, std::uint32_t{0}},
                           {pai::kCustomAttrStart + 5, std::uint32_t{9}}});
    ASSERT_TRUE(r) << r.error().describe();
    EXPECT_EQ(mock_.attrs[r->raw][pai::kCustomAttrStart + 5].value.u32, 9u);
}

TEST_F(ContextTest, TypedHandlesAndSetValidation) {
    auto pon = ctx_->create_pon_port({.index = 3, .tech = pai::Tech::XgsPon, .admin_up = true});
    ASSERT_TRUE(pon);
    EXPECT_EQ(*pon->index(), 3u);
    auto bad = pon->set(PAI_PON_PORT_ATTR_INDEX, std::uint32_t{4});
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().status, pai::Status::AttrNotSettable);
    EXPECT_TRUE(pon->set_admin_state(false));
    EXPECT_EQ(*ctx_->omci_format(), pai::OmciFormat::Json);
    EXPECT_FALSE(ctx_->supports(pai::ObjectType::Flow));
    EXPECT_EQ(ctx_->type_of(pon->id()), pai::ObjectType::PonPort);
}

TEST_F(ContextTest, NotificationsReachFilteredSubscriptions) {
    auto all = ctx_->subscribe();
    auto alarms = ctx_->subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuAlarmChanged)});
    auto body = [](MockDriver& m, pai::Subscription& all, pai::Subscription& alarms) -> pai::Task<int> {
        std::jthread drv([&m] {
            pai_notification_t n{};
            n.type = PAI_NOTIFICATION_ONU_STATE_CHANGE;
            n.pon_port = 10;
            n.object = 11;
            n.data.onu_state.from = PAI_ONU_STATE_O4;
            n.data.onu_state.to = PAI_ONU_STATE_O5;
            m.notify(m.user, &n);
            n.type = PAI_NOTIFICATION_ONU_ALARM;
            n.data.onu_alarm.alarm = PAI_ONU_ALARM_LOS;
            n.data.onu_alarm.raised = true;
            m.notify(m.user, &n);
        });
        auto first = co_await all.next(1s);
        auto alarm = co_await alarms.next(1s);
        auto none = co_await alarms.next(20ms);
        int score = 0;
        if (first && first->as<pai::OnuStateChanged>() && first->as<pai::OnuStateChanged>()->to == pai::OnuState::O5)
            ++score;
        if (alarm && alarm->as<pai::OnuAlarmChanged>() && alarm->as<pai::OnuAlarmChanged>()->raised) ++score;
        if (!none) ++score;
        co_return score;
    };
    EXPECT_EQ(ctx_->loop().block_on(body(mock_, all, alarms)), 3);
}

TEST_F(ContextTest, BulkFallsBackWithoutDriverSupport) {
    std::vector<pai::AttrList> lists(3);
    for (std::uint32_t i = 0; i < 3; ++i)
        lists[i] = {{PAI_PON_PORT_ATTR_INDEX, i}, {PAI_PON_PORT_ATTR_TECH, std::uint32_t{0}}};
    lists[1].pop_back();
    auto r = ctx_->create_bulk(pai::ObjectType::PonPort, ctx_->olt(), lists);
    ASSERT_EQ(r.size(), 3u);
    EXPECT_TRUE(r[0]);
    EXPECT_FALSE(r[1]);
    EXPECT_TRUE(r[2]);
}

}  // namespace
