// Conformance fixture for vpai: physical-layer stimuli through vpai's test
// hooks (VPAI_OLT_ATTR_INJECT_COMMAND, VPAI_OLT_ATTR_IMPAIR,
// VPAI_PON_ATTR_TRUNK_FAIL), and subscriber frames through the simulated
// ONUs' onu_send_packet command.
#include <pai/test/pai_fixture.h>

#include <cstdint>
#include <cstring>
#include <map>
#include <new>
#include <set>
#include <string>
#include <utility>

#include "vpai_ext.h"

struct pai_fixture_ctx_t {
    pai_fixture_host_t host;
    std::map<std::pair<std::uint32_t, std::uint16_t>, pai_fixture_target_t> powered_off;
    std::set<pai_object_id_t> cut;
    std::map<std::pair<std::uint32_t, std::uint16_t>, pai_fixture_target_t> impaired;
};

namespace {

bool has_serial(const pai_fixture_target_t& t) {
    const pai_serial_number_t none{};
    return std::memcmp(&t.serial, &none, sizeof none) != 0;
}

std::string serial_json(const pai_fixture_target_t& t) {
    std::string text = "[";
    for (int i = 0; i < 8; ++i) {
        const auto b = i < 4 ? t.serial.vendor_id[i] : t.serial.vssn[i - 4];
        text += (i ? "," : "") + std::to_string(b);
    }
    return text + "]";
}

pai_status_t set_json(pai_fixture_ctx_t* fx, pai_attr_id_t attr, const std::string& text) {
    return fx->host.set_u8list(fx->host.user, fx->host.olt, attr, reinterpret_cast<const std::uint8_t*>(text.data()),
                               static_cast<std::uint32_t>(text.size()));
}

// Targets the ONU by serial number when known: a powered-off ONU has lost its
// ONU-ID, so only the serial number still finds it.
pai_status_t command(pai_fixture_ctx_t* fx, const char* kind, const pai_fixture_target_t& t) {
    std::string text = std::string(R"({"kind":")") + kind + R"(","pon":)" + std::to_string(t.pon_index) +
                       R"(,"onu":)" + std::to_string(t.onu_id);
    if (has_serial(t)) text += R"(,"sn":)" + serial_json(t);
    return set_json(fx, VPAI_OLT_ATTR_INJECT_COMMAND, text + "}");
}

// `fields` is the JSON members after "sn".
pai_status_t impair(pai_fixture_ctx_t* fx, const pai_fixture_target_t& t, const std::string& fields) {
    if (!has_serial(t)) return PAI_STATUS_INVALID_PARAMETER;
    fx->impaired[{t.pon_index, t.onu_id}] = t;
    return set_json(fx, VPAI_OLT_ATTR_IMPAIR, R"({"sn":)" + serial_json(t) + "," + fields + "}");
}

pai_status_t open(const pai_fixture_host_t* host, uint32_t, const pai_kv_t*, pai_fixture_ctx_t** ctx) {
    if (!host || !host->set_bool || !host->set_u8list || !ctx) return PAI_STATUS_INVALID_PARAMETER;
    *ctx = new (std::nothrow) pai_fixture_ctx_t{*host, {}, {}, {}};
    return *ctx ? PAI_STATUS_SUCCESS : PAI_STATUS_NO_MEMORY;
}

void close(pai_fixture_ctx_t* fx) {
    if (!fx) return;
    for (auto oid : fx->cut) fx->host.set_bool(fx->host.user, oid, VPAI_PON_ATTR_TRUNK_FAIL, false);
    for (const auto& [_, t] : fx->powered_off) command(fx, "onu_power_on", t);
    for (const auto& [_, t] : fx->impaired) impair(fx, t, R"("ber":0,"rogue":false,"ignore_deactivate":false)");
    delete fx;
}

bool supports(pai_fixture_ctx_t*, pai_fixture_action_t action) {
    return action >= PAI_FIXTURE_ONU_LOS && action <= PAI_FIXTURE_ONU_OBEY_DEACTIVATE;
}

pai_status_t apply(pai_fixture_ctx_t* fx, pai_fixture_action_t action, const pai_fixture_target_t* t) {
    if (!fx || !t) return PAI_STATUS_INVALID_PARAMETER;
    const auto onu = std::make_pair(t->pon_index, t->onu_id);
    switch (action) {
    case PAI_FIXTURE_ONU_LOS:
        return command(fx, "inject_los", *t);
    case PAI_FIXTURE_ONU_POWER_OFF:
        fx->powered_off[onu] = *t;
        return command(fx, "onu_power_off", *t);
    case PAI_FIXTURE_ONU_POWER_ON:
        fx->powered_off.erase(onu);
        return command(fx, "onu_power_on", *t);
    case PAI_FIXTURE_FEEDER_CUT:
        fx->cut.insert(t->pon_port);
        return fx->host.set_bool(fx->host.user, t->pon_port, VPAI_PON_ATTR_TRUNK_FAIL, true);
    case PAI_FIXTURE_FEEDER_RESTORE:
        fx->cut.erase(t->pon_port);
        return fx->host.set_bool(fx->host.user, t->pon_port, VPAI_PON_ATTR_TRUNK_FAIL, false);
    case PAI_FIXTURE_ONU_SIGNAL_DEGRADE: return impair(fx, *t, R"("ber":1e-7)");
    case PAI_FIXTURE_ONU_SIGNAL_FAIL: return impair(fx, *t, R"("ber":1e-4)");
    case PAI_FIXTURE_ONU_SIGNAL_RESTORE: return impair(fx, *t, R"("ber":0)");
    case PAI_FIXTURE_ONU_ROGUE_START: return impair(fx, *t, R"("rogue":true)");
    case PAI_FIXTURE_ONU_ROGUE_STOP: return impair(fx, *t, R"("rogue":false)");
    case PAI_FIXTURE_ONU_IGNORE_DEACTIVATE: return impair(fx, *t, R"("ignore_deactivate":true)");
    case PAI_FIXTURE_ONU_OBEY_DEACTIVATE: return impair(fx, *t, R"("ignore_deactivate":false)");
    }
    return PAI_STATUS_NOT_SUPPORTED;
}

pai_status_t send_upstream(pai_fixture_ctx_t* fx, const pai_fixture_target_t* t, uint16_t gem_id,
                           const uint8_t* frame, uint32_t length) {
    if (!fx || !t || !frame || !length) return PAI_STATUS_INVALID_PARAMETER;
    static const char* const digits = "0123456789abcdef";
    std::string hex;
    for (uint32_t i = 0; i < length; ++i) {
        hex += digits[frame[i] >> 4];
        hex += digits[frame[i] & 0x0F];
    }
    return set_json(fx, VPAI_OLT_ATTR_INJECT_COMMAND,
                    R"({"kind":"onu_send_packet","pon":)" + std::to_string(t->pon_index) + R"(,"onu":)" +
                        std::to_string(t->onu_id) + R"(,"params":{"gem":)" + std::to_string(gem_id) + R"(,"frame":")" +
                        hex + R"("}})");
}

const pai_fixture_api_t kApi = {PAI_FIXTURE_VERSION, "vpai", open, close, supports, apply, send_upstream};

}  // namespace

extern "C" __attribute__((visibility("default"))) const pai_fixture_api_t* pai_fixture_get_api(void) {
    return &kApi;
}
