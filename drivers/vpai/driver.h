// vpai - virtual PON chip implementing the PAI southbound ABI.
// SPDX-License-Identifier: Apache-2.0
//
// Deliberately written in C++17 to show that a driver only needs the C header.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <pai/drv/pai_drv.h>

#include "codec.h"
#include "omci_codec.h"
#include "phy.h"
#include "transport.h"

namespace vpai {

using Clock = std::chrono::steady_clock;

// Reranging: an operational ONU re-ranged after a protection switchover (O6).
// Tuning / TuneRanging: an NG-PON2 ONU moving to another channel termination,
// waiting for the Tuning_Control ack on the source, then for ranging on the
// target.
enum class Step { Idle, WaitAssignAck, WaitRegistration, WaitRangingAck, Active, Reranging, Tuning, TuneRanging };

struct PonObj {
    pai_object_id_t oid = 0;
    std::uint32_t index = 0;
    pai_pon_tech_t tech = PAI_PON_TECH_XGSPON;
    bool admin = false;
    pai_oper_status_t oper = PAI_OPER_STATUS_DOWN;
    pai_auth_mode_t auth = PAI_AUTH_MODE_SERIAL_NUMBER;
    bool encryption = false;
    std::uint32_t key_rotate_sec = 0;
    std::uint32_t keepalive_ms = 2000;
    std::uint32_t los_threshold = 3;
    std::uint32_t sf_threshold = 5;  // BER 10^-n
    std::uint32_t sd_threshold = 9;
    pai_object_id_t group = 0;  // protection group this port belongs to
    pai_object_id_t channel_group = 0;  // NG-PON2 channel group
    std::uint32_t channel_id = 0;
    bool trunk_fail = false;    // emulated feeder fibre cut
    std::uint8_t seq = 0;
    std::uint64_t dba_cycle = 0;
    Clock::time_point next_beacon{};
    Clock::time_point next_dba{};
    Clock::time_point next_key_rotate{};
    std::map<Sn, pai_object_id_t> by_sn;
    std::map<std::uint16_t, pai_object_id_t> by_id;
    std::map<std::uint16_t, pai_object_id_t> alloc_ids;
    std::map<std::uint16_t, pai_object_id_t> gem_ids;
    std::map<Sn, Clock::time_point> last_seen;
    std::map<Sn, Clock::time_point> discovered_at;
    std::array<std::uint64_t, 6> stats{};
    phy::Pm pm;  // all ONUs, including removed ones
};

// A binary MIB upload in progress: the driver fetches the ONU's MIB in the
// simulator's form and serves the application's upload-next requests from it.
struct OmciUpload {
    bool fetching = false;
    std::uint16_t tci = 0;  // the application's MIB upload request
    std::size_t expected = 0;
    json instances = json::array();
    std::vector<omci::Contents> chunks;
};

struct OnuObj {
    pai_object_id_t oid = 0;
    pai_object_id_t pon = 0;     // wire port (the working port under a protection group,
                                 // the current channel termination under a channel group)
    pai_object_id_t parent = 0;  // PON port, protection group or channel group
    Sn sn{};
    std::uint16_t id = 0;
    std::string password;
    bool admin = false;
    pai_onu_state_t state = PAI_ONU_STATE_O1;
    Step step = Step::Idle;
    Clock::time_point deadline{};
    int retries = 0;
    Clock::time_point last_rx{};
    Clock::time_point last_probe{};
    Clock::time_point next_probe{};
    std::uint32_t missed = 0;
    std::uint32_t eqd = 0;
    std::uint32_t power_mw = 0;
    pai_activation_fail_t last_fail = PAI_ACTIVATION_FAIL_NONE;
    bool auth_blocked = false;
    bool disabled = false;     // PAI_ONU_ATTR_DISABLED
    std::uint32_t alarms = 0;  // bit per pai_onu_alarm_t
    std::uint8_t key_index = 0;
    std::uint8_t key_seq = 0;
    std::vector<pai_object_id_t> tconts;
    std::array<std::uint64_t, 6> stats{};
    OmciUpload upload;
    phy::Pm pm;
    phy::Detector sd, sf;
    // Checking that a deactivated ONU went quiet (G.984.3 DFi): each round
    // sends Deactivate_ONU-ID and a probe on the old ONU-ID.
    struct {
        bool active = false;
        int sent = 0;
        Clock::time_point probe{};
        Clock::time_point deadline{};
    } deact;
    pai_object_id_t preferred_ct = 0;  // PAI_ONU_ATTR_CHANNEL_TERMINATION
    pai_object_id_t tune_from = 0;
    pai_object_id_t tune_to = 0;
};

struct TcontObj {
    pai_object_id_t oid = 0;
    pai_object_id_t onu = 0;
    std::uint16_t alloc = 0;
    pai_object_id_t profile = 0;
    pai_tcont_state_t state = PAI_TCONT_STATE_PENDING;
    bool ack_pending = false;
    std::uint8_t ack_seq = 0;
    Clock::time_point deadline{};
    int retries = 0;
    std::uint64_t pending_bytes = 0;
    std::uint64_t granted_total = 0;
    std::uint64_t reported_total = 0;
    std::vector<pai_object_id_t> gems;
};

struct GemObj {
    pai_object_id_t oid = 0;
    pai_object_id_t tcont = 0;
    pai_object_id_t pon = 0;  // a multicast GEM port's parent; tcont is then 0
    std::uint16_t gem_id = 0;
    pai_gem_direction_t direction = PAI_GEM_DIRECTION_BIDIRECTIONAL;
    bool encrypted = false;
    std::uint64_t sai_bridge_port = 0;
    std::uint16_t internal_tag = 0;
    std::vector<pai_object_id_t> flows;
    std::uint64_t us_bytes = 0;
    std::uint64_t us_frames = 0;  // frames on the packet path
    std::uint64_t ds_frames = 0;
    std::uint64_t ds_bytes = 0;
};

// Optical impairments of one physical ONU (VPAI_OLT_ATTR_IMPAIR).
struct Impair {
    double ber = 0;
    bool rogue = false;
    bool ignore_deactivate = false;
};

struct FlowObj {
    pai_object_id_t oid = 0;
    pai_object_id_t gem = 0;
    pai_flow_direction_t direction = PAI_FLOW_DIRECTION_UPSTREAM;
    std::uint16_t outer_vid = PAI_VLAN_ANY;
    std::uint16_t inner_vid = PAI_VLAN_ANY;
    std::uint8_t outer_pcp = PAI_PCP_ANY;
    std::uint16_t ethertype = 0;
    pai_flow_vlan_action_t action = PAI_FLOW_VLAN_ACTION_NONE;
    std::uint16_t action_vid = PAI_VLAN_ANY;
    std::uint8_t action_pcp = PAI_PCP_ANY;
    std::uint32_t priority = 0;
    bool admin = true;

    // Everything except the parent and admin state.
    bool same_rule(const FlowObj& o) const {
        return direction == o.direction && outer_vid == o.outer_vid && inner_vid == o.inner_vid &&
               outer_pcp == o.outer_pcp && ethertype == o.ethertype && action == o.action &&
               action_vid == o.action_vid && action_pcp == o.action_pcp && priority == o.priority;
    }
    bool same_classifier(const FlowObj& o) const {
        return direction == o.direction && outer_vid == o.outer_vid && inner_vid == o.inner_vid &&
               outer_pcp == o.outer_pcp && ethertype == o.ethertype && priority == o.priority;
    }
};

struct TrapObj {
    pai_object_id_t oid = 0;
    pai_object_id_t scope = 0;  // OLT, PON port, ONU or GEM port
    pai_trap_protocol_t protocol = PAI_TRAP_PROTOCOL_EAPOL;
    std::uint16_t outer_vid = PAI_VLAN_ANY;
    std::uint16_t ethertype = 0;
    std::uint8_t ip_protocol = 0;
    std::uint16_t l4_port = 0;
    pai_trap_action_t action = PAI_TRAP_ACTION_TRAP;
    std::uint32_t rate_pps = 0;
    bool admin = true;
    std::array<std::uint64_t, 3> stats{};
    double tokens = 0;
    Clock::time_point refilled{};

    bool same_match(const TrapObj& o) const {
        return scope == o.scope && protocol == o.protocol && outer_vid == o.outer_vid &&
               ethertype == o.ethertype && ip_protocol == o.ip_protocol && l4_port == o.l4_port;
    }
};

// A PON port's netdev towards the switch (switchport.cpp).
struct SwitchPort {
    int fd = -1;
    std::string name;
    std::uint64_t sent = 0, received = 0, dropped = 0;
};

struct ProfileObj {
    pai_object_id_t oid = 0;
    std::uint64_t fixed = 0;
    std::uint64_t assured = 0;
    std::uint64_t max = 0;
    pai_dba_additional_t additional = PAI_DBA_ADDITIONAL_BEST_EFFORT;
    std::uint32_t users = 0;
};

struct TrxObj {
    pai_object_id_t oid = 0;
    pai_object_id_t pon = 0;
};

// Type-B pair. ONUs live on the working port's wire index (the shared ODN);
// the protect port carries no traffic of its own.
struct GroupObj {
    pai_object_id_t oid = 0;
    pai_object_id_t working = 0;
    pai_object_id_t protect = 0;
    pai_object_id_t active = 0;
    bool revertive = true;
    std::uint32_t wtr_sec = 300;
    std::uint32_t hold_off_ms = 0;
    pai_protection_command_t command = PAI_PROTECTION_COMMAND_CLEAR;
    std::uint32_t switches = 0;
    bool holding = false;  // signal fail on the active port, hold-off running
    Clock::time_point hold_off_until{};
    Clock::time_point wtr_until{};
};

// NG-PON2 channel group: TWDM channel terminations on one ODN. The simulated
// ONUs have a single PON index, so every member port sends and receives on
// the index of the first member (the wire); a member's own index carries
// nothing. Which channel an ONU is on is the port holding its maps.
struct ChannelGroupObj {
    pai_object_id_t oid = 0;
    std::uint32_t wire = 0;
    std::vector<pai_object_id_t> cts;  // in joining order
};

struct Settings {
    std::string olt_id = "olt-1";
    std::uint32_t max_pon_ports = 16;
    int dba_cycle_ms = 500;
    int beacon_ms = 1000;
    int step_timeout_ms = 1000;
    int step_retries = 3;
    int discovery_holdoff_ms = 5000;
    std::string state_path;          // warm restart state file
    int reconcile_window_ms = 60000;  // 0 = only an explicit reconcile_end
    bool omci_binary = false;         // omci.format=g988: G.988 baseline towards the application
    bool trace = false;               // trace=1: why operational ONUs drop, on stderr
};

class Driver {
public:
    Driver() = default;
    ~Driver();

    pai_status_t init(const pai_drv_init_t* init, pai_object_id_t* olt);
    // Cold stop: deactivates every ONU so it re-registers with the next driver.
    void stop();
    // Warm stop: saves the object table and leaves ONUs operational.
    pai_status_t stop_warm();
    pai_status_t reconcile_end(std::uint32_t* removed);

    pai_status_t create(pai_object_type_t type, pai_object_id_t parent, std::uint32_t count,
                        const pai_attribute_t* attrs, pai_object_id_t* oid);
    pai_status_t remove(pai_object_id_t oid);
    pai_status_t set(pai_object_id_t oid, const pai_attribute_t* attr);
    pai_status_t get(pai_object_id_t oid, std::uint32_t count, pai_attribute_t* attrs);
    pai_status_t stats(pai_object_id_t oid, std::uint32_t count, const pai_stat_id_t* ids,
                       std::uint64_t* out);
    pai_object_type_t type_of(pai_object_id_t oid) const;
    pai_status_t capability(pai_object_type_t type, pai_attr_id_t attr, pai_attr_capability_t* cap);
    pai_status_t omci_send(pai_object_id_t onu, const std::uint8_t* data, std::uint32_t len);

    // Must be called without holding mu_.
    void flush();

private:
    struct Pending {
        pai_notification_t n{};
        std::string payload;
    };

    pai_object_id_t make_oid(pai_object_type_t type) { return (std::uint64_t{type} << 48) | ++next_oid_; }

    pai_status_t create_locked(pai_object_type_t type, pai_object_id_t parent, std::uint32_t count,
                               const pai_attribute_t* attrs, pai_object_id_t* oid);
    pai_status_t create_pon(std::uint32_t count, const pai_attribute_t* attrs, pai_object_id_t* oid);
    pai_status_t create_onu(PonObj& pon, pai_object_id_t parent, std::uint32_t count, const pai_attribute_t* attrs, pai_object_id_t* oid);
    pai_status_t create_tcont(OnuObj& onu, std::uint32_t count, const pai_attribute_t* attrs, pai_object_id_t* oid);
    pai_status_t create_gem(PonObj& pon, TcontObj* t, std::uint32_t count, const pai_attribute_t* attrs, pai_object_id_t* oid);
    pai_status_t create_profile(std::uint32_t count, const pai_attribute_t* attrs, pai_object_id_t* oid);
    pai_status_t get_one(pai_object_id_t oid, pai_attribute_t& a);
    pai_status_t set_pon(PonObj& pon, const pai_attribute_t& a);
    pai_status_t set_onu(OnuObj& onu, const pai_attribute_t& a);

    void halt();
    bool save_state(std::string& error) const;
    bool load_state(std::string& error);
    // Returns ITEM_NOT_FOUND when no unconfirmed object matches.
    pai_status_t reconcile_create(pai_object_type_t type, pai_object_id_t parent, std::uint32_t count,
                                  const pai_attribute_t* attrs, pai_object_id_t* oid);
    pai_status_t remove_locked(pai_object_id_t oid);
    // Removes `oid` and everything below it; returns the number of objects removed.
    std::uint32_t remove_tree(pai_object_id_t oid);
    std::uint32_t end_reconcile_locked();

    // Protection (protection.cpp).
    pai_status_t create_group(std::uint32_t count, const pai_attribute_t* attrs, pai_object_id_t* oid);
    pai_status_t remove_group(pai_object_id_t oid);
    pai_status_t set_group(GroupObj& g, const pai_attribute_t& a);
    pai_status_t get_group(const GroupObj& g, pai_attribute_t& a) const;
    void group_timers(GroupObj& g, Clock::time_point now);
    void switch_group(GroupObj& g, pai_object_id_t to, pai_protection_switch_reason_t why, Clock::time_point now);
    void finish_rerange(PonObj& pon, OnuObj& onu, Clock::time_point now);
    // The port an ONU created under `parent` is addressed on, or null.
    PonObj* onu_home(pai_object_id_t parent);
    bool upstream_blocked(const PonObj& wire) const;
    bool switch_pending(const PonObj& wire) const;
    bool standby(const PonObj& pon) const;
    std::uint32_t eqd_for(const OnuObj& onu) const;
    void update_oper(PonObj& pon);

    // NG-PON2 channel groups (twdm.cpp).
    pai_status_t create_channel_group(pai_object_id_t* oid);
    pai_status_t remove_channel_group(pai_object_id_t oid);
    pai_status_t get_channel_group(const ChannelGroupObj& g, pai_attribute_t& a) const;
    pai_status_t join_channel_group(PonObj& pon, std::uint32_t count, const pai_attribute_t* attrs);
    void leave_channel_group(PonObj& pon);
    std::uint32_t wire_index(const PonObj& pon) const;
    // The member ports of pon's channel group, or just pon.
    std::vector<PonObj*> group_ports(PonObj& pon);
    // The port an unknown ONU of the group is found on: the admin-up member
    // with the lowest channel ID.
    PonObj* default_ct(const ChannelGroupObj& g);
    // The port receiving upstream on `index`: null if nothing listens there.
    PonObj* rx_port(std::uint32_t index);
    // The ONU sending as `id` on rx's ODN and the port it is on.
    OnuObj* onu_rx(PonObj& rx, std::uint16_t id, PonObj*& on);
    // The port a serial number announced on rx's ODN belongs to.
    PonObj* sn_port(PonObj& rx, const Sn& sn);
    void move_onu(OnuObj& onu, PonObj& from, PonObj& to);
    pai_status_t set_channel_termination(OnuObj& onu, pai_object_id_t ct);
    void start_tuning(PonObj& from, OnuObj& onu, PonObj& to, Clock::time_point now);
    void tuning_acked(PonObj& from, OnuObj& onu, Clock::time_point now);
    void tuning_done(PonObj& to, OnuObj& onu, Clock::time_point now);
    void tuning_failed(PonObj& pon, OnuObj& onu, Clock::time_point now);
    void notify_tuned(const OnuObj& onu, pai_object_id_t from, bool success);

    // Flows (flow.cpp).
    pai_status_t parse_flow(std::uint32_t count, const pai_attribute_t* attrs, FlowObj& f) const;
    pai_status_t create_flow(GemObj& gem, std::uint32_t count, const pai_attribute_t* attrs, pai_object_id_t* oid);
    // An existing flow with the same classifier in f's scope (ONU upstream, PON downstream).
    const FlowObj* flow_conflict(const GemObj& gem, const FlowObj& f) const;
    pai_status_t remove_flow(pai_object_id_t oid);
    pai_status_t set_flow(FlowObj& f, const pai_attribute_t& a);
    pai_status_t get_flow(const FlowObj& f, pai_attribute_t& a) const;
    pai_status_t set_bridge_port(GemObj& g, std::uint64_t port);

    // Host path (hostpath.cpp).
public:
    pai_status_t packet_send(pai_object_id_t gem, const std::uint8_t* data, std::uint32_t len);

private:
    pai_status_t parse_trap(pai_object_id_t scope, std::uint32_t count, const pai_attribute_t* attrs,
                            TrapObj& t) const;
    pai_status_t create_trap(pai_object_id_t scope, std::uint32_t count, const pai_attribute_t* attrs,
                             pai_object_id_t* oid);
    pai_status_t set_trap(TrapObj& t, const pai_attribute_t& a);
    pai_status_t get_trap(const TrapObj& t, pai_attribute_t& a) const;
    bool trap_scoped(pai_object_id_t scope) const;
    pai_status_t set_internal_tag(GemObj& g, std::uint16_t tag);
    void on_packet(const std::string& text, Clock::time_point now);
    // Downstream on the GEM port as is (S-8.27), mu_ held.
    pai_status_t send_down(GemObj& gem, const std::uint8_t* data, std::uint32_t len);

    // Towards the switch (switchport.cpp).
    pai_status_t open_switch_ports();
    void close_switch_ports();
    void poll_switch_ports();
    void to_switch(std::uint32_t wire, GemObj& gem, std::vector<std::uint8_t> frame);
    void from_switch(std::uint32_t wire, SwitchPort& sp, std::vector<std::uint8_t> frame);
    // The enabled flow of `gem` in `dir` with the highest priority matching the frame.
    const FlowObj* best_flow(const GemObj& gem, pai_flow_direction_t dir, const std::vector<std::uint8_t>& frame) const;

    void worker();
    bool foreign_key(const std::string& key) const;
    void handle(const Message& m, Clock::time_point now);
    void on_ploam(const PloamFrame& f, Clock::time_point now);
    void on_serial_number(PonObj& pon, const PloamFrame& f, Clock::time_point now);
    void on_ack(PonObj& pon, OnuObj& onu, const PloamFrame& f, Clock::time_point now);
    void on_registration(PonObj& pon, OnuObj& onu, const PloamFrame& f, Clock::time_point now);
    void on_omci(const std::string& text, Clock::time_point now);
    pai_status_t omci_send_binary(PonObj& pon, OnuObj& onu, const std::uint8_t* data, std::uint32_t len);
    void omci_to_sim(PonObj& pon, OnuObj& onu, json msg);
    void omci_to_app(PonObj& pon, OnuObj& onu, std::vector<std::uint8_t> frame);
    void on_upload_part(PonObj& pon, OnuObj& onu, const json& msg);
    void on_sr(const std::string& text, Clock::time_point now);
    void on_command(const std::string& text);
    void timers(Clock::time_point now);
    void run_dba(PonObj& pon, Clock::time_point now);

    void start_activation(PonObj& pon, OnuObj& onu, Clock::time_point now);
    void send_step(PonObj& pon, OnuObj& onu, Clock::time_point now);
    void activation_failed(PonObj& pon, OnuObj& onu, pai_activation_fail_t why);
    void become_active(PonObj& pon, OnuObj& onu, Clock::time_point now);
    void lose_onu(PonObj& pon, OnuObj& onu, bool send_deactivate);
    void assign_alloc(PonObj& pon, OnuObj& onu, TcontObj& t, Clock::time_point now);
    void rotate_key(PonObj& pon, OnuObj& onu);
    // Deactivate_ONU-ID, unless the impaired ONU ignores it.
    void deactivate(PonObj& pon, OnuObj& onu);
    void set_disabled(PonObj& pon, OnuObj& onu, bool disabled);
    void start_deact_check(PonObj& pon, OnuObj& onu, Clock::time_point now);
    void deact_check(PonObj& pon, OnuObj& onu, Clock::time_point now);
    void run_phy(PonObj& pon);
    pai_status_t set_impair(const pai_u8_list_t& v);
    void set_state(OnuObj& onu, pai_onu_state_t to);
    void set_alarm(OnuObj& onu, pai_onu_alarm_t alarm, bool raised);
    void set_tcont_state(OnuObj& onu, TcontObj& t, pai_tcont_state_t s);
    void set_oper(PonObj& pon, pai_oper_status_t s);
    std::uint8_t send_ploam(PonObj& pon, std::uint16_t onu, std::uint8_t msg, const std::string& kind,
                            json data);

    PonObj* pon_by_index(std::uint32_t index);
    OnuObj* onu_on(PonObj& pon, std::uint16_t id);
    pai_object_id_t gem_pon(const GemObj& g) const {
        return g.tcont ? onus_.at(tconts_.at(g.tcont).onu).pon : g.pon;
    }
    void notify(const pai_notification_t& n, std::string payload = {});

    Settings cfg_;
    Options opts_;
    pai_object_id_t olt_oid_ = 0;
    std::uint64_t next_oid_ = 0;
    pai_notification_fn notify_fn_ = nullptr;
    void* notify_user_ = nullptr;

    std::unique_ptr<Transport> tr_;
    std::thread thread_;
    std::atomic<bool> stopping_{false};

    mutable std::mutex mu_;
    std::mutex notify_mu_;
    std::vector<Pending> pending_;

    std::unordered_map<pai_object_id_t, PonObj> pons_;
    std::unordered_map<pai_object_id_t, OnuObj> onus_;
    std::unordered_map<pai_object_id_t, TcontObj> tconts_;
    std::unordered_map<pai_object_id_t, GemObj> gems_;
    std::unordered_map<pai_object_id_t, ProfileObj> profiles_;
    std::unordered_map<pai_object_id_t, TrxObj> trxs_;
    std::unordered_map<pai_object_id_t, GroupObj> groups_;
    std::unordered_map<pai_object_id_t, ChannelGroupObj> cgroups_;
    std::unordered_map<pai_object_id_t, FlowObj> flows_;
    std::unordered_map<pai_object_id_t, TrapObj> traps_;
    std::map<std::uint64_t, pai_object_id_t> bridge_ports_;  // SAI bridge port -> GEM port
    std::map<std::uint32_t, SwitchPort> switch_ports_;       // by PON wire index

    bool warm_boot_ = false;
    bool reconciling_ = false;
    Clock::time_point reconcile_deadline_{};
    std::set<pai_object_id_t> unconfirmed_;
    std::map<Sn, Impair> impair_;
    std::uint64_t command_seq_ = 0;
    std::mt19937 rng_{42};
};

}  // namespace vpai
