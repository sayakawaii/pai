// Conformance fixture that hands every stimulus to a lab script, so a test
// bed's power relays, optical switches and attenuators can be driven by
// whatever tools the lab already has.
//
//   PAI_CONFORMANCE_FIXTURE=libpai_fixture_command.so
//   PAI_CONFORMANCE_FIXTURE_CONFIG=script=/opt/lab/pon-bed,timeout_ms=10000
//
// The script is run without a shell, once per call:
//
//   <script> actions                         prints the actions it supports,
//                                            one per line
//   <script> <action> <pon> <onu-id> <sn>    applies one; exit status 0 on success
//   <script> send-upstream <pon> <onu-id> <sn> <gem> <frame hex>
//
// <sn> is the vendor ID and eight hex digits (ABCD0000001F). Actions:
// onu-los, onu-power-off, onu-power-on, feeder-cut, feeder-restore,
// onu-signal-degrade, onu-signal-fail, onu-signal-restore, onu-rogue-start,
// onu-rogue-stop, onu-ignore-deactivate, onu-obey-deactivate, send-upstream.
// On close the fixture undoes what is still in effect with the inverse
// actions. See docs/certification.md.
// SPDX-License-Identifier: Apache-2.0
#include <pai/test/pai_fixture.h>

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <map>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern char** environ;

namespace {

using Key = std::pair<std::uint32_t, std::uint16_t>;

const char* const kNames[] = {"onu-los",
                              "onu-power-off",
                              "onu-power-on",
                              "feeder-cut",
                              "feeder-restore",
                              "onu-signal-degrade",
                              "onu-signal-fail",
                              "onu-signal-restore",
                              "onu-rogue-start",
                              "onu-rogue-stop",
                              "onu-ignore-deactivate",
                              "onu-obey-deactivate"};
constexpr const char* kSendUpstream = "send-upstream";

std::string serial_text(const pai_serial_number_t& s) {
    char buf[13];
    std::snprintf(buf, sizeof buf, "%c%c%c%c%02X%02X%02X%02X", s.vendor_id[0], s.vendor_id[1], s.vendor_id[2],
                  s.vendor_id[3], s.vssn[0], s.vssn[1], s.vssn[2], s.vssn[3]);
    return buf;
}

}  // namespace

struct pai_fixture_ctx_t {
    std::string script;
    int timeout_ms = 10000;
    std::set<std::string> actions;
    // Stimuli in effect, undone on close.
    std::map<Key, pai_fixture_target_t> powered_off, impaired, rogue, ignoring;
    std::map<std::uint32_t, pai_fixture_target_t> cut;

    // Runs the script; with `out`, collects its standard output.
    bool run(const std::vector<std::string>& args, std::string* out = nullptr) const {
        std::vector<char*> argv{const_cast<char*>(script.c_str())};
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        int pipe_fd[2] = {-1, -1};
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        if (out) {
            if (pipe(pipe_fd) != 0) return false;
            posix_spawn_file_actions_adddup2(&fa, pipe_fd[1], STDOUT_FILENO);
            posix_spawn_file_actions_addclose(&fa, pipe_fd[0]);
        }
        pid_t pid = 0;
        const int rc = posix_spawn(&pid, script.c_str(), &fa, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&fa);
        if (out) close(pipe_fd[1]);
        if (rc != 0) {
            if (out) close(pipe_fd[0]);
            return false;
        }
        if (out) {
            char buf[512];
            for (ssize_t n; (n = read(pipe_fd[0], buf, sizeof buf)) > 0;) out->append(buf, static_cast<size_t>(n));
            close(pipe_fd[0]);
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        int status = 0;
        while (waitpid(pid, &status, WNOHANG) == 0) {
            if (std::chrono::steady_clock::now() > deadline) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                std::fprintf(stderr, "pai_fixture_command: %s %s timed out\n", script.c_str(),
                             args.empty() ? "" : args[0].c_str());
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }

    pai_status_t act(const char* name, const pai_fixture_target_t& t) const {
        if (!actions.count(name)) return PAI_STATUS_NOT_SUPPORTED;
        return run({name, std::to_string(t.pon_index), std::to_string(t.onu_id), serial_text(t.serial)})
                   ? PAI_STATUS_SUCCESS
                   : PAI_STATUS_FAILURE;
    }
};

namespace {

pai_status_t open_fixture(const pai_fixture_host_t*, uint32_t count, const pai_kv_t* config, pai_fixture_ctx_t** ctx) {
    if (!ctx) return PAI_STATUS_INVALID_PARAMETER;
    auto* fx = new (std::nothrow) pai_fixture_ctx_t;
    if (!fx) return PAI_STATUS_NO_MEMORY;
    for (uint32_t i = 0; i < count; ++i) {
        const std::string key = config[i].key ? config[i].key : "", value = config[i].value ? config[i].value : "";
        if (key == "script") fx->script = value;
        else if (key == "timeout_ms") fx->timeout_ms = std::stoi(value);
    }
    std::string listed;
    if (fx->script.empty() || !fx->run({"actions"}, &listed)) {
        std::fprintf(stderr, "pai_fixture_command: set script=<path> to an executable lab script\n");
        delete fx;
        return PAI_STATUS_INVALID_PARAMETER;
    }
    for (std::size_t pos = 0; pos < listed.size();) {
        auto end = listed.find('\n', pos);
        if (end == std::string::npos) end = listed.size();
        auto name = listed.substr(pos, end - pos);
        while (!name.empty() && (name.back() == '\r' || name.back() == ' ')) name.pop_back();
        if (!name.empty()) fx->actions.insert(name);
        pos = end + 1;
    }
    *ctx = fx;
    return PAI_STATUS_SUCCESS;
}

void close_fixture(pai_fixture_ctx_t* fx) {
    if (!fx) return;
    for (const auto& [_, t] : fx->cut) fx->act("feeder-restore", t);
    for (const auto& [_, t] : fx->powered_off) fx->act("onu-power-on", t);
    for (const auto& [_, t] : fx->impaired) fx->act("onu-signal-restore", t);
    for (const auto& [_, t] : fx->rogue) fx->act("onu-rogue-stop", t);
    for (const auto& [_, t] : fx->ignoring) fx->act("onu-obey-deactivate", t);
    delete fx;
}

bool supports(pai_fixture_ctx_t* fx, pai_fixture_action_t action) {
    const auto i = static_cast<std::size_t>(action);
    return fx && i < sizeof kNames / sizeof kNames[0] && fx->actions.count(kNames[i]);
}

pai_status_t apply(pai_fixture_ctx_t* fx, pai_fixture_action_t action, const pai_fixture_target_t* t) {
    if (!fx || !t || !supports(fx, action)) return t ? PAI_STATUS_NOT_SUPPORTED : PAI_STATUS_INVALID_PARAMETER;
    const pai_status_t rc = fx->act(kNames[action], *t);
    if (rc != PAI_STATUS_SUCCESS) return rc;
    const Key onu{t->pon_index, t->onu_id};
    switch (action) {
    case PAI_FIXTURE_ONU_POWER_OFF: fx->powered_off[onu] = *t; break;
    case PAI_FIXTURE_ONU_POWER_ON: fx->powered_off.erase(onu); break;
    case PAI_FIXTURE_FEEDER_CUT: fx->cut[t->pon_index] = *t; break;
    case PAI_FIXTURE_FEEDER_RESTORE: fx->cut.erase(t->pon_index); break;
    case PAI_FIXTURE_ONU_SIGNAL_DEGRADE:
    case PAI_FIXTURE_ONU_SIGNAL_FAIL: fx->impaired[onu] = *t; break;
    case PAI_FIXTURE_ONU_SIGNAL_RESTORE: fx->impaired.erase(onu); break;
    case PAI_FIXTURE_ONU_ROGUE_START: fx->rogue[onu] = *t; break;
    case PAI_FIXTURE_ONU_ROGUE_STOP: fx->rogue.erase(onu); break;
    case PAI_FIXTURE_ONU_IGNORE_DEACTIVATE: fx->ignoring[onu] = *t; break;
    case PAI_FIXTURE_ONU_OBEY_DEACTIVATE: fx->ignoring.erase(onu); break;
    default: break;
    }
    return PAI_STATUS_SUCCESS;
}

pai_status_t send_upstream(pai_fixture_ctx_t* fx, const pai_fixture_target_t* t, uint16_t gem_id,
                           const uint8_t* frame, uint32_t length) {
    if (!fx) return PAI_STATUS_INVALID_PARAMETER;
    if (!fx->actions.count(kSendUpstream)) return PAI_STATUS_NOT_SUPPORTED;
    if (!t || !frame || !length) return PAI_STATUS_INVALID_PARAMETER;
    static const char* const digits = "0123456789abcdef";
    std::string hex;
    for (uint32_t i = 0; i < length; ++i) {
        hex += digits[frame[i] >> 4];
        hex += digits[frame[i] & 0x0F];
    }
    return fx->run({kSendUpstream, std::to_string(t->pon_index), std::to_string(t->onu_id), serial_text(t->serial),
                    std::to_string(gem_id), hex})
               ? PAI_STATUS_SUCCESS
               : PAI_STATUS_FAILURE;
}

const pai_fixture_api_t kApi = {PAI_FIXTURE_VERSION, "command", open_fixture, close_fixture, supports, apply,
                                send_upstream};

}  // namespace

extern "C" __attribute__((visibility("default"))) const pai_fixture_api_t* pai_fixture_get_api(void) {
    return &kApi;
}
