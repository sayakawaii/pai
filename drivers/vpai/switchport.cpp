// SPDX-License-Identifier: Apache-2.0
// The PON MAC's side towards the switch: with `switch.netdev.<index>=<ifname>`
// a PON port hands the upstream frames of its GEM ports, after their flows
// and internal tag, to a Linux netdev, and sends the frames it reads there
// downstream on the GEM port their internal tag or a downstream flow selects
// (S-8.13, S-8.28). Without it frames no trap lifts are dropped.
#include <cerrno>
#include <cstdio>
#include <cstring>

#ifdef __linux__
#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "driver.h"
#include "util.h"

namespace vpai {
namespace {

std::uint16_t be16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] << 8 | p[1]); }

bool is_tpid(std::uint16_t t) { return t == 0x8100 || t == 0x88A8 || t == 0x9100; }

struct Tags {
    std::uint16_t outer = PAI_VLAN_UNTAGGED;
    std::uint16_t inner = PAI_VLAN_UNTAGGED;
    std::uint8_t outer_pcp = 0;
    std::uint16_t ethertype = 0;
};

Tags tags(const std::vector<std::uint8_t>& f) {
    Tags t;
    std::size_t off = 12;
    int n = 0;
    while (off + 4 <= f.size() && is_tpid(be16(&f[off]))) {
        const std::uint16_t tci = be16(&f[off + 2]);
        if (n == 0) {
            t.outer = tci & 0x0FFF;
            t.outer_pcp = static_cast<std::uint8_t>(tci >> 13);
        } else if (n == 1) {
            t.inner = tci & 0x0FFF;
        }
        ++n;
        off += 4;
    }
    if (off + 2 <= f.size()) t.ethertype = be16(&f[off]);
    return t;
}

bool flow_matches(const FlowObj& fl, const Tags& t) {
    if (!fl.admin) return false;
    if (fl.outer_vid == PAI_VLAN_UNTAGGED) {
        if (t.outer != PAI_VLAN_UNTAGGED) return false;
    } else if (fl.outer_vid != PAI_VLAN_ANY && fl.outer_vid != t.outer) {
        return false;
    }
    if (fl.inner_vid != PAI_VLAN_ANY && fl.inner_vid != t.inner) return false;
    if (fl.outer_pcp != PAI_PCP_ANY && (t.outer == PAI_VLAN_UNTAGGED || fl.outer_pcp != t.outer_pcp)) return false;
    return !fl.ethertype || fl.ethertype == t.ethertype;
}

void push_tag(std::vector<std::uint8_t>& f, std::uint16_t vid, std::uint8_t pcp) {
    const std::uint16_t tci = static_cast<std::uint16_t>((pcp & 7) << 13 | (vid & 0x0FFF));
    const std::uint8_t tag[4] = {0x81, 0x00, static_cast<std::uint8_t>(tci >> 8), static_cast<std::uint8_t>(tci)};
    f.insert(f.begin() + 12, tag, tag + 4);
}

// false when the action needs a tag the frame lacks.
bool apply(const FlowObj& fl, std::vector<std::uint8_t>& f) {
    const std::uint8_t pcp = fl.action_pcp == PAI_PCP_ANY ? 0 : fl.action_pcp;
    const bool tagged = tags(f).outer != PAI_VLAN_UNTAGGED;
    if ((fl.action == PAI_FLOW_VLAN_ACTION_POP || fl.action == PAI_FLOW_VLAN_ACTION_TRANSLATE) && !tagged)
        return false;
    switch (fl.action) {
    case PAI_FLOW_VLAN_ACTION_NONE: break;
    case PAI_FLOW_VLAN_ACTION_POP: f.erase(f.begin() + 12, f.begin() + 16); break;
    case PAI_FLOW_VLAN_ACTION_PUSH: push_tag(f, fl.action_vid, pcp); break;
    case PAI_FLOW_VLAN_ACTION_TRANSLATE:
        f[14] = static_cast<std::uint8_t>((f[14] & 0xF0) | (fl.action_vid >> 8));
        f[15] = static_cast<std::uint8_t>(fl.action_vid);
        if (fl.action_pcp != PAI_PCP_ANY) f[14] = static_cast<std::uint8_t>((f[14] & 0x1F) | (fl.action_pcp << 5));
        break;
    }
    return true;
}

}  // namespace

const FlowObj* Driver::best_flow(const GemObj& gem, pai_flow_direction_t dir,
                                 const std::vector<std::uint8_t>& frame) const {
    const Tags t = tags(frame);
    const FlowObj* best = nullptr;
    for (auto oid : gem.flows) {
        const auto& fl = flows_.at(oid);
        if (fl.direction != dir || !flow_matches(fl, t)) continue;
        if (!best || fl.priority > best->priority) best = &fl;
    }
    return best;
}

pai_status_t Driver::open_switch_ports() {
    for (const auto& [key, name] : opts_) {
        static const std::string prefix = "switch.netdev.";
        if (key.compare(0, prefix.size(), prefix) != 0) continue;
        const auto index = static_cast<std::uint32_t>(std::stoul(key.substr(prefix.size())));
#ifdef __linux__
        SwitchPort sp;
        sp.name = name;
        sp.fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, htons(ETH_P_ALL));
        sockaddr_ll sll{};
        sll.sll_family = AF_PACKET;
        sll.sll_protocol = htons(ETH_P_ALL);
        sll.sll_ifindex = static_cast<int>(if_nametoindex(name.c_str()));
        int one = 1;
        if (sp.fd < 0 || !sll.sll_ifindex || bind(sp.fd, reinterpret_cast<sockaddr*>(&sll), sizeof sll) != 0 ||
            setsockopt(sp.fd, SOL_PACKET, PACKET_AUXDATA, &one, sizeof one) != 0) {
            std::fprintf(stderr, "vpai: switch netdev %s: %s\n", name.c_str(), std::strerror(errno));
            if (sp.fd >= 0) close(sp.fd);
            close_switch_ports();
            return PAI_STATUS_FAILURE;
        }
        switch_ports_[index] = sp;
#else
        (void)index;
        std::fprintf(stderr, "vpai: switch netdevs need Linux\n");
        return PAI_STATUS_NOT_SUPPORTED;
#endif
    }
    return PAI_STATUS_SUCCESS;
}

void Driver::close_switch_ports() {
#ifdef __linux__
    for (auto& [_, sp] : switch_ports_)
        if (sp.fd >= 0) close(sp.fd);
#endif
    switch_ports_.clear();
}

void Driver::to_switch(std::uint32_t wire, GemObj& gem, std::vector<std::uint8_t> frame) {
    auto sp = switch_ports_.find(wire);
    if (sp == switch_ports_.end()) return;
    if (const auto* fl = best_flow(gem, PAI_FLOW_DIRECTION_UPSTREAM, frame)) {
        if (!apply(*fl, frame)) {
            ++sp->second.dropped;
            return;
        }
    } else if (!gem.internal_tag) {
        ++sp->second.dropped;
        return;
    }
    if (gem.internal_tag) push_tag(frame, gem.internal_tag, 0);
#ifdef __linux__
    if (::send(sp->second.fd, frame.data(), frame.size(), 0) == static_cast<ssize_t>(frame.size()))
        ++sp->second.sent;
#endif
}

void Driver::poll_switch_ports() {
#ifdef __linux__
    std::vector<std::uint8_t> buf(16384);
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(tpacket_auxdata))];
    for (auto& [wire, sp] : switch_ports_) {
        for (int burst = 0; burst < 256; ++burst) {
            sockaddr_ll from{};
            iovec iov{buf.data(), buf.size()};
            msghdr m{};
            m.msg_name = &from;
            m.msg_namelen = sizeof from;
            m.msg_iov = &iov;
            m.msg_iovlen = 1;
            m.msg_control = control;
            m.msg_controllen = sizeof control;
            const ssize_t n = recvmsg(sp.fd, &m, MSG_DONTWAIT);
            if (n < 0) break;
            if (n < 14 || from.sll_pkttype == PACKET_OUTGOING) continue;
            std::vector<std::uint8_t> frame(buf.begin(), buf.begin() + n);
            // The kernel takes the outer tag off into the auxiliary data.
            for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
                if (c->cmsg_level != SOL_PACKET || c->cmsg_type != PACKET_AUXDATA) continue;
                tpacket_auxdata aux;
                std::memcpy(&aux, CMSG_DATA(c), sizeof aux);
                if (!(aux.tp_status & TP_STATUS_VLAN_VALID)) continue;
                const std::uint16_t tpid = (aux.tp_status & TP_STATUS_VLAN_TPID_VALID) ? aux.tp_vlan_tpid : 0x8100;
                const std::uint8_t tag[4] = {static_cast<std::uint8_t>(tpid >> 8), static_cast<std::uint8_t>(tpid),
                                             static_cast<std::uint8_t>(aux.tp_vlan_tci >> 8),
                                             static_cast<std::uint8_t>(aux.tp_vlan_tci)};
                frame.insert(frame.begin() + 12, tag, tag + 4);
            }
            from_switch(wire, sp, std::move(frame));
        }
    }
#endif
}

void Driver::from_switch(std::uint32_t wire, SwitchPort& sp, std::vector<std::uint8_t> frame) {
    auto* pon = rx_port(wire);
    if (!pon) return;
    ++sp.received;
    const Tags t = tags(frame);
    GemObj* gem = nullptr;
    const FlowObj* flow = nullptr;
    if (t.outer != PAI_VLAN_UNTAGGED) {
        for (const auto& [_, oid] : pon->gem_ids) {
            auto& g = gems_.at(oid);
            if (g.internal_tag && g.internal_tag == t.outer) {
                gem = &g;
                break;
            }
        }
    }
    if (gem) {
        frame.erase(frame.begin() + 12, frame.begin() + 16);
        flow = best_flow(*gem, PAI_FLOW_DIRECTION_DOWNSTREAM, frame);
    } else {
        for (const auto& [_, oid] : pon->gem_ids) {
            auto& g = gems_.at(oid);
            if (g.internal_tag) continue;
            const auto* f = best_flow(g, PAI_FLOW_DIRECTION_DOWNSTREAM, frame);
            if (f && (!flow || f->priority > flow->priority)) {
                flow = f;
                gem = &g;
            }
        }
        if (!gem) {
            ++sp.dropped;
            return;
        }
    }
    if ((flow && !apply(*flow, frame)) || frame.size() < 14 ||
        send_down(*gem, frame.data(), static_cast<std::uint32_t>(frame.size())) != PAI_STATUS_SUCCESS)
        ++sp.dropped;
}

}  // namespace vpai
