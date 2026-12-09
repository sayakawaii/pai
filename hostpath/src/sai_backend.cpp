// SPDX-License-Identifier: Apache-2.0
#include <pai/hostpath/sai.h>

extern "C" {
#include <sai.h>
}

#include <dlfcn.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace pai::hostpath {

namespace {

// The service method table has no user pointer: one SAI per process.
std::mutex g_mutex;
bool g_open = false;
std::map<std::string, std::string> g_profile;
std::map<std::string, std::string>::const_iterator g_next;

const char* profile_get_value(sai_switch_profile_id_t, const char* variable) {
    if (!variable) return nullptr;
    auto it = g_profile.find(variable);
    return it == g_profile.end() ? nullptr : it->second.c_str();
}

int profile_get_next_value(sai_switch_profile_id_t, const char** variable, const char** value) {
    if (!value) {
        g_next = g_profile.begin();
        return 0;
    }
    if (g_next == g_profile.end()) return -1;
    *variable = g_next->first.c_str();
    *value = g_next->second.c_str();
    ++g_next;
    return 0;
}

const sai_service_method_table_t g_services = {profile_get_value, profile_get_next_value};

using api_initialize_fn = sai_status_t (*)(uint64_t, const sai_service_method_table_t*);
using api_query_fn = sai_status_t (*)(sai_api_t, void**);
using api_uninitialize_fn = sai_status_t (*)();

pai_status_t to_pai(sai_status_t s) {
    switch (s) {
    case SAI_STATUS_SUCCESS: return PAI_STATUS_SUCCESS;
    case SAI_STATUS_NOT_SUPPORTED:
    case SAI_STATUS_NOT_IMPLEMENTED: return PAI_STATUS_NOT_SUPPORTED;
    case SAI_STATUS_NO_MEMORY: return PAI_STATUS_NO_MEMORY;
    case SAI_STATUS_INSUFFICIENT_RESOURCES:
    case SAI_STATUS_TABLE_FULL: return PAI_STATUS_TABLE_FULL;
    case SAI_STATUS_INVALID_PARAMETER: return PAI_STATUS_INVALID_PARAMETER;
    case SAI_STATUS_ITEM_ALREADY_EXISTS: return PAI_STATUS_ITEM_ALREADY_EXISTS;
    case SAI_STATUS_ITEM_NOT_FOUND: return PAI_STATUS_ITEM_NOT_FOUND;
    case SAI_STATUS_OBJECT_IN_USE: return PAI_STATUS_OBJECT_IN_USE;
    default:
        if (SAI_STATUS_IS_ATTR_NOT_SUPPORTED(s) || SAI_STATUS_IS_ATTR_NOT_IMPLEMENTED(s))
            return PAI_STATUS_NOT_SUPPORTED;
        if (SAI_STATUS_IS_INVALID_ATTR_VALUE(s)) return PAI_STATUS_INVALID_ATTR_VALUE;
        return PAI_STATUS_FAILURE;
    }
}

template <class T>
T* query(const SaiSwitch& sw, sai_api_t api) {
    return static_cast<T*>(sw.api(api));
}

sai_attribute_t attr(sai_attr_id_t id) {
    sai_attribute_t a{};
    a.id = id;
    return a;
}

// One ACL classifier of a protocol; -1: not matched.
struct Classifier {
    int ethertype = -1;
    int ip_protocol = -1;
    int l4_src = -1;
    int l4_dst = -1;
    int icmp6_type = -1;
};

std::vector<Classifier> classifiers(const Match& m) {
    switch (m.protocol) {
    case Protocol::Eapol: return {{.ethertype = 0x888E}};
    // Every DHCP message goes to a server or client port.
    case Protocol::Dhcpv4:
        return {{.ethertype = 0x0800, .ip_protocol = 17, .l4_dst = 67},
                {.ethertype = 0x0800, .ip_protocol = 17, .l4_dst = 68}};
    case Protocol::Dhcpv6:
        return {{.ethertype = 0x86DD, .ip_protocol = 17, .l4_dst = 546},
                {.ethertype = 0x86DD, .ip_protocol = 17, .l4_dst = 547}};
    case Protocol::Igmp: return {{.ethertype = 0x0800, .ip_protocol = 2}};
    case Protocol::Mld: {
        std::vector<Classifier> v;
        for (int t : {130, 131, 132, 143}) v.push_back({.ethertype = 0x86DD, .icmp6_type = t});
        return v;
    }
    case Protocol::PppoeDiscovery: return {{.ethertype = 0x8863}};
    case Protocol::Arp: return {{.ethertype = 0x0806}};
    case Protocol::Nd: {
        std::vector<Classifier> v;
        for (int t = 133; t <= 137; ++t) v.push_back({.ethertype = 0x86DD, .icmp6_type = t});
        return v;
    }
    case Protocol::Cfm: return {{.ethertype = 0x8902}};
    case Protocol::Custom: {
        if (!m.ethertype) return {};
        Classifier c{.ethertype = *m.ethertype};
        if (m.ip_protocol && *m.ip_protocol) c.ip_protocol = *m.ip_protocol;
        if (!m.l4_port) return {c};
        Classifier src = c, dst = c;
        src.l4_src = *m.l4_port;
        dst.l4_dst = *m.l4_port;
        return {src, dst};
    }
    }
    return {};
}

// More specific rules first, in the switch and when a lifted frame is
// matched again: a GEM port's (placed by its tags) before a PON port's.
uint32_t specificity(const Rule& r) {
    uint32_t s = 0;
    if (r.match.outer_vid != PAI_VLAN_ANY) s += 2;
    if (r.side == Side::Uplink ? r.uplink_port != kAllUplinks : r.scope != PAI_NULL_OBJECT_ID) s += 1;
    if (r.in_switch) s += 4;
    return s;
}

// VID of the second tag, PAI_VLAN_UNTAGGED if there is none.
uint16_t inner_vid(std::span<const uint8_t> f) {
    if (outer_vid(f) == PAI_VLAN_UNTAGGED || f.size() < 22) return PAI_VLAN_UNTAGGED;
    return outer_vid(f.subspan(4));
}

// Whether a frame read from a netdev is one the rule lifts.
bool lifts_frame(const Rule& r, std::span<const uint8_t> frame) {
    if (!r.in_switch) return matches(r.match, frame);
    if (outer_vid(frame) != r.in_switch->outer_vid) return false;
    if (r.in_switch->inner_vid != PAI_VLAN_ANY && inner_vid(frame) != r.in_switch->inner_vid) return false;
    Match m = r.match;
    m.outer_vid = PAI_VLAN_ANY;
    return matches(m, frame);
}

bool netdev_up(const std::string& name) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return false;
    ifreq ifr{};
    std::snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", name.c_str());
    bool ok = ioctl(s, SIOCGIFFLAGS, &ifr) == 0;
    if (ok && !(ifr.ifr_flags & IFF_UP)) {
        ifr.ifr_flags |= IFF_UP;
        ok = ioctl(s, SIOCSIFFLAGS, &ifr) == 0;
    }
    close(s);
    // The host's own IPv6 (router solicitations, MLD) would leave on the
    // port; best effort.
    std::ofstream("/proc/sys/net/ipv6/conf/" + name + "/disable_ipv6") << "1";
    return ok;
}

}  // namespace

std::unique_ptr<SaiSwitch> SaiSwitch::open(const Options& o, std::string* error) {
    auto fail = [&](std::string why) -> std::unique_ptr<SaiSwitch> {
        if (error) *error = std::move(why);
        return nullptr;
    };
    std::lock_guard lk(g_mutex);
    if (g_open) return fail("SAI is already open in this process");
    std::unique_ptr<SaiSwitch> sw(new SaiSwitch);
    sw->lib_ = dlopen(o.library.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!sw->lib_) return fail(std::string("dlopen: ") + dlerror());
    auto init = reinterpret_cast<api_initialize_fn>(dlsym(sw->lib_, "sai_api_initialize"));
    sw->query_ = dlsym(sw->lib_, "sai_api_query");
    sw->uninit_ = dlsym(sw->lib_, "sai_api_uninitialize");
    if (!init || !sw->query_) return fail(o.library + " is not a SAI library");
    g_profile = o.profile;
    g_next = g_profile.begin();
    if (auto rc = init(0, &g_services); rc != SAI_STATUS_SUCCESS)
        return fail("sai_api_initialize: " + std::to_string(rc));
    g_open = true;
    auto* api = query<sai_switch_api_t>(*sw, SAI_API_SWITCH);
    if (!api) return fail("no switch API");
    auto a = attr(SAI_SWITCH_ATTR_INIT_SWITCH);
    a.value.booldata = true;
    sai_object_id_t id = SAI_NULL_OBJECT_ID;
    if (auto rc = api->create_switch(&id, 1, &a); rc != SAI_STATUS_SUCCESS)
        return fail("create_switch: " + std::to_string(rc));
    sw->switch_ = id;
    return sw;
}

SaiSwitch::~SaiSwitch() {
    std::lock_guard lk(g_mutex);
    if (switch_) {
        if (auto* api = query<sai_switch_api_t>(*this, SAI_API_SWITCH)) api->remove_switch(switch_);
    }
    if (g_open && uninit_) reinterpret_cast<api_uninitialize_fn>(uninit_)();
    g_open = false;
    // The library stays loaded: SAI implementations keep threads and atexit
    // handlers that outlive sai_api_uninitialize.
}

void* SaiSwitch::api(int sai_api) const {
    void* table = nullptr;
    if (!query_) return nullptr;
    if (reinterpret_cast<api_query_fn>(query_)(static_cast<sai_api_t>(sai_api), &table) != SAI_STATUS_SUCCESS)
        return nullptr;
    return table;
}

std::vector<uint64_t> SaiSwitch::ports() const {
    auto* api = query<sai_switch_api_t>(*this, SAI_API_SWITCH);
    if (!api) return {};
    std::vector<sai_object_id_t> v(1024);
    auto a = attr(SAI_SWITCH_ATTR_PORT_LIST);
    a.value.objlist = {static_cast<uint32_t>(v.size()), v.data()};
    if (api->get_switch_attribute(switch_, 1, &a) != SAI_STATUS_SUCCESS) return {};
    v.resize(a.value.objlist.count);
    return {v.begin(), v.end()};
}

std::vector<uint32_t> SaiSwitch::lanes(uint64_t port) const {
    auto* api = query<sai_port_api_t>(*this, SAI_API_PORT);
    if (!api) return {};
    std::vector<uint32_t> v(16);
    auto a = attr(SAI_PORT_ATTR_HW_LANE_LIST);
    a.value.u32list = {static_cast<uint32_t>(v.size()), v.data()};
    if (api->get_port_attribute(port, 1, &a) != SAI_STATUS_SUCCESS) return {};
    v.resize(a.value.u32list.count);
    return v;
}

uint64_t SaiSwitch::port_by_lane(uint32_t lane) const {
    for (auto p : ports()) {
        const auto l = lanes(p);
        if (std::find(l.begin(), l.end(), lane) != l.end()) return p;
    }
    return 0;
}

bool SaiSwitch::port_counters(uint64_t port, PortCounters& out) const {
    auto* api = query<sai_port_api_t>(*this, SAI_API_PORT);
    if (!api || !api->get_port_stats) return false;
    out = {};
    const std::pair<sai_port_stat_t, uint64_t*> map[] = {
        {SAI_PORT_STAT_IF_IN_OCTETS, &out.in_octets},
        {SAI_PORT_STAT_IF_IN_UCAST_PKTS, &out.in_ucast},
        {SAI_PORT_STAT_IF_IN_MULTICAST_PKTS, &out.in_mcast},
        {SAI_PORT_STAT_IF_IN_BROADCAST_PKTS, &out.in_bcast},
        {SAI_PORT_STAT_IF_IN_ERRORS, &out.in_errors},
        {SAI_PORT_STAT_IF_IN_DISCARDS, &out.in_discards},
        {SAI_PORT_STAT_IF_OUT_OCTETS, &out.out_octets},
        {SAI_PORT_STAT_IF_OUT_UCAST_PKTS, &out.out_ucast},
        {SAI_PORT_STAT_IF_OUT_MULTICAST_PKTS, &out.out_mcast},
        {SAI_PORT_STAT_IF_OUT_BROADCAST_PKTS, &out.out_bcast},
        {SAI_PORT_STAT_IF_OUT_ERRORS, &out.out_errors},
        {SAI_PORT_STAT_IF_OUT_DISCARDS, &out.out_discards},
        {SAI_PORT_STAT_ETHER_STATS_CRC_ALIGN_ERRORS, &out.crc_align_errors},
        {SAI_PORT_STAT_ETHER_STATS_UNDERSIZE_PKTS, &out.undersize},
        {SAI_PORT_STAT_ETHER_STATS_OVERSIZE_PKTS, &out.oversize},
        {SAI_PORT_STAT_ETHER_IN_PKTS_64_OCTETS, &out.in_sizes[0]},
        {SAI_PORT_STAT_ETHER_IN_PKTS_65_TO_127_OCTETS, &out.in_sizes[1]},
        {SAI_PORT_STAT_ETHER_IN_PKTS_128_TO_255_OCTETS, &out.in_sizes[2]},
        {SAI_PORT_STAT_ETHER_IN_PKTS_256_TO_511_OCTETS, &out.in_sizes[3]},
        {SAI_PORT_STAT_ETHER_IN_PKTS_512_TO_1023_OCTETS, &out.in_sizes[4]},
        {SAI_PORT_STAT_ETHER_IN_PKTS_1024_TO_1518_OCTETS, &out.in_sizes[5]},
        {SAI_PORT_STAT_ETHER_IN_PKTS_1519_TO_2047_OCTETS, &out.in_sizes[6]},
        {SAI_PORT_STAT_ETHER_IN_PKTS_2048_TO_4095_OCTETS, &out.in_sizes[7]},
        {SAI_PORT_STAT_ETHER_IN_PKTS_4096_TO_9216_OCTETS, &out.in_sizes[8]},
        {SAI_PORT_STAT_ETHER_IN_PKTS_9217_TO_16383_OCTETS, &out.in_sizes[9]},
        {SAI_PORT_STAT_ETHER_OUT_PKTS_64_OCTETS, &out.out_sizes[0]},
        {SAI_PORT_STAT_ETHER_OUT_PKTS_65_TO_127_OCTETS, &out.out_sizes[1]},
        {SAI_PORT_STAT_ETHER_OUT_PKTS_128_TO_255_OCTETS, &out.out_sizes[2]},
        {SAI_PORT_STAT_ETHER_OUT_PKTS_256_TO_511_OCTETS, &out.out_sizes[3]},
        {SAI_PORT_STAT_ETHER_OUT_PKTS_512_TO_1023_OCTETS, &out.out_sizes[4]},
        {SAI_PORT_STAT_ETHER_OUT_PKTS_1024_TO_1518_OCTETS, &out.out_sizes[5]},
        {SAI_PORT_STAT_ETHER_OUT_PKTS_1519_TO_2047_OCTETS, &out.out_sizes[6]},
        {SAI_PORT_STAT_ETHER_OUT_PKTS_2048_TO_4095_OCTETS, &out.out_sizes[7]},
        {SAI_PORT_STAT_ETHER_OUT_PKTS_4096_TO_9216_OCTETS, &out.out_sizes[8]},
        {SAI_PORT_STAT_ETHER_OUT_PKTS_9217_TO_16383_OCTETS, &out.out_sizes[9]},
    };
    // One at a time: a switch rejects the whole request for one counter it
    // does not keep.
    bool any = false;
    for (const auto& [id, dst] : map) {
        const sai_stat_id_t sid = id;
        uint64_t v = 0;
        if (api->get_port_stats(port, 1, &sid, &v) == SAI_STATUS_SUCCESS) {
            *dst = v;
            any = true;
        }
    }
    return any;
}

SaiBackend::SaiBackend(SaiSwitch& sw, Config config) : sw_(sw), cfg_(std::move(config)) {}

SaiBackend::~SaiBackend() { stop(); }

bool SaiBackend::lifts(Side side) const {
    return running_ && (side == Side::Uplink ? !cfg_.uplinks.empty() : !cfg_.pon_ports.empty());
}

pai_status_t SaiBackend::open_netdev(const Port& port, Netdev& nd) {
    auto* hif = query<sai_hostif_api_t>(sw_, SAI_API_HOSTIF);
    auto* pa = query<sai_port_api_t>(sw_, SAI_API_PORT);
    if (port.netdev.empty() || port.netdev.size() >= SAI_HOSTIF_NAME_SIZE) return PAI_STATUS_INVALID_PARAMETER;
    sai_attribute_t a[4] = {attr(SAI_HOSTIF_ATTR_TYPE), attr(SAI_HOSTIF_ATTR_OBJ_ID), attr(SAI_HOSTIF_ATTR_NAME),
                            attr(SAI_HOSTIF_ATTR_OPER_STATUS)};
    a[0].value.s32 = SAI_HOSTIF_TYPE_NETDEV;
    a[1].value.oid = port.sai_port;
    std::snprintf(a[2].value.chardata, sizeof a[2].value.chardata, "%s", port.netdev.c_str());
    a[3].value.booldata = true;
    sai_object_id_t hostif = SAI_NULL_OBJECT_ID;
    if (auto rc = hif->create_hostif(&hostif, sw_.id(), 4, a); rc != SAI_STATUS_SUCCESS) return to_pai(rc);
    nd.hostif = hostif;
    nd.name = port.netdev;
    auto up = attr(SAI_PORT_ATTR_ADMIN_STATE);
    up.value.booldata = true;
    pa->set_port_attribute(port.sai_port, &up);
    if (!netdev_up(port.netdev)) return PAI_STATUS_FAILURE;
    nd.fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_ALL));
    if (nd.fd < 0) return PAI_STATUS_FAILURE;
    sockaddr_ll sll{};
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_ALL);
    sll.sll_ifindex = static_cast<int>(if_nametoindex(port.netdev.c_str()));
    int one = 1;
    if (!sll.sll_ifindex || bind(nd.fd, reinterpret_cast<sockaddr*>(&sll), sizeof sll) != 0 ||
        setsockopt(nd.fd, SOL_PACKET, PACKET_AUXDATA, &one, sizeof one) != 0)
        return PAI_STATUS_FAILURE;
    return PAI_STATUS_SUCCESS;
}

pai_status_t SaiBackend::start() {
    if (running_) return PAI_STATUS_SUCCESS;
    auto* hif = query<sai_hostif_api_t>(sw_, SAI_API_HOSTIF);
    auto* acl = query<sai_acl_api_t>(sw_, SAI_API_ACL);
    auto* pa = query<sai_port_api_t>(sw_, SAI_API_PORT);
    if (!hif || !acl || !pa || !query<sai_policer_api_t>(sw_, SAI_API_POLICER)) return PAI_STATUS_NOT_SUPPORTED;
    auto fail = [&](pai_status_t rc) {
        stop();
        return rc;
    };
    for (const auto& [index, port] : cfg_.uplinks) {
        Netdev nd;
        nd.side = Side::Uplink;
        nd.uplink = index;
        auto rc = open_netdev(port, nd);
        netdevs_.push_back(nd);
        if (rc != PAI_STATUS_SUCCESS) return fail(rc);
    }
    for (const auto& [pon, port] : cfg_.pon_ports) {
        Netdev nd;
        nd.side = Side::Subscriber;
        nd.pon_port = pon;
        auto rc = open_netdev(port, nd);
        netdevs_.push_back(nd);
        if (rc != PAI_STATUS_SUCCESS) return fail(rc);
    }
    // Trapped frames go to the netdev of the port they came in on.
    sai_attribute_t te[2] = {attr(SAI_HOSTIF_TABLE_ENTRY_ATTR_TYPE), attr(SAI_HOSTIF_TABLE_ENTRY_ATTR_CHANNEL_TYPE)};
    te[0].value.s32 = SAI_HOSTIF_TABLE_ENTRY_TYPE_WILDCARD;
    te[1].value.s32 = SAI_HOSTIF_TABLE_ENTRY_CHANNEL_TYPE_NETDEV_PHYSICAL_PORT;
    sai_object_id_t oid = SAI_NULL_OBJECT_ID;
    if (auto rc = hif->create_hostif_table_entry(&oid, sw_.id(), 2, te); rc != SAI_STATUS_SUCCESS)
        return fail(to_pai(rc));
    table_entry_ = oid;
    auto g = attr(SAI_HOSTIF_TRAP_GROUP_ATTR_QUEUE);
    g.value.u32 = cfg_.cpu_queue;
    if (auto rc = hif->create_hostif_trap_group(&oid, sw_.id(), 1, &g); rc != SAI_STATUS_SUCCESS)
        return fail(to_pai(rc));
    default_group_ = oid;
    sai_attribute_t ut[2] = {attr(SAI_HOSTIF_USER_DEFINED_TRAP_ATTR_TYPE),
                             attr(SAI_HOSTIF_USER_DEFINED_TRAP_ATTR_TRAP_GROUP)};
    ut[0].value.s32 = SAI_HOSTIF_USER_DEFINED_TRAP_TYPE_ACL;
    ut[1].value.oid = default_group_;
    if (auto rc = hif->create_hostif_user_defined_trap(&oid, sw_.id(), 2, ut); rc != SAI_STATUS_SUCCESS)
        return fail(to_pai(rc));
    default_trap_ = oid;

    std::vector<sai_attribute_t> t;
    auto stage = attr(SAI_ACL_TABLE_ATTR_ACL_STAGE);
    stage.value.s32 = SAI_ACL_STAGE_INGRESS;
    t.push_back(stage);
    int32_t bind_points[] = {SAI_ACL_BIND_POINT_TYPE_PORT};
    auto bp = attr(SAI_ACL_TABLE_ATTR_ACL_BIND_POINT_TYPE_LIST);
    bp.value.s32list = {1, bind_points};
    t.push_back(bp);
    for (auto f : {SAI_ACL_TABLE_ATTR_FIELD_ETHER_TYPE, SAI_ACL_TABLE_ATTR_FIELD_IP_PROTOCOL,
                   SAI_ACL_TABLE_ATTR_FIELD_L4_SRC_PORT, SAI_ACL_TABLE_ATTR_FIELD_L4_DST_PORT,
                   SAI_ACL_TABLE_ATTR_FIELD_ICMPV6_TYPE, SAI_ACL_TABLE_ATTR_FIELD_OUTER_VLAN_ID,
                   SAI_ACL_TABLE_ATTR_FIELD_INNER_VLAN_ID, SAI_ACL_TABLE_ATTR_FIELD_PACKET_VLAN,
                   SAI_ACL_TABLE_ATTR_FIELD_IN_PORTS}) {
        auto a = attr(f);
        a.value.booldata = true;
        t.push_back(a);
    }
    if (auto rc = acl->create_acl_table(&oid, sw_.id(), static_cast<uint32_t>(t.size()), t.data());
        rc != SAI_STATUS_SUCCESS)
        return fail(to_pai(rc));
    table_ = oid;
    auto bind = attr(SAI_PORT_ATTR_INGRESS_ACL);
    bind.value.oid = table_;
    for (const auto& [i, p] : cfg_.uplinks)
        if (auto rc = pa->set_port_attribute(p.sai_port, &bind); rc != SAI_STATUS_SUCCESS) return fail(to_pai(rc));
    for (const auto& [i, p] : cfg_.pon_ports)
        if (auto rc = pa->set_port_attribute(p.sai_port, &bind); rc != SAI_STATUS_SUCCESS) return fail(to_pai(rc));

    stop_fd_ = eventfd(0, EFD_CLOEXEC);
    if (stop_fd_ < 0) return fail(PAI_STATUS_FAILURE);
    running_ = true;
    reader_ = std::thread([this] { run(); });
    return PAI_STATUS_SUCCESS;
}

void SaiBackend::stop() {
    if (reader_.joinable()) {
        uint64_t one = 1;
        (void)::write(stop_fd_, &one, sizeof one);
        reader_.join();
    }
    running_ = false;
    if (stop_fd_ >= 0) close(stop_fd_);
    stop_fd_ = -1;
    std::lock_guard lk(m_);
    auto* hif = query<sai_hostif_api_t>(sw_, SAI_API_HOSTIF);
    auto* acl = query<sai_acl_api_t>(sw_, SAI_API_ACL);
    auto* pa = query<sai_port_api_t>(sw_, SAI_API_PORT);
    if (!hif || !acl || !pa) return;
    for (auto& [h, in] : rules_) release(in);
    rules_.clear();
    if (table_) {
        auto unbind = attr(SAI_PORT_ATTR_INGRESS_ACL);
        unbind.value.oid = SAI_NULL_OBJECT_ID;
        for (const auto& [i, p] : cfg_.uplinks) pa->set_port_attribute(p.sai_port, &unbind);
        for (const auto& [i, p] : cfg_.pon_ports) pa->set_port_attribute(p.sai_port, &unbind);
        acl->remove_acl_table(table_);
    }
    if (default_trap_) hif->remove_hostif_user_defined_trap(default_trap_);
    if (default_group_) hif->remove_hostif_trap_group(default_group_);
    if (table_entry_) hif->remove_hostif_table_entry(table_entry_);
    table_ = default_trap_ = default_group_ = table_entry_ = 0;
    for (auto& nd : netdevs_) {
        if (nd.fd >= 0) close(nd.fd);
        if (nd.hostif) hif->remove_hostif(nd.hostif);
    }
    netdevs_.clear();
}

pai_status_t SaiBackend::entries(const Rule& r, uint64_t trap, std::vector<uint64_t>& out) {
    std::vector<sai_object_id_t> ports;
    if (r.side == Side::Uplink) {
        if (r.uplink_port == kAllUplinks) {
            for (const auto& [i, p] : cfg_.uplinks) ports.push_back(p.sai_port);
        } else if (auto it = cfg_.uplinks.find(r.uplink_port); it != cfg_.uplinks.end()) {
            ports.push_back(it->second.sai_port);
        }
    } else if (r.in_switch) {
        if (auto it = cfg_.pon_ports.find(r.in_switch->pon_port); it != cfg_.pon_ports.end())
            ports.push_back(it->second.sai_port);
        // Only one tag under the internal tag is not an ACL field.
        if (r.in_switch->inner_vid == PAI_VLAN_UNTAGGED) return PAI_STATUS_NOT_SUPPORTED;
    } else if (r.scope == PAI_NULL_OBJECT_ID) {
        for (const auto& [pon, p] : cfg_.pon_ports) ports.push_back(p.sai_port);
    } else if (auto it = cfg_.pon_ports.find(r.scope); it != cfg_.pon_ports.end()) {
        ports.push_back(it->second.sai_port);
    }
    if (ports.empty()) return PAI_STATUS_NOT_SUPPORTED;
    const auto cls = classifiers(r.match);
    if (cls.empty()) return PAI_STATUS_INVALID_PARAMETER;

    auto* acl = query<sai_acl_api_t>(sw_, SAI_API_ACL);
    for (const auto& c : cls) {
        std::vector<sai_attribute_t> a;
        auto add = [&](sai_attr_id_t id) -> sai_attribute_t& {
            a.push_back(attr(id));
            return a.back();
        };
        add(SAI_ACL_ENTRY_ATTR_TABLE_ID).value.oid = table_;
        add(SAI_ACL_ENTRY_ATTR_PRIORITY).value.u32 = 100 + specificity(r);
        auto field16 = [&](sai_attr_id_t id, int v) {
            if (v < 0) return;
            auto& f = add(id).value.aclfield;
            f.enable = true;
            f.data.u16 = static_cast<uint16_t>(v);
            f.mask.u16 = 0xFFFF;
        };
        auto field8 = [&](sai_attr_id_t id, int v) {
            if (v < 0) return;
            auto& f = add(id).value.aclfield;
            f.enable = true;
            f.data.u8 = static_cast<uint8_t>(v);
            f.mask.u8 = 0xFF;
        };
        field16(SAI_ACL_ENTRY_ATTR_FIELD_ETHER_TYPE, c.ethertype);
        field8(SAI_ACL_ENTRY_ATTR_FIELD_IP_PROTOCOL, c.ip_protocol);
        field16(SAI_ACL_ENTRY_ATTR_FIELD_L4_SRC_PORT, c.l4_src);
        field16(SAI_ACL_ENTRY_ATTR_FIELD_L4_DST_PORT, c.l4_dst);
        field8(SAI_ACL_ENTRY_ATTR_FIELD_ICMPV6_TYPE, c.icmp6_type);
        auto vid = [&](sai_attr_id_t id, uint16_t v) {
            auto& f = add(id).value.aclfield;
            f.enable = true;
            f.data.u16 = v;
            f.mask.u16 = 0x0FFF;
        };
        const uint16_t outer = r.in_switch ? r.in_switch->outer_vid : r.match.outer_vid;
        if (outer == PAI_VLAN_UNTAGGED) {
            auto& f = add(SAI_ACL_ENTRY_ATTR_FIELD_PACKET_VLAN).value.aclfield;
            f.enable = true;
            f.data.s32 = SAI_PACKET_VLAN_UNTAG;
        } else if (outer != PAI_VLAN_ANY) {
            vid(SAI_ACL_ENTRY_ATTR_FIELD_OUTER_VLAN_ID, outer);
        }
        if (r.in_switch && r.in_switch->inner_vid <= 4094) vid(SAI_ACL_ENTRY_ATTR_FIELD_INNER_VLAN_ID, r.in_switch->inner_vid);
        auto& in = add(SAI_ACL_ENTRY_ATTR_FIELD_IN_PORTS).value.aclfield;
        in.enable = true;
        in.data.objlist = {static_cast<uint32_t>(ports.size()), ports.data()};
        auto& act = add(SAI_ACL_ENTRY_ATTR_ACTION_PACKET_ACTION).value.aclaction;
        act.enable = true;
        act.parameter.s32 = r.action == Action::Drop   ? SAI_PACKET_ACTION_DROP
                            : r.action == Action::Copy ? SAI_PACKET_ACTION_COPY
                                                       : SAI_PACKET_ACTION_TRAP;
        if (r.action != Action::Drop) {
            auto& ut = add(SAI_ACL_ENTRY_ATTR_ACTION_SET_USER_TRAP_ID).value.aclaction;
            ut.enable = true;
            ut.parameter.oid = trap;
        }
        sai_object_id_t e = SAI_NULL_OBJECT_ID;
        if (auto rc = acl->create_acl_entry(&e, sw_.id(), static_cast<uint32_t>(a.size()), a.data());
            rc != SAI_STATUS_SUCCESS)
            return to_pai(rc);
        out.push_back(e);
    }
    return PAI_STATUS_SUCCESS;
}

void SaiBackend::release(Installed& in) {
    auto* acl = query<sai_acl_api_t>(sw_, SAI_API_ACL);
    auto* hif = query<sai_hostif_api_t>(sw_, SAI_API_HOSTIF);
    auto* pol = query<sai_policer_api_t>(sw_, SAI_API_POLICER);
    for (auto e : in.entries) acl->remove_acl_entry(e);
    in.entries.clear();
    if (in.trap) hif->remove_hostif_user_defined_trap(in.trap);
    if (in.group) hif->remove_hostif_trap_group(in.group);
    if (in.policer) pol->remove_policer(in.policer);
    in.trap = in.group = in.policer = 0;
}

pai_status_t SaiBackend::add(const Rule& rule, uint64_t* handle) {
    if (!handle) return PAI_STATUS_INVALID_PARAMETER;
    if (!lifts(rule.side)) return PAI_STATUS_NOT_SUPPORTED;
    std::lock_guard lk(m_);
    Installed in;
    in.rule = rule;
    uint64_t trap = default_trap_;
    if (rule.rate_pps && rule.action != Action::Drop) {
        auto* hif = query<sai_hostif_api_t>(sw_, SAI_API_HOSTIF);
        auto* pol = query<sai_policer_api_t>(sw_, SAI_API_POLICER);
        sai_attribute_t p[5] = {attr(SAI_POLICER_ATTR_METER_TYPE), attr(SAI_POLICER_ATTR_MODE),
                                attr(SAI_POLICER_ATTR_CIR), attr(SAI_POLICER_ATTR_CBS),
                                attr(SAI_POLICER_ATTR_RED_PACKET_ACTION)};
        p[0].value.s32 = SAI_METER_TYPE_PACKETS;
        p[1].value.s32 = SAI_POLICER_MODE_SR_TCM;
        p[2].value.u64 = *rule.rate_pps;
        p[3].value.u64 = *rule.rate_pps;
        p[4].value.s32 = SAI_PACKET_ACTION_DROP;
        sai_object_id_t oid = SAI_NULL_OBJECT_ID;
        auto rc = pol->create_policer(&oid, sw_.id(), 5, p);
        if (rc == SAI_STATUS_SUCCESS) {
            in.policer = oid;
            sai_attribute_t g[2] = {attr(SAI_HOSTIF_TRAP_GROUP_ATTR_QUEUE), attr(SAI_HOSTIF_TRAP_GROUP_ATTR_POLICER)};
            g[0].value.u32 = cfg_.cpu_queue;
            g[1].value.oid = in.policer;
            rc = hif->create_hostif_trap_group(&oid, sw_.id(), 2, g);
        }
        if (rc == SAI_STATUS_SUCCESS) {
            in.group = oid;
            sai_attribute_t u[2] = {attr(SAI_HOSTIF_USER_DEFINED_TRAP_ATTR_TYPE),
                                    attr(SAI_HOSTIF_USER_DEFINED_TRAP_ATTR_TRAP_GROUP)};
            u[0].value.s32 = SAI_HOSTIF_USER_DEFINED_TRAP_TYPE_ACL;
            u[1].value.oid = in.group;
            rc = hif->create_hostif_user_defined_trap(&oid, sw_.id(), 2, u);
        }
        if (rc != SAI_STATUS_SUCCESS) {
            release(in);
            return to_pai(rc);
        }
        in.trap = trap = oid;
    }
    if (auto rc = entries(rule, trap, in.entries); rc != PAI_STATUS_SUCCESS) {
        release(in);
        return rc;
    }
    *handle = next_++;
    rules_.emplace(*handle, std::move(in));
    return PAI_STATUS_SUCCESS;
}

pai_status_t SaiBackend::remove(uint64_t handle) {
    std::lock_guard lk(m_);
    auto it = rules_.find(handle);
    if (it == rules_.end()) return PAI_STATUS_ITEM_NOT_FOUND;
    release(it->second);
    rules_.erase(it);
    return PAI_STATUS_SUCCESS;
}

pai_status_t SaiBackend::write(int fd, std::span<const uint8_t> frame) {
    if (frame.size() < 14) return PAI_STATUS_INVALID_PARAMETER;
    if (::send(fd, frame.data(), frame.size(), 0) != static_cast<ssize_t>(frame.size())) return PAI_STATUS_FAILURE;
    return PAI_STATUS_SUCCESS;
}

pai_status_t SaiBackend::send_to_uplink(uint32_t port, std::span<const uint8_t> frame) {
    if (!running_) return PAI_STATUS_NOT_SUPPORTED;
    for (const auto& nd : netdevs_)
        if (nd.side == Side::Uplink && nd.uplink == port) return write(nd.fd, frame);
    return PAI_STATUS_ITEM_NOT_FOUND;
}

pai_status_t SaiBackend::send_to_subscriber(const Downstream& to, std::span<const uint8_t> frame) {
    if (!running_ || frame.size() < 14) return PAI_STATUS_NOT_SUPPORTED;
    const Netdev* nd = nullptr;
    for (const auto& n : netdevs_)
        if (n.side == Side::Subscriber && n.pon_port == to.pon_port) nd = &n;
    if (!nd) return PAI_STATUS_NOT_SUPPORTED;
    std::vector<uint8_t> f(frame.begin(), frame.end());
    auto push = [&](uint16_t vid) {
        const uint8_t tag[4] = {0x81, 0x00, static_cast<uint8_t>(vid >> 8), static_cast<uint8_t>(vid)};
        f.insert(f.begin() + 12, tag, tag + 4);
    };
    if (to.line_vid > 4094 && !to.internal_tag) return PAI_STATUS_NOT_SUPPORTED;
    if (to.line_vid <= 4094) {
        const uint16_t outer = outer_vid(f);
        if (outer == PAI_VLAN_UNTAGGED || to.line_push) {
            push(to.line_vid);
        } else if (outer != to.line_vid) {
            f[14] = static_cast<uint8_t>((f[14] & 0xF0) | (to.line_vid >> 8));
            f[15] = static_cast<uint8_t>(to.line_vid);
        }
    }
    if (to.internal_tag) push(to.internal_tag);
    return write(nd->fd, f);
}

void SaiBackend::run() {
    std::vector<pollfd> fds;
    for (const auto& nd : netdevs_) fds.push_back({nd.fd, POLLIN, 0});
    fds.push_back({stop_fd_, POLLIN, 0});
    std::vector<uint8_t> buf(16384);
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(tpacket_auxdata))];
    for (;;) {
        if (poll(fds.data(), fds.size(), -1) < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (fds.back().revents) return;
        for (std::size_t i = 0; i + 1 < fds.size(); ++i) {
            if (!(fds[i].revents & POLLIN)) continue;
            sockaddr_ll from{};
            iovec iov{buf.data(), buf.size()};
            msghdr m{};
            m.msg_name = &from;
            m.msg_namelen = sizeof from;
            m.msg_iov = &iov;
            m.msg_iovlen = 1;
            m.msg_control = control;
            m.msg_controllen = sizeof control;
            const ssize_t n = recvmsg(fds[i].fd, &m, MSG_DONTWAIT);
            if (n < 14 || from.sll_pkttype == PACKET_OUTGOING) continue;
            std::vector<uint8_t> frame(buf.begin(), buf.begin() + n);
            // The kernel takes the outer tag off into the auxiliary data.
            for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
                if (c->cmsg_level != SOL_PACKET || c->cmsg_type != PACKET_AUXDATA) continue;
                tpacket_auxdata aux;
                std::memcpy(&aux, CMSG_DATA(c), sizeof aux);
                if (!(aux.tp_status & TP_STATUS_VLAN_VALID)) continue;
                const uint16_t tpid = (aux.tp_status & TP_STATUS_VLAN_TPID_VALID) ? aux.tp_vlan_tpid : 0x8100;
                const uint8_t tag[4] = {static_cast<uint8_t>(tpid >> 8), static_cast<uint8_t>(tpid),
                                        static_cast<uint8_t>(aux.tp_vlan_tci >> 8),
                                        static_cast<uint8_t>(aux.tp_vlan_tci)};
                frame.insert(frame.begin() + 12, tag, tag + 4);
            }
            received(netdevs_[i], std::move(frame));
        }
    }
}

void SaiBackend::received(const Netdev& nd, std::vector<uint8_t>&& frame) {
    Lifted l;
    {
        std::lock_guard lk(m_);
        const Installed* best = nullptr;
        uint64_t handle = 0;
        for (const auto& [h, in] : rules_) {
            const auto& r = in.rule;
            if (r.side != nd.side || r.action == Action::Drop) continue;
            if (nd.side == Side::Uplink && r.uplink_port != kAllUplinks && r.uplink_port != nd.uplink) continue;
            if (nd.side == Side::Subscriber &&
                (r.in_switch ? r.in_switch->pon_port != nd.pon_port : r.scope && r.scope != nd.pon_port))
                continue;
            if (!lifts_frame(r, frame)) continue;
            if (!best || specificity(r) > specificity(best->rule)) {
                best = &in;
                handle = h;
            }
        }
        if (!best) return;
        l.handle = handle;
    }
    l.side = nd.side;
    l.uplink_port = nd.uplink;
    l.pon_port = nd.pon_port;
    l.line_vid = outer_vid(frame);
    l.frame = std::move(frame);
    lifted(std::move(l));
}

}  // namespace pai::hostpath
