// SAI's experimental PON API (SAI_API_PON, saiexperimentalpon.h) on PAI.
//
// The layering docs/sai-mapping.md describes, as a prototype: the PON API's
// OLT interfaces, ONUs, T-CONTs and GEM ports become PAI objects through the
// northbound C API, and their state objects are read back from PAI. Every
// other entry of the PON method table returns SAI_STATUS_NOT_IMPLEMENTED. Of
// SAI_API_SWITCH there are create, remove, set and get; creating the switch
// opens the PAI driver the switch profile names.
//
// SPDX-License-Identifier: Apache-2.0
extern "C" {
#include <sai.h>
#include <saiextensions.h>
}

#include <pai/pai.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

// sai_object_type_t, whose own range ends before the extensions.
using Type = uint32_t;

constexpr Type kSwitch = SAI_OBJECT_TYPE_SWITCH;
constexpr Type kController = SAI_OBJECT_TYPE_PON_CONTROLLER;
constexpr Type kIntf = SAI_OBJECT_TYPE_PON_OLT_INTF;
constexpr Type kOnu = SAI_OBJECT_TYPE_PON_OLT_INTF_ONU;
constexpr Type kTcont = SAI_OBJECT_TYPE_PON_OLT_INTF_ONU_SERVICE_TCONT;
constexpr Type kGem = SAI_OBJECT_TYPE_PON_OLT_INTF_ONU_SERVICE_GEMPORT;
constexpr Type kIntfState = SAI_OBJECT_TYPE_PON_OLT_INTF_STATE;
constexpr Type kOnuState = SAI_OBJECT_TYPE_PON_OLT_INTF_ONU_STATE;
constexpr Type kOnuOperState = SAI_OBJECT_TYPE_PON_OLT_INTF_ONU_OPERATIONAL_STATE;
constexpr Type kTcontState = SAI_OBJECT_TYPE_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE;
constexpr Type kGemState = SAI_OBJECT_TYPE_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE;

constexpr sai_status_t indexed(sai_status_t base, uint32_t i) {
    return base + SAI_STATUS_CODE(static_cast<sai_status_t>(i));
}

sai_status_t from_pai(pai_status_t s, uint32_t index) {
    switch (s) {
    case PAI_STATUS_SUCCESS: return SAI_STATUS_SUCCESS;
    case PAI_STATUS_NOT_SUPPORTED: return SAI_STATUS_NOT_SUPPORTED;
    case PAI_STATUS_NO_MEMORY: return SAI_STATUS_NO_MEMORY;
    case PAI_STATUS_INVALID_PARAMETER: return SAI_STATUS_INVALID_PARAMETER;
    case PAI_STATUS_INVALID_OBJECT_ID: return SAI_STATUS_INVALID_OBJECT_ID;
    case PAI_STATUS_INVALID_ATTR_VALUE: return indexed(SAI_STATUS_INVALID_ATTR_VALUE_0, index);
    case PAI_STATUS_MANDATORY_ATTR_MISSING: return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    case PAI_STATUS_ITEM_ALREADY_EXISTS: return SAI_STATUS_ITEM_ALREADY_EXISTS;
    case PAI_STATUS_ITEM_NOT_FOUND: return SAI_STATUS_ITEM_NOT_FOUND;
    case PAI_STATUS_OBJECT_IN_USE: return SAI_STATUS_OBJECT_IN_USE;
    case PAI_STATUS_TABLE_FULL: return SAI_STATUS_TABLE_FULL;
    case PAI_STATUS_BUFFER_OVERFLOW: return SAI_STATUS_BUFFER_OVERFLOW;
    case PAI_STATUS_UNINITIALIZED: return SAI_STATUS_UNINITIALIZED;
    default: return SAI_STATUS_FAILURE;
    }
}

// --- Attribute schemas ----------------------------------------------------

enum class Kind : uint8_t { Bool, U8, U16, U32, S32, Text };

struct Field {
    sai_attr_id_t id;
    Kind kind;
};

const std::vector<Field>* schema(Type t) {
    using K = Kind;
    static const std::map<Type, std::vector<Field>> s = {
        {kController,
         {{SAI_PON_CONTROLLER_ATTR_CONTROLLER_NAME, K::Text},
          {SAI_PON_CONTROLLER_ATTR_DEVICE_ID, K::Text},
          {SAI_PON_CONTROLLER_ATTR_ALLOW_UNPROVISIONED_ONUS, K::Bool},
          {SAI_PON_CONTROLLER_ATTR_OLT_TIMEOUT, K::U32},
          {SAI_PON_CONTROLLER_ATTR_STATISTICS_SAMPLE, K::U32},
          {SAI_PON_CONTROLLER_ATTR_LOGGING_CONTROLLER_CONSOLE, K::S32},
          {SAI_PON_CONTROLLER_ATTR_LOGGING_CONTROLLER_FILE, K::S32},
          {SAI_PON_CONTROLLER_ATTR_LOGGING_CONTROLLER_SYSLOG, K::S32},
          {SAI_PON_CONTROLLER_ATTR_LOGGING_CONTROLLER_DATABASE, K::S32},
          {SAI_PON_CONTROLLER_ATTR_LOGGING_OLT_CONSOLE, K::S32},
          {SAI_PON_CONTROLLER_ATTR_LOGGING_OLT_FILE, K::S32},
          {SAI_PON_CONTROLLER_ATTR_LOGGING_OLT_SYSLOG, K::S32},
          {SAI_PON_CONTROLLER_ATTR_OLT_MANAGEMENT_INTERFACE_NAME, K::Text},
          {SAI_PON_CONTROLLER_ATTR_UNPROVISIONED_AGE, K::U32}}},
        {kIntf,
         {{SAI_PON_OLT_INTF_ATTR_OLT_INTF_NAME, K::Text},
          {SAI_PON_OLT_INTF_ATTR_DEVICE_ID, K::Text},
          {SAI_PON_OLT_INTF_ATTR_PORT_ID, K::Text},
          {SAI_PON_OLT_INTF_ATTR_PON_ENABLE, K::Bool},
          {SAI_PON_OLT_INTF_ATTR_DISCOVERY_PERIOD, K::U32},
          {SAI_PON_OLT_INTF_ATTR_DOWNSTREAM_FEC, K::Bool},
          {SAI_PON_OLT_INTF_ATTR_ENCRYPTION, K::S32},
          {SAI_PON_OLT_INTF_ATTR_ENCRYPTION_KEY_TIME, K::U16},
          {SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MAXIMUM_HEC_RATIO, K::U8},
          {SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MINIMUM_HEC_SAMPLE, K::U16},
          {SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MAXIMUM_RATIO, K::U8},
          {SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MINIMUM_SAMPLE, K::U16},
          {SAI_PON_OLT_INTF_ATTR_GUARD_TIME, K::U32},
          {SAI_PON_OLT_INTF_ATTR_MAX_FRAME_SIZE, K::U32},
          {SAI_PON_OLT_INTF_ATTR_PON_ID, K::U32},
          {SAI_PON_OLT_INTF_ATTR_PON_TAG, K::Text},
          {SAI_PON_OLT_INTF_ATTR_AGING_TIME, K::U16},
          {SAI_PON_OLT_INTF_ATTR_PROTECTION_HOLD, K::Bool}}},
        {kOnu,
         {{SAI_PON_OLT_INTF_ONU_ATTR_OLT_INTF_NAME, K::Text},
          {SAI_PON_OLT_INTF_ONU_ATTR_ONU_SERIAL_NUMBER, K::Text},
          {SAI_PON_OLT_INTF_ONU_ATTR_ONU_ID, K::U16},
          {SAI_PON_OLT_INTF_ONU_ATTR_DISABLE, K::Bool}}},
        {kTcont,
         {{SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_OLT_INTF_NAME, K::Text},
          {SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ONU_SERIAL_NUMBER, K::Text},
          {SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_OLT_SERVICE_ID, K::U32},
          {SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ALLOC_ID, K::U16}}},
        {kGem,
         {{SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_OLT_INTF_NAME, K::Text},
          {SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_ONU_SERIAL_NUMBER, K::Text},
          {SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_OLT_SERVICE_ID, K::U32},
          {SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_GEMPORT_ID, K::U16},
          {SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_TCONT_REF, K::U32}}},
        {kIntfState,
         {{SAI_PON_OLT_INTF_STATE_ATTR_OLT_INTF_NAME, K::Text},
          {SAI_PON_OLT_INTF_STATE_ATTR_TIMESTAMP, K::Text},
          {SAI_PON_OLT_INTF_STATE_ATTR_PROTECTION_ROLE, K::S32},
          {SAI_PON_OLT_INTF_STATE_ATTR_FIBER_REACH, K::S32},
          {SAI_PON_OLT_INTF_STATE_ATTR_LASER_SHUTDOWN, K::Text},
          {SAI_PON_OLT_INTF_STATE_ATTR_LOSS_OF_SIGNAL, K::Bool},
          {SAI_PON_OLT_INTF_STATE_ATTR_PON_ENABLE, K::Bool},
          {SAI_PON_OLT_INTF_STATE_ATTR_DISCOVERY_PERIOD, K::U32},
          {SAI_PON_OLT_INTF_STATE_ATTR_DOWNSTREAM_FEC, K::Bool},
          {SAI_PON_OLT_INTF_STATE_ATTR_ENCRYPTION, K::S32},
          {SAI_PON_OLT_INTF_STATE_ATTR_ENCRYPTION_KEY_TIME, K::U16},
          {SAI_PON_OLT_INTF_STATE_ATTR_ERROR_DETECTION_MAXIMUM_HEC_RATIO, K::U8},
          {SAI_PON_OLT_INTF_STATE_ATTR_ERROR_DETECTION_MINIMUM_HEC_SAMPLE, K::U16},
          {SAI_PON_OLT_INTF_STATE_ATTR_ERROR_DETECTION_MAXIMUM_RATIO, K::U8},
          {SAI_PON_OLT_INTF_STATE_ATTR_ERROR_DETECTION_MINIMUM_SAMPLE, K::U16},
          {SAI_PON_OLT_INTF_STATE_ATTR_GUARD_TIME, K::U32},
          {SAI_PON_OLT_INTF_STATE_ATTR_MAC_ADDRESS, K::Text},
          {SAI_PON_OLT_INTF_STATE_ATTR_MAX_FRAME_SIZE, K::U32},
          {SAI_PON_OLT_INTF_STATE_ATTR_PON_ID, K::U32},
          {SAI_PON_OLT_INTF_STATE_ATTR_PON_TAG, K::Text},
          {SAI_PON_OLT_INTF_STATE_ATTR_PORT_ID, K::Text},
          {SAI_PON_OLT_INTF_STATE_ATTR_DEVICE_ID, K::Text},
          {SAI_PON_OLT_INTF_STATE_ATTR_AGING_TIME, K::U16}}},
        {kOnuState,
         {{SAI_PON_OLT_INTF_ONU_STATE_ATTR_OLT_INTF_NAME, K::Text},
          {SAI_PON_OLT_INTF_ONU_STATE_ATTR_ONU_SERIAL_NUMBER, K::Text},
          {SAI_PON_OLT_INTF_ONU_STATE_ATTR_ONU_ID, K::U16},
          {SAI_PON_OLT_INTF_ONU_STATE_ATTR_DISABLE, K::Bool}}},
        {kOnuOperState,
         {{SAI_PON_OLT_INTF_ONU_OPERATIONAL_STATE_ATTR_OLT_INTF_NAME, K::Text},
          {SAI_PON_OLT_INTF_ONU_OPERATIONAL_STATE_ATTR_ID, K::Text},
          {SAI_PON_OLT_INTF_ONU_OPERATIONAL_STATE_ATTR_OPERATIONAL_STATE, K::S32}}},
        {kTcontState,
         {{SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE_ATTR_OLT_INTF_NAME, K::Text},
          {SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE_ATTR_ONU_SERIAL_NUMBER, K::Text},
          {SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE_ATTR_SERVICE_PORT_ID, K::U32},
          {SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE_ATTR_ALLOC_ID, K::U16}}},
        {kGemState,
         {{SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_OLT_INTF_NAME, K::Text},
          {SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_ONU_SERIAL_NUMBER, K::Text},
          {SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_SERVICE_PORT_ID, K::U32},
          {SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_GEMPORT_ID, K::U16},
          {SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_TCONT_REF, K::U32}}},
    };
    auto it = s.find(t);
    return it == s.end() ? nullptr : &it->second;
}

std::optional<Kind> kind_of(Type t, sai_attr_id_t id) {
    if (const auto* fields = schema(t)) {
        for (const auto& f : *fields)
            if (f.id == id) return f.kind;
    }
    return std::nullopt;
}

// Every default of the core objects is false, 0, the first enumerator or
// an empty list, so an attribute never given reads as a zero Value.
struct Value {
    uint64_t n = 0;
    std::string s;
    bool operator==(const Value&) const = default;
};

Value read(Kind k, const sai_attribute_value_t& v) {
    switch (k) {
    case Kind::Bool: return {v.booldata, {}};
    case Kind::U8: return {v.u8, {}};
    case Kind::U16: return {v.u16, {}};
    case Kind::U32: return {v.u32, {}};
    case Kind::S32: return {static_cast<uint64_t>(static_cast<int64_t>(v.s32)), {}};
    case Kind::Text: break;
    }
    std::string s;
    if (v.s8list.list) s.assign(reinterpret_cast<const char*>(v.s8list.list), v.s8list.count);
    if (auto z = s.find('\0'); z != std::string::npos) s.resize(z);
    return {0, std::move(s)};
}

sai_status_t write(Kind k, const Value& x, sai_attribute_value_t& v) {
    switch (k) {
    case Kind::Bool: v.booldata = x.n != 0; break;
    case Kind::U8: v.u8 = static_cast<uint8_t>(x.n); break;
    case Kind::U16: v.u16 = static_cast<uint16_t>(x.n); break;
    case Kind::U32: v.u32 = static_cast<uint32_t>(x.n); break;
    case Kind::S32: v.s32 = static_cast<int32_t>(static_cast<int64_t>(x.n)); break;
    case Kind::Text:
        if (v.s8list.count < x.s.size() || (!v.s8list.list && !x.s.empty())) {
            v.s8list.count = static_cast<uint32_t>(x.s.size());
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        if (!x.s.empty()) std::memcpy(v.s8list.list, x.s.data(), x.s.size());
        v.s8list.count = static_cast<uint32_t>(x.s.size());
        break;
    }
    return SAI_STATUS_SUCCESS;
}

// "ABCD1234ABCD": the vendor ID's four characters and the VSSN in hex.
std::optional<std::string> canonical_sn(const std::string& s) {
    if (s.size() != 12) return std::nullopt;
    std::string out = s;
    for (std::size_t i = 0; i < 12; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (i < 4 ? (c < 0x21 || c > 0x7e) : !std::isxdigit(c)) return std::nullopt;
        if (i >= 4) out[i] = static_cast<char>(std::toupper(c));
    }
    return out;
}

pai_serial_number_t to_pai_sn(const std::string& canonical) {
    pai_serial_number_t sn{};
    std::memcpy(sn.vendor_id, canonical.data(), 4);
    const auto vssn = static_cast<uint32_t>(std::stoul(canonical.substr(4), nullptr, 16));
    for (int i = 0; i < 4; ++i) sn.vssn[i] = static_cast<uint8_t>(vssn >> (24 - 8 * i));
    return sn;
}

std::string now_rfc3339() {
    const auto t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

// --- Objects --------------------------------------------------------------

struct Object {
    Type type = 0;
    std::map<sai_attr_id_t, Value> attrs;
    pai_object_id_t pai = PAI_NULL_OBJECT_ID;
    std::vector<sai_object_id_t> states;
    std::string changed;  // OLT interface: when PAI last reported its state

    const Value& at(sai_attr_id_t id) const {
        static const Value none;
        auto it = attrs.find(id);
        return it == attrs.end() ? none : it->second;
    }
    const std::string& text(sai_attr_id_t id) const { return at(id).s; }
    uint64_t num(sai_attr_id_t id) const { return at(id).n; }
};

struct State {
    Type type = 0;
    sai_object_id_t config = SAI_NULL_OBJECT_ID;
};

struct Snap {
    sai_attr_id_t id;
    Kind kind;
    Value value;
};

struct Event {
    Type type;
    sai_common_api_t op;
    sai_object_id_t oid;
    std::vector<Snap> attrs;
};

// Positions of the caller's attributes, for indexed status codes.
class Index {
public:
    void add(sai_attr_id_t id, uint32_t i) { pos_.emplace(id, i); }
    bool has(sai_attr_id_t id) const { return pos_.contains(id); }
    uint32_t operator()(sai_attr_id_t id) const {
        auto it = pos_.find(id);
        return it == pos_.end() ? 0 : it->second;
    }

private:
    std::map<sai_attr_id_t, uint32_t> pos_;
};

pai_attribute_t pattr(pai_attr_id_t id) {
    pai_attribute_t a{};
    a.id = id;
    return a;
}
pai_attribute_t pbool(pai_attr_id_t id, bool v) {
    auto a = pattr(id);
    a.value.booldata = v;
    return a;
}
pai_attribute_t pu16(pai_attr_id_t id, uint16_t v) {
    auto a = pattr(id);
    a.value.u16 = v;
    return a;
}
pai_attribute_t pu32(pai_attr_id_t id, uint32_t v) {
    auto a = pattr(id);
    a.value.u32 = v;
    return a;
}

class Shim {
public:
    std::mutex m;
    bool initialized = false;
    sai_service_method_table_t services{};
    sai_object_id_t sw = SAI_NULL_OBJECT_ID;
    pai_handle_t* h = nullptr;
    pai_object_id_t olt = PAI_NULL_OBJECT_ID;
    pai_object_id_t dba = PAI_NULL_OBJECT_ID;
    pai_pon_tech_t tech = PAI_PON_TECH_XGSPON;
    sai_pon_state_change_notification_fn notify = nullptr;
    uint64_t next = 1;
    std::map<sai_object_id_t, Object> objects;
    std::map<sai_object_id_t, State> states;
    std::vector<Event> pending;
    std::thread pump;
    std::atomic<bool> stop{false};

    // For an application that exits without sai_api_uninitialize().
    ~Shim() { close(); }

    sai_object_id_t make_oid(Type t) { return (static_cast<uint64_t>(t) << 48) | next++; }

    Object* find(sai_object_id_t oid, Type t) {
        auto it = objects.find(oid);
        return it == objects.end() || it->second.type != t ? nullptr : &it->second;
    }

    Object* intf(const std::string& name) {
        for (auto& [oid, o] : objects)
            if (o.type == kIntf && o.text(SAI_PON_OLT_INTF_ATTR_OLT_INTF_NAME) == name) return &o;
        return nullptr;
    }
    Object* onu(const std::string& name, const std::string& sn) {
        for (auto& [oid, o] : objects)
            if (o.type == kOnu && o.text(SAI_PON_OLT_INTF_ONU_ATTR_OLT_INTF_NAME) == name &&
                o.text(SAI_PON_OLT_INTF_ONU_ATTR_ONU_SERIAL_NUMBER) == sn)
                return &o;
        return nullptr;
    }
    Object* tcont(const std::string& name, const std::string& sn, uint64_t alloc) {
        for (auto& [oid, o] : objects)
            if (o.type == kTcont && o.text(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_OLT_INTF_NAME) == name &&
                o.text(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ONU_SERIAL_NUMBER) == sn &&
                o.num(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ALLOC_ID) == alloc)
                return &o;
        return nullptr;
    }

    std::optional<uint64_t> pai_num(pai_object_id_t oid, pai_attr_id_t id, Kind k) {
        auto a = pattr(id);
        if (pai_get(h, oid, 1, &a) != PAI_STATUS_SUCCESS) return std::nullopt;
        switch (k) {
        case Kind::Bool: return a.value.booldata;
        case Kind::U16: return a.value.u16;
        default: return a.value.u32;
        }
    }

    // SAI_STATUS_ATTR_NOT_IMPLEMENTED_0 for state PAI does not have.
    sai_status_t state_value(const State& st, sai_attr_id_t id, Value& out);
    std::vector<Snap> snapshot(sai_object_id_t state_oid);
    void queue(const Object& o, sai_common_api_t op);

    void on_event(const pai_notification_t& ev);
    void run_pump();
    void flush();
    void close();
};

Shim& shim() {
    static Shim s;
    return s;
}

sai_status_t Shim::state_value(const State& st, sai_attr_id_t id, Value& out) {
    const Object& o = objects.at(st.config);
    auto from_pai_attr = [&](pai_attr_id_t pid, Kind k) {
        auto v = pai_num(o.pai, pid, k);
        if (!v) return SAI_STATUS_FAILURE;
        out.n = *v;
        return SAI_STATUS_SUCCESS;
    };
    auto mirror = [&](sai_attr_id_t cid) {
        out = o.at(cid);
        return SAI_STATUS_SUCCESS;
    };
    switch (st.type) {
    case kIntfState: {
        static const std::map<sai_attr_id_t, sai_attr_id_t> same = {
            {SAI_PON_OLT_INTF_STATE_ATTR_OLT_INTF_NAME, SAI_PON_OLT_INTF_ATTR_OLT_INTF_NAME},
            {SAI_PON_OLT_INTF_STATE_ATTR_DISCOVERY_PERIOD, SAI_PON_OLT_INTF_ATTR_DISCOVERY_PERIOD},
            {SAI_PON_OLT_INTF_STATE_ATTR_DOWNSTREAM_FEC, SAI_PON_OLT_INTF_ATTR_DOWNSTREAM_FEC},
            {SAI_PON_OLT_INTF_STATE_ATTR_ENCRYPTION, SAI_PON_OLT_INTF_ATTR_ENCRYPTION},
            {SAI_PON_OLT_INTF_STATE_ATTR_ENCRYPTION_KEY_TIME, SAI_PON_OLT_INTF_ATTR_ENCRYPTION_KEY_TIME},
            {SAI_PON_OLT_INTF_STATE_ATTR_ERROR_DETECTION_MAXIMUM_HEC_RATIO,
             SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MAXIMUM_HEC_RATIO},
            {SAI_PON_OLT_INTF_STATE_ATTR_ERROR_DETECTION_MINIMUM_HEC_SAMPLE,
             SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MINIMUM_HEC_SAMPLE},
            {SAI_PON_OLT_INTF_STATE_ATTR_ERROR_DETECTION_MAXIMUM_RATIO,
             SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MAXIMUM_RATIO},
            {SAI_PON_OLT_INTF_STATE_ATTR_ERROR_DETECTION_MINIMUM_SAMPLE,
             SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MINIMUM_SAMPLE},
            {SAI_PON_OLT_INTF_STATE_ATTR_GUARD_TIME, SAI_PON_OLT_INTF_ATTR_GUARD_TIME},
            {SAI_PON_OLT_INTF_STATE_ATTR_MAX_FRAME_SIZE, SAI_PON_OLT_INTF_ATTR_MAX_FRAME_SIZE},
            {SAI_PON_OLT_INTF_STATE_ATTR_PON_ID, SAI_PON_OLT_INTF_ATTR_PON_ID},
            {SAI_PON_OLT_INTF_STATE_ATTR_PON_TAG, SAI_PON_OLT_INTF_ATTR_PON_TAG},
            {SAI_PON_OLT_INTF_STATE_ATTR_PORT_ID, SAI_PON_OLT_INTF_ATTR_PORT_ID},
            {SAI_PON_OLT_INTF_STATE_ATTR_DEVICE_ID, SAI_PON_OLT_INTF_ATTR_DEVICE_ID},
            {SAI_PON_OLT_INTF_STATE_ATTR_AGING_TIME, SAI_PON_OLT_INTF_ATTR_AGING_TIME},
        };
        if (auto it = same.find(id); it != same.end()) return mirror(it->second);
        switch (id) {
        case SAI_PON_OLT_INTF_STATE_ATTR_TIMESTAMP: out.s = o.changed; return SAI_STATUS_SUCCESS;
        case SAI_PON_OLT_INTF_STATE_ATTR_PROTECTION_ROLE:
            out.n = SAI_PON_OLT_INTF_STATE_PROTECTION_ROLE_UNKNOWN;
            return SAI_STATUS_SUCCESS;
        case SAI_PON_OLT_INTF_STATE_ATTR_PON_ENABLE:
            return from_pai_attr(PAI_PON_PORT_ATTR_ADMIN_STATE, Kind::Bool);
        case SAI_PON_OLT_INTF_STATE_ATTR_LOSS_OF_SIGNAL: {
            auto admin = pai_num(o.pai, PAI_PON_PORT_ATTR_ADMIN_STATE, Kind::Bool);
            auto oper = pai_num(o.pai, PAI_PON_PORT_ATTR_OPER_STATUS, Kind::U32);
            if (!admin || !oper) return SAI_STATUS_FAILURE;
            out.n = *admin && *oper == PAI_OPER_STATUS_DOWN;
            return SAI_STATUS_SUCCESS;
        }
        default: return SAI_STATUS_ATTR_NOT_IMPLEMENTED_0;
        }
    }
    case kOnuState:
        switch (id) {
        case SAI_PON_OLT_INTF_ONU_STATE_ATTR_OLT_INTF_NAME: return mirror(SAI_PON_OLT_INTF_ONU_ATTR_OLT_INTF_NAME);
        case SAI_PON_OLT_INTF_ONU_STATE_ATTR_ONU_SERIAL_NUMBER:
            return mirror(SAI_PON_OLT_INTF_ONU_ATTR_ONU_SERIAL_NUMBER);
        case SAI_PON_OLT_INTF_ONU_STATE_ATTR_ONU_ID: return from_pai_attr(PAI_ONU_ATTR_ONU_ID, Kind::U16);
        case SAI_PON_OLT_INTF_ONU_STATE_ATTR_DISABLE: return from_pai_attr(PAI_ONU_ATTR_DISABLED, Kind::Bool);
        default: return SAI_STATUS_ATTR_NOT_IMPLEMENTED_0;
        }
    case kOnuOperState:
        switch (id) {
        case SAI_PON_OLT_INTF_ONU_OPERATIONAL_STATE_ATTR_OLT_INTF_NAME:
            return mirror(SAI_PON_OLT_INTF_ONU_ATTR_OLT_INTF_NAME);
        case SAI_PON_OLT_INTF_ONU_OPERATIONAL_STATE_ATTR_ID: return mirror(SAI_PON_OLT_INTF_ONU_ATTR_ONU_SERIAL_NUMBER);
        case SAI_PON_OLT_INTF_ONU_OPERATIONAL_STATE_ATTR_OPERATIONAL_STATE:
            return from_pai_attr(PAI_ONU_ATTR_STATE, Kind::U32);
        default: return SAI_STATUS_ATTR_NOT_IMPLEMENTED_0;
        }
    case kTcontState:
        switch (id) {
        case SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE_ATTR_OLT_INTF_NAME:
            return mirror(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_OLT_INTF_NAME);
        case SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE_ATTR_ONU_SERIAL_NUMBER:
            return mirror(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ONU_SERIAL_NUMBER);
        case SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE_ATTR_SERVICE_PORT_ID:
            return mirror(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_OLT_SERVICE_ID);
        case SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_STATE_ATTR_ALLOC_ID:
            return from_pai_attr(PAI_TCONT_ATTR_ALLOC_ID, Kind::U16);
        default: return SAI_STATUS_ATTR_NOT_IMPLEMENTED_0;
        }
    case kGemState:
        switch (id) {
        case SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_OLT_INTF_NAME:
            return mirror(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_OLT_INTF_NAME);
        case SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_ONU_SERIAL_NUMBER:
            return mirror(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_ONU_SERIAL_NUMBER);
        case SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_SERVICE_PORT_ID:
            return mirror(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_OLT_SERVICE_ID);
        case SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_GEMPORT_ID:
            return from_pai_attr(PAI_GEM_PORT_ATTR_GEM_ID, Kind::U16);
        case SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_STATE_ATTR_TCONT_REF: {
            pai_attribute_t t = pattr(PAI_GEM_PORT_ATTR_TCONT);
            if (pai_get(h, o.pai, 1, &t) != PAI_STATUS_SUCCESS) return SAI_STATUS_FAILURE;
            auto alloc = pai_num(t.value.oid, PAI_TCONT_ATTR_ALLOC_ID, Kind::U16);
            if (!alloc) return SAI_STATUS_FAILURE;
            out.n = *alloc;
            return SAI_STATUS_SUCCESS;
        }
        default: return SAI_STATUS_ATTR_NOT_IMPLEMENTED_0;
        }
    default: return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
}

std::vector<Snap> Shim::snapshot(sai_object_id_t state_oid) {
    std::vector<Snap> out;
    const State& st = states.at(state_oid);
    for (const auto& f : *schema(st.type)) {
        Value v;
        if (state_value(st, f.id, v) == SAI_STATUS_SUCCESS) out.push_back({f.id, f.kind, std::move(v)});
    }
    return out;
}

void Shim::queue(const Object& o, sai_common_api_t op) {
    for (auto oid : o.states) pending.push_back({states.at(oid).type, op, oid, snapshot(oid)});
}

void Shim::on_event(const pai_notification_t& ev) {
    for (auto& [oid, o] : objects) {
        if (ev.type == PAI_NOTIFICATION_PON_STATE_CHANGE && o.type == kIntf && o.pai == ev.pon_port) {
            o.changed = now_rfc3339();
            queue(o, SAI_COMMON_API_SET);
        } else if (ev.type == PAI_NOTIFICATION_ONU_STATE_CHANGE && o.type == kOnu && o.pai == ev.object) {
            for (auto s : o.states)
                if (states.at(s).type == kOnuOperState)
                    pending.push_back({kOnuOperState, SAI_COMMON_API_SET, s, snapshot(s)});
        }
    }
}

// Notifications leave from this thread only, never from inside an API call.
void Shim::run_pump() {
    while (!stop) {
        pai_notification_t ev{};
        uint32_t len = 0;
        if (pai_next_event(h, 20, &ev, nullptr, &len) == PAI_STATUS_SUCCESS) {
            std::lock_guard lk(m);
            on_event(ev);
        }
        flush();
    }
}

void Shim::flush() {
    std::vector<Event> events;
    sai_pon_state_change_notification_fn cb;
    {
        std::lock_guard lk(m);
        events.swap(pending);
        cb = notify;
    }
    if (!cb || events.empty()) return;
    std::deque<std::string> text;
    std::vector<std::vector<sai_attribute_t>> lists(events.size());
    std::vector<sai_pon_state_change_event_data_t> data(events.size());
    for (std::size_t i = 0; i < events.size(); ++i) {
        for (const auto& a : events[i].attrs) {
            sai_attribute_t x{};
            x.id = a.id;
            if (a.kind == Kind::Text) {
                auto& s = text.emplace_back(a.value.s);
                x.value.s8list.count = static_cast<uint32_t>(s.size());
                x.value.s8list.list = reinterpret_cast<int8_t*>(s.data());
            } else {
                write(a.kind, a.value, x.value);
            }
            lists[i].push_back(x);
        }
        data[i].object_type = static_cast<sai_object_type_t>(events[i].type);
        data[i].op_type = events[i].op;
        data[i].object_id = events[i].oid;
        data[i].attr_count = static_cast<uint32_t>(lists[i].size());
        data[i].attr_list = lists[i].data();
    }
    cb(static_cast<uint32_t>(data.size()), data.data());
}

void Shim::close() {
    stop = true;
    if (pump.joinable()) pump.join();
    if (h) pai_close(h);
    h = nullptr;
    olt = dba = PAI_NULL_OBJECT_ID;
    sw = SAI_NULL_OBJECT_ID;
    notify = nullptr;
    objects.clear();
    states.clear();
    pending.clear();
}

// --- Core objects -----------------------------------------------------------

sai_status_t unsupported_unless_zero(const Object& o, const Index& at, const std::vector<sai_attr_id_t>& ids) {
    for (auto id : ids)
        if (o.num(id) != 0) return indexed(SAI_STATUS_ATTR_NOT_SUPPORTED_0, at(id));
    return SAI_STATUS_SUCCESS;
}

sai_status_t check_encryption(int64_t e, uint32_t index) {
    if (e == SAI_PON_OLT_INTF_ENCRYPTION_BROADCAST) return indexed(SAI_STATUS_ATTR_NOT_SUPPORTED_0, index);
    if (e < SAI_PON_OLT_INTF_ENCRYPTION_DISABLED || e > SAI_PON_OLT_INTF_ENCRYPTION_DOWNSTREAM)
        return indexed(SAI_STATUS_INVALID_ATTR_VALUE_0, index);
    return SAI_STATUS_SUCCESS;
}

bool encrypted(const Object& intf) {
    return static_cast<int64_t>(intf.num(SAI_PON_OLT_INTF_ATTR_ENCRYPTION)) != SAI_PON_OLT_INTF_ENCRYPTION_DISABLED;
}

std::optional<uint32_t> port_index(const std::string& s) {
    if (s.empty() || s.size() > 9 || s.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
    return static_cast<uint32_t>(std::stoul(s));
}

// The OLT interface, ONU and serial number a T-CONT or GEM port names.
sai_status_t parent_onu(Shim& s, Object& o, const Index& at, sai_attr_id_t name_id, sai_attr_id_t sn_id,
                        Object** out) {
    if (!at.has(name_id) || !at.has(sn_id)) return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    if (!s.intf(o.text(name_id))) return indexed(SAI_STATUS_INVALID_ATTR_VALUE_0, at(name_id));
    auto sn = canonical_sn(o.text(sn_id));
    if (!sn) return indexed(SAI_STATUS_INVALID_ATTR_VALUE_0, at(sn_id));
    o.attrs[sn_id].s = *sn;
    *out = s.onu(o.text(name_id), *sn);
    return *out ? SAI_STATUS_SUCCESS : indexed(SAI_STATUS_INVALID_ATTR_VALUE_0, at(sn_id));
}

// OLT interface settings with no PAI counterpart: only their default.
const std::vector<sai_attr_id_t> kIntfUnsupported = {
    SAI_PON_OLT_INTF_ATTR_DISCOVERY_PERIOD,
    SAI_PON_OLT_INTF_ATTR_DOWNSTREAM_FEC,
    SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MAXIMUM_HEC_RATIO,
    SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MINIMUM_HEC_SAMPLE,
    SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MAXIMUM_RATIO,
    SAI_PON_OLT_INTF_ATTR_ERROR_DETECTION_MINIMUM_SAMPLE,
    SAI_PON_OLT_INTF_ATTR_GUARD_TIME,
    SAI_PON_OLT_INTF_ATTR_MAX_FRAME_SIZE,
    SAI_PON_OLT_INTF_ATTR_PON_ID,
    SAI_PON_OLT_INTF_ATTR_AGING_TIME,
    SAI_PON_OLT_INTF_ATTR_PROTECTION_HOLD,
};

// Creates what `o` stands for in PAI; nothing is left behind on failure.
sai_status_t realize(Shim& s, Object& o, const Index& at) {
    switch (o.type) {
    case kController:
        return unsupported_unless_zero(o, at, {SAI_PON_CONTROLLER_ATTR_ALLOW_UNPROVISIONED_ONUS});
    case kIntf: {
        const auto& name = o.text(SAI_PON_OLT_INTF_ATTR_OLT_INTF_NAME);
        if (name.empty() || !at.has(SAI_PON_OLT_INTF_ATTR_PORT_ID)) return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
        if (s.intf(name)) return SAI_STATUS_ITEM_ALREADY_EXISTS;
        auto index = port_index(o.text(SAI_PON_OLT_INTF_ATTR_PORT_ID));
        if (!index) return indexed(SAI_STATUS_INVALID_ATTR_VALUE_0, at(SAI_PON_OLT_INTF_ATTR_PORT_ID));
        if (auto rc = unsupported_unless_zero(o, at, kIntfUnsupported)) return rc;
        if (auto rc = check_encryption(static_cast<int64_t>(o.num(SAI_PON_OLT_INTF_ATTR_ENCRYPTION)),
                                       at(SAI_PON_OLT_INTF_ATTR_ENCRYPTION)))
            return rc;
        pai_attribute_t p[5] = {
            pu32(PAI_PON_PORT_ATTR_INDEX, *index), pu32(PAI_PON_PORT_ATTR_TECH, s.tech),
            pbool(PAI_PON_PORT_ATTR_ADMIN_STATE, o.num(SAI_PON_OLT_INTF_ATTR_PON_ENABLE) != 0),
            pbool(PAI_PON_PORT_ATTR_ENCRYPTION, encrypted(o)),
            pu32(PAI_PON_PORT_ATTR_KEY_ROTATE_SEC,
                 static_cast<uint32_t>(o.num(SAI_PON_OLT_INTF_ATTR_ENCRYPTION_KEY_TIME)))};
        o.changed = now_rfc3339();
        return from_pai(pai_create(s.h, PAI_OBJECT_TYPE_PON_PORT, s.olt, 5, p, &o.pai),
                        at(SAI_PON_OLT_INTF_ATTR_PORT_ID));
    }
    case kOnu: {
        constexpr auto kName = SAI_PON_OLT_INTF_ONU_ATTR_OLT_INTF_NAME, kSn = SAI_PON_OLT_INTF_ONU_ATTR_ONU_SERIAL_NUMBER;
        if (!at.has(kName) || !at.has(kSn)) return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
        Object* intf = s.intf(o.text(kName));
        if (!intf) return indexed(SAI_STATUS_INVALID_ATTR_VALUE_0, at(kName));
        auto sn = canonical_sn(o.text(kSn));
        if (!sn) return indexed(SAI_STATUS_INVALID_ATTR_VALUE_0, at(kSn));
        o.attrs[kSn].s = *sn;
        if (s.onu(o.text(kName), *sn)) return SAI_STATUS_ITEM_ALREADY_EXISTS;
        pai_attribute_t p[4] = {pattr(PAI_ONU_ATTR_SERIAL_NUMBER),
                                pu16(PAI_ONU_ATTR_ONU_ID, static_cast<uint16_t>(o.num(SAI_PON_OLT_INTF_ONU_ATTR_ONU_ID))),
                                pbool(PAI_ONU_ATTR_ADMIN_STATE, true),
                                pbool(PAI_ONU_ATTR_DISABLED, o.num(SAI_PON_OLT_INTF_ONU_ATTR_DISABLE) != 0)};
        p[0].value.sn = to_pai_sn(*sn);
        return from_pai(pai_create(s.h, PAI_OBJECT_TYPE_ONU, intf->pai, 4, p, &o.pai),
                        at(SAI_PON_OLT_INTF_ONU_ATTR_ONU_ID));
    }
    case kTcont: {
        Object* onu = nullptr;
        if (auto rc = parent_onu(s, o, at, SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_OLT_INTF_NAME,
                                 SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ONU_SERIAL_NUMBER, &onu))
            return rc;
        pai_attribute_t p[2] = {
            pu16(PAI_TCONT_ATTR_ALLOC_ID, static_cast<uint16_t>(o.num(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ALLOC_ID))),
            pattr(PAI_TCONT_ATTR_DBA_PROFILE)};
        p[1].value.oid = s.dba;
        return from_pai(pai_create(s.h, PAI_OBJECT_TYPE_TCONT, onu->pai, 2, p, &o.pai),
                        at(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ALLOC_ID));
    }
    case kGem: {
        constexpr auto kName = SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_OLT_INTF_NAME;
        constexpr auto kSn = SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_ONU_SERIAL_NUMBER;
        constexpr auto kRef = SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_TCONT_REF;
        Object* onu = nullptr;
        if (auto rc = parent_onu(s, o, at, kName, kSn, &onu)) return rc;
        if (!at.has(kRef)) return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
        Object* tcont = s.tcont(o.text(kName), o.text(kSn), o.num(kRef));
        if (!tcont) return indexed(SAI_STATUS_INVALID_ATTR_VALUE_0, at(kRef));
        pai_attribute_t p[3] = {
            pu16(PAI_GEM_PORT_ATTR_GEM_ID,
                 static_cast<uint16_t>(o.num(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_GEMPORT_ID))),
            pu32(PAI_GEM_PORT_ATTR_DIRECTION, PAI_GEM_DIRECTION_BIDIRECTIONAL),
            pbool(PAI_GEM_PORT_ATTR_ENCRYPTED, encrypted(*s.intf(o.text(kName))))};
        return from_pai(pai_create(s.h, PAI_OBJECT_TYPE_GEM_PORT, tcont->pai, 3, p, &o.pai),
                        at(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_GEMPORT_ID));
    }
    default: return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
}

// The serial number attribute of an object below an ONU; none otherwise.
std::optional<sai_attr_id_t> sn_attr(Type t) {
    switch (t) {
    case kOnu: return SAI_PON_OLT_INTF_ONU_ATTR_ONU_SERIAL_NUMBER;
    case kTcont: return SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ONU_SERIAL_NUMBER;
    case kGem: return SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_ONU_SERIAL_NUMBER;
    default: return std::nullopt;
    }
}

std::vector<Type> state_types(Type t) {
    switch (t) {
    case kIntf: return {kIntfState};
    case kOnu: return {kOnuState, kOnuOperState};
    case kTcont: return {kTcontState};
    case kGem: return {kGemState};
    default: return {};
    }
}

// Applies one changed attribute of a live object.
sai_status_t apply(Shim& s, Object& o, sai_attr_id_t id, const Value& v) {
    auto refuse = [] { return indexed(SAI_STATUS_INVALID_ATTR_VALUE_0, 0); };
    auto set = [&](pai_object_id_t oid, pai_attribute_t a) { return from_pai(pai_set(s.h, oid, &a), 0); };
    switch (o.type) {
    case kController:
        if (id == SAI_PON_CONTROLLER_ATTR_ALLOW_UNPROVISIONED_ONUS && v.n)
            return indexed(SAI_STATUS_ATTR_NOT_SUPPORTED_0, 0);
        return SAI_STATUS_SUCCESS;
    case kIntf:
        switch (id) {
        case SAI_PON_OLT_INTF_ATTR_OLT_INTF_NAME:
        case SAI_PON_OLT_INTF_ATTR_PORT_ID: return refuse();
        case SAI_PON_OLT_INTF_ATTR_DEVICE_ID:
        case SAI_PON_OLT_INTF_ATTR_PON_TAG: return SAI_STATUS_SUCCESS;
        case SAI_PON_OLT_INTF_ATTR_PON_ENABLE: return set(o.pai, pbool(PAI_PON_PORT_ATTR_ADMIN_STATE, v.n != 0));
        case SAI_PON_OLT_INTF_ATTR_ENCRYPTION_KEY_TIME:
            return set(o.pai, pu32(PAI_PON_PORT_ATTR_KEY_ROTATE_SEC, static_cast<uint32_t>(v.n)));
        case SAI_PON_OLT_INTF_ATTR_ENCRYPTION: {
            const auto e = static_cast<int64_t>(v.n);
            if (auto rc = check_encryption(e, 0)) return rc;
            const bool on = e != SAI_PON_OLT_INTF_ENCRYPTION_DISABLED;
            if (auto rc = set(o.pai, pbool(PAI_PON_PORT_ATTR_ENCRYPTION, on))) return rc;
            const auto& name = o.text(SAI_PON_OLT_INTF_ATTR_OLT_INTF_NAME);
            for (auto& [oid, g] : s.objects)
                if (g.type == kGem && g.text(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_OLT_INTF_NAME) == name)
                    if (auto rc = set(g.pai, pbool(PAI_GEM_PORT_ATTR_ENCRYPTED, on))) return rc;
            return SAI_STATUS_SUCCESS;
        }
        default: return v.n ? indexed(SAI_STATUS_ATTR_NOT_SUPPORTED_0, 0) : SAI_STATUS_SUCCESS;
        }
    case kOnu:
        if (id == SAI_PON_OLT_INTF_ONU_ATTR_DISABLE) return set(o.pai, pbool(PAI_ONU_ATTR_DISABLED, v.n != 0));
        return refuse();
    case kTcont: return id == SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_OLT_SERVICE_ID ? SAI_STATUS_SUCCESS : refuse();
    case kGem: return id == SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_OLT_SERVICE_ID ? SAI_STATUS_SUCCESS : refuse();
    default: return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
}

bool in_use(Shim& s, const Object& o) {
    for (const auto& [oid, x] : s.objects) {
        switch (o.type) {
        case kIntf:
            if (x.type == kOnu &&
                x.text(SAI_PON_OLT_INTF_ONU_ATTR_OLT_INTF_NAME) == o.text(SAI_PON_OLT_INTF_ATTR_OLT_INTF_NAME))
                return true;
            break;
        case kOnu: {
            const auto& name = o.text(SAI_PON_OLT_INTF_ONU_ATTR_OLT_INTF_NAME);
            const auto& sn = o.text(SAI_PON_OLT_INTF_ONU_ATTR_ONU_SERIAL_NUMBER);
            if ((x.type == kTcont && x.text(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_OLT_INTF_NAME) == name &&
                 x.text(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ONU_SERIAL_NUMBER) == sn) ||
                (x.type == kGem && x.text(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_OLT_INTF_NAME) == name &&
                 x.text(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_ONU_SERIAL_NUMBER) == sn))
                return true;
            break;
        }
        case kTcont:
            if (x.type == kGem &&
                x.text(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_OLT_INTF_NAME) ==
                    o.text(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_OLT_INTF_NAME) &&
                x.text(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_ONU_SERIAL_NUMBER) ==
                    o.text(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ONU_SERIAL_NUMBER) &&
                x.num(SAI_PON_OLT_INTF_ONU_SERVICE_GEMPORT_ATTR_TCONT_REF) ==
                    o.num(SAI_PON_OLT_INTF_ONU_SERVICE_TCONT_ATTR_ALLOC_ID))
                return true;
            break;
        default: break;
        }
    }
    return false;
}

// --- Method table entries ---------------------------------------------------

template <Type T>
sai_status_t create(sai_object_id_t* id, sai_object_id_t switch_id, uint32_t n, const sai_attribute_t* a) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    if (!s.h) return SAI_STATUS_UNINITIALIZED;
    if (!id || (n && !a)) return SAI_STATUS_INVALID_PARAMETER;
    if (switch_id != s.sw) return SAI_STATUS_INVALID_OBJECT_ID;
    Object o;
    o.type = T;
    Index at;
    for (uint32_t i = 0; i < n; ++i) {
        auto k = kind_of(T, a[i].id);
        if (!k) return indexed(SAI_STATUS_UNKNOWN_ATTRIBUTE_0, i);
        if (at.has(a[i].id)) return indexed(SAI_STATUS_INVALID_ATTRIBUTE_0, i);
        o.attrs[a[i].id] = read(*k, a[i].value);
        at.add(a[i].id, i);
    }
    if (auto rc = realize(s, o, at)) return rc;
    *id = s.make_oid(T);
    for (auto st : state_types(T)) {
        auto soid = s.make_oid(st);
        s.states[soid] = {st, *id};
        o.states.push_back(soid);
    }
    auto& placed = s.objects[*id] = std::move(o);
    s.queue(placed, SAI_COMMON_API_CREATE);
    return SAI_STATUS_SUCCESS;
}

template <Type T>
sai_status_t remove(sai_object_id_t id) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    Object* o = s.find(id, T);
    if (!o) return SAI_STATUS_INVALID_OBJECT_ID;
    if (in_use(s, *o)) return SAI_STATUS_OBJECT_IN_USE;
    std::vector<Event> gone;
    for (auto st : o->states) gone.push_back({s.states.at(st).type, SAI_COMMON_API_REMOVE, st, s.snapshot(st)});
    if (o->pai != PAI_NULL_OBJECT_ID)
        if (auto rc = from_pai(pai_remove(s.h, o->pai), 0)) return rc;
    for (auto st : o->states) s.states.erase(st);
    s.objects.erase(id);
    std::move(gone.begin(), gone.end(), std::back_inserter(s.pending));
    return SAI_STATUS_SUCCESS;
}

template <Type T>
sai_status_t set(sai_object_id_t id, const sai_attribute_t* a) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    Object* o = s.find(id, T);
    if (!o) return SAI_STATUS_INVALID_OBJECT_ID;
    if (!a) return SAI_STATUS_INVALID_PARAMETER;
    auto k = kind_of(T, a->id);
    if (!k) return indexed(SAI_STATUS_UNKNOWN_ATTRIBUTE_0, 0);
    Value v = read(*k, a->value);
    if (a->id == sn_attr(T))
        if (auto sn = canonical_sn(v.s)) v.s = *sn;
    if (v == o->at(a->id)) return SAI_STATUS_SUCCESS;
    if (auto rc = apply(s, *o, a->id, v)) return rc;
    o->attrs[a->id] = std::move(v);
    s.queue(*o, SAI_COMMON_API_SET);
    return SAI_STATUS_SUCCESS;
}

template <Type T>
sai_status_t get(sai_object_id_t id, uint32_t n, sai_attribute_t* a) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    if (n && !a) return SAI_STATUS_INVALID_PARAMETER;
    const Object* o = s.find(id, T);
    const State* st = nullptr;
    if (!o) {
        auto it = s.states.find(id);
        if (it == s.states.end() || it->second.type != T) return SAI_STATUS_INVALID_OBJECT_ID;
        st = &it->second;
    }
    sai_status_t result = SAI_STATUS_SUCCESS;
    for (uint32_t i = 0; i < n; ++i) {
        auto k = kind_of(T, a[i].id);
        if (!k) return indexed(SAI_STATUS_UNKNOWN_ATTRIBUTE_0, i);
        Value v;
        if (o) {
            v = o->at(a[i].id);
        } else if (auto rc = s.state_value(*st, a[i].id, v)) {
            return rc == SAI_STATUS_ATTR_NOT_IMPLEMENTED_0 ? indexed(rc, i) : rc;
        }
        if (auto rc = write(*k, v, a[i].value)) result = rc;
    }
    return result;
}

template <Type T>
sai_status_t bulk_get(uint32_t n, const sai_object_id_t* ids, const uint32_t* counts, sai_attribute_t** lists,
                      sai_bulk_op_error_mode_t mode, sai_status_t* statuses) {
    if (n && (!ids || !counts || !lists || !statuses)) return SAI_STATUS_INVALID_PARAMETER;
    bool failed = false;
    for (uint32_t i = 0; i < n; ++i) {
        if (failed && mode == SAI_BULK_OP_ERROR_MODE_STOP_ON_ERROR) {
            statuses[i] = SAI_STATUS_NOT_EXECUTED;
            continue;
        }
        statuses[i] = get<T>(ids[i], counts[i], lists[i]);
        failed |= statuses[i] != SAI_STATUS_SUCCESS;
    }
    return failed ? SAI_STATUS_FAILURE : SAI_STATUS_SUCCESS;
}

template <class F>
struct Unimplemented;
template <class... A>
struct Unimplemented<sai_status_t (*)(A...)> {
    static sai_status_t fn(A...) { return SAI_STATUS_NOT_IMPLEMENTED; }
};

sai_pon_api_t make_pon_api() {
    sai_pon_api_t t{};
#define PON_API_MEMBER(m) t.m = Unimplemented<decltype(t.m)>::fn;
#include "pon_api_members.inc"
#undef PON_API_MEMBER
    static_assert(sizeof(sai_pon_api_t) == PON_API_MEMBER_COUNT * sizeof(void*),
                  "pon_api_members.inc does not match sai_pon_api_t");
#define CORE(name, type)                                \
    t.create_##name = create<type>;                     \
    t.remove_##name = remove<type>;                     \
    t.set_##name##_attribute = set<type>;               \
    t.get_##name##_attribute = get<type>;
    CORE(pon_controller, kController)
    CORE(pon_olt_intf, kIntf)
    CORE(pon_olt_intf_onu, kOnu)
    CORE(pon_olt_intf_onu_service_tcont, kTcont)
    CORE(pon_olt_intf_onu_service_gemport, kGem)
#undef CORE
#define STATE(name, type)                          \
    t.get_##name##_attribute = get<type>;          \
    t.get_##name##s_attribute = bulk_get<type>;
    STATE(pon_olt_intf_state, kIntfState)
    STATE(pon_olt_intf_onu_state, kOnuState)
    STATE(pon_olt_intf_onu_operational_state, kOnuOperState)
    STATE(pon_olt_intf_onu_service_tcont_state, kTcontState)
    STATE(pon_olt_intf_onu_service_gemport_state, kGemState)
#undef STATE
    return t;
}

// --- Switch -----------------------------------------------------------------

std::string profile(const Shim& s, sai_switch_profile_id_t id, const char* key, const char* dflt) {
    const char* v = s.services.profile_get_value ? s.services.profile_get_value(id, key) : nullptr;
    return v ? v : dflt;
}

std::optional<pai_pon_tech_t> parse_tech(const std::string& t) {
    static const std::map<std::string, pai_pon_tech_t> m = {{"gpon", PAI_PON_TECH_GPON},
                                                            {"xgpon", PAI_PON_TECH_XGPON},
                                                            {"xgspon", PAI_PON_TECH_XGSPON},
                                                            {"ngpon2", PAI_PON_TECH_NGPON2},
                                                            {"50gpon", PAI_PON_TECH_50GPON}};
    auto it = m.find(t);
    return it == m.end() ? std::nullopt : std::optional(it->second);
}

// "key=value,key=value"
std::vector<std::pair<std::string, std::string>> parse_config(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> out;
    std::size_t at = 0;
    while (at < text.size()) {
        auto end = text.find(',', at);
        if (end == std::string::npos) end = text.size();
        auto item = text.substr(at, end - at);
        if (auto eq = item.find('='); eq != std::string::npos) out.emplace_back(item.substr(0, eq), item.substr(eq + 1));
        at = end + 1;
    }
    return out;
}

sai_status_t create_switch(sai_object_id_t* id, uint32_t n, const sai_attribute_t* a) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    if (!s.initialized) return SAI_STATUS_UNINITIALIZED;
    if (!id || (n && !a)) return SAI_STATUS_INVALID_PARAMETER;
    if (s.h) return SAI_STATUS_ITEM_ALREADY_EXISTS;
    std::optional<uint32_t> init;
    sai_switch_profile_id_t profile_id = 0;
    sai_pon_state_change_notification_fn notify = nullptr;
    for (uint32_t i = 0; i < n; ++i) {
        switch (a[i].id) {
        case SAI_SWITCH_ATTR_INIT_SWITCH:
            if (!a[i].value.booldata) return indexed(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
            init = i;
            break;
        case SAI_SWITCH_ATTR_SWITCH_PROFILE_ID: profile_id = a[i].value.u32; break;
        case SAI_SWITCH_ATTR_PON_STATE_CHANGE_NOTIFY:
            notify = reinterpret_cast<sai_pon_state_change_notification_fn>(a[i].value.ptr);
            break;
        default: return indexed(SAI_STATUS_ATTR_NOT_IMPLEMENTED_0, i);
        }
    }
    if (!init) return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    auto tech = parse_tech(profile(s, profile_id, "PAI_PON_TECH", "xgspon"));
    const auto max_bps = std::strtoull(profile(s, profile_id, "PAI_DBA_MAX_BPS", "1000000000").c_str(), nullptr, 10);
    if (!tech || max_bps == 0) return SAI_STATUS_INVALID_PARAMETER;
    const auto driver = profile(s, profile_id, "PAI_DRIVER", "vpai");
    const auto config = parse_config(profile(s, profile_id, "PAI_CONFIG", ""));
    std::vector<pai_kv_t> kv;
    for (const auto& [k, v] : config) kv.push_back({k.c_str(), v.c_str()});
    pai_handle_t* h = nullptr;
    if (auto rc = pai_open(driver.c_str(), static_cast<uint32_t>(kv.size()), kv.data(), &h)) {
        std::fprintf(stderr, "pai-sai-pon: %s: %s %s\n", driver.c_str(), pai_status_name(rc), pai_last_error());
        return from_pai(rc, 0);
    }
    pai_attribute_t p[2] = {pattr(PAI_DBA_PROFILE_ATTR_MAX_BPS), pu32(PAI_DBA_PROFILE_ATTR_ADDITIONAL, PAI_DBA_ADDITIONAL_BEST_EFFORT)};
    p[0].value.u64 = max_bps;
    pai_object_id_t dba = PAI_NULL_OBJECT_ID;
    if (auto rc = pai_create(h, PAI_OBJECT_TYPE_DBA_PROFILE, pai_olt(h), 2, p, &dba)) {
        pai_close(h);
        return from_pai(rc, 0);
    }
    pai_set_event_mask(h, (1u << PAI_NOTIFICATION_ONU_STATE_CHANGE) | (1u << PAI_NOTIFICATION_PON_STATE_CHANGE));
    s.h = h;
    s.olt = pai_olt(h);
    s.dba = dba;
    s.tech = *tech;
    s.notify = notify;
    s.sw = s.make_oid(kSwitch);
    s.stop = false;
    s.pump = std::thread([&s] { s.run_pump(); });
    *id = s.sw;
    return SAI_STATUS_SUCCESS;
}

sai_status_t remove_switch(sai_object_id_t id) {
    auto& s = shim();
    std::unique_lock lk(s.m);
    if (!s.h || id != s.sw) return SAI_STATUS_INVALID_OBJECT_ID;
    s.stop = true;
    auto pump = std::move(s.pump);
    lk.unlock();
    pump.join();
    lk.lock();
    s.close();
    return SAI_STATUS_SUCCESS;
}

sai_status_t set_switch_attribute(sai_object_id_t id, const sai_attribute_t* a) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    if (!s.h || id != s.sw) return SAI_STATUS_INVALID_OBJECT_ID;
    if (!a) return SAI_STATUS_INVALID_PARAMETER;
    if (a->id != SAI_SWITCH_ATTR_PON_STATE_CHANGE_NOTIFY) return indexed(SAI_STATUS_ATTR_NOT_IMPLEMENTED_0, 0);
    s.notify = reinterpret_cast<sai_pon_state_change_notification_fn>(a->value.ptr);
    return SAI_STATUS_SUCCESS;
}

sai_status_t get_switch_attribute(sai_object_id_t id, uint32_t n, sai_attribute_t* a) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    if (!s.h || id != s.sw) return SAI_STATUS_INVALID_OBJECT_ID;
    if (n && !a) return SAI_STATUS_INVALID_PARAMETER;
    for (uint32_t i = 0; i < n; ++i) {
        if (a[i].id != SAI_SWITCH_ATTR_PON_STATE_CHANGE_NOTIFY) return indexed(SAI_STATUS_ATTR_NOT_IMPLEMENTED_0, i);
        a[i].value.ptr = reinterpret_cast<sai_pointer_t>(s.notify);
    }
    return SAI_STATUS_SUCCESS;
}

sai_switch_api_t make_switch_api() {
    sai_switch_api_t t{};
    t.create_switch = create_switch;
    t.remove_switch = remove_switch;
    t.set_switch_attribute = set_switch_attribute;
    t.get_switch_attribute = get_switch_attribute;
    return t;
}

sai_pon_api_t g_pon_api = make_pon_api();
sai_switch_api_t g_switch_api = make_switch_api();

}  // namespace

// --- Library entry points ---------------------------------------------------

extern "C" {

sai_status_t sai_api_initialize(uint64_t, const sai_service_method_table_t* services) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    if (s.initialized) return SAI_STATUS_FAILURE;
    s.services = services ? *services : sai_service_method_table_t{};
    s.initialized = true;
    return SAI_STATUS_SUCCESS;
}

sai_status_t sai_api_query(sai_api_t api, void** table) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    if (!table) return SAI_STATUS_INVALID_PARAMETER;
    if (!s.initialized) return SAI_STATUS_UNINITIALIZED;
    if (api == SAI_API_SWITCH) {
        *table = &g_switch_api;
    } else if (static_cast<int>(api) == SAI_API_PON) {
        *table = &g_pon_api;
    } else {
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
    return SAI_STATUS_SUCCESS;
}

sai_status_t sai_api_uninitialize(void) {
    auto& s = shim();
    std::unique_lock lk(s.m);
    if (!s.initialized) return SAI_STATUS_UNINITIALIZED;
    s.stop = true;
    auto pump = std::move(s.pump);
    lk.unlock();
    if (pump.joinable()) pump.join();
    lk.lock();
    s.close();
    s.initialized = false;
    return SAI_STATUS_SUCCESS;
}

sai_status_t sai_log_set(sai_api_t, sai_log_level_t) { return SAI_STATUS_SUCCESS; }

sai_object_type_t sai_object_type_query(sai_object_id_t id) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    if (id != SAI_NULL_OBJECT_ID && (id == s.sw || s.objects.contains(id) || s.states.contains(id)))
        return static_cast<sai_object_type_t>(id >> 48);
    return SAI_OBJECT_TYPE_NULL;
}

sai_object_id_t sai_switch_id_query(sai_object_id_t id) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    if (id != SAI_NULL_OBJECT_ID && (id == s.sw || s.objects.contains(id) || s.states.contains(id))) return s.sw;
    return SAI_NULL_OBJECT_ID;
}

sai_status_t sai_query_api_version(sai_api_version_t* version) {
    if (!version) return SAI_STATUS_INVALID_PARAMETER;
    *version = SAI_API_VERSION;
    return SAI_STATUS_SUCCESS;
}

sai_status_t sai_get_object_key(sai_object_id_t switch_id, sai_object_type_t type, uint32_t* count,
                                sai_object_key_t* list) {
    auto& s = shim();
    std::lock_guard lk(s.m);
    if (!s.h || switch_id != s.sw) return SAI_STATUS_INVALID_OBJECT_ID;
    if (!count) return SAI_STATUS_INVALID_PARAMETER;
    std::vector<sai_object_id_t> ids;
    const auto t = static_cast<Type>(type);
    if (t == kSwitch) ids.push_back(s.sw);
    for (const auto& [oid, o] : s.objects)
        if (o.type == t) ids.push_back(oid);
    for (const auto& [oid, st] : s.states)
        if (st.type == t) ids.push_back(oid);
    if (*count < ids.size() || (!list && !ids.empty())) {
        *count = static_cast<uint32_t>(ids.size());
        return SAI_STATUS_BUFFER_OVERFLOW;
    }
    for (std::size_t i = 0; i < ids.size(); ++i) list[i].key.object_id = ids[i];
    *count = static_cast<uint32_t>(ids.size());
    return SAI_STATUS_SUCCESS;
}

sai_status_t sai_get_object_count(sai_object_id_t switch_id, sai_object_type_t type, uint32_t* count) {
    if (!count) return SAI_STATUS_INVALID_PARAMETER;
    *count = 0;
    auto rc = sai_get_object_key(switch_id, type, count, nullptr);
    return rc == SAI_STATUS_BUFFER_OVERFLOW ? SAI_STATUS_SUCCESS : rc;
}

}  // extern "C"
