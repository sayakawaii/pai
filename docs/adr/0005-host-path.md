# ADR 0005: Host path - protocol traps and packet I/O

Status: accepted

## Context

An OLT runs control-plane functions on subscriber traffic: the Layer 2 DHCP
relay agent and the PPPoE intermediate agent (TR-101 3.8, 3.9; TR-156 R-128,
R-129), IGMP snooping and proxy reporting (TR-156 R-82 to R-99), 802.1X. The
standards say which functions the access node has and how they split between
OLT and ONU, not where inside the OLT a frame is classified or which software
handles it. In practice the forwarding hardware matches the protocol, lifts
the frame to a CPU queue under a rate limit, and a protocol application
handles it and may inject frames back.

Which hardware does the lifting depends on the box:

- A switch in front of the PON MACs (chassis line cards, white boxes with a
  switch ASIC and PON MACs): the switch classifies. SAI already models this
  (`HOSTIF_TRAP`: EAPOL, IGMP, DHCP_L2, DHCPv6_L2; ACL user-defined traps for
  the rest, e.g. PPPoE discovery; trap groups with policers; host interface
  packet I/O).
- A PON SoC with its own classifier and no separate switch on the subscriber
  side (the OpenOLT `trap_to_host` flow action reaches the PON chip): the PON
  side classifies.

Both need the subscriber's identity on every lifted frame: the DHCP circuit
ID and the PPPoE IA tags name the PON port, ONU and UNI (TR-156 R-125,
R-126). The PON side knows the GEM port a frame arrived on. A switch only
sees its ingress port and VLAN, which identifies the GEM port with 1:1 VLANs
but not with N:1 VLANs, where many GEM ports share the line VID.

Until now PAI left traps and packet I/O to SAI, so the OpenOLT agent
answered `OnuPacketOut`, `UplinkPacketOut` and packet indications with
UNIMPLEMENTED.

## Decision

One host-path API for applications, with two backends below it.

1. **PAI 0.4 adds the PON-side primitives** (backend A):
   - `PAI_OBJECT_TYPE_TRAP`: matches a protocol (or a custom EtherType / IP
     protocol / UDP port) in frames arriving from ONUs, scoped by its parent
     (OLT, PON port, ONU or GEM port) and optionally an outer VID; action
     trap, copy or drop; a packet-per-second limit. The most specific scope
     wins: GEM port, then ONU, PON port, OLT.
   - `PAI_NOTIFICATION_PACKET_RX`: a lifted frame as received on its GEM
     port, with the GEM port, ONU, PON port and the trap that matched.
   - `packet_send` (optional function-table member): a frame to transmit
     downstream on one GEM port, as it should appear on the PON.
   - `PAI_GEM_PORT_ATTR_INTERNAL_TAG`: a VID the PON MAC pushes as the
     outermost tag on every upstream frame of the GEM port towards the
     switch, and expects and removes downstream. Unique per PON port.
     Optional; drivers that cannot do it report it not implemented through
     `query_attr_capability`.

2. **The switch side stays SAI** (backend B): hostif traps and ACL
   user-defined traps, trap groups and policers, hostif packet I/O. PAI does
   not depend on SAI.

3. **`hostpath/` is a separate, optional component** on top of both. It
   offers protocol traps, rate limits, received packets with resolved
   identity and packet transmission to a subscriber or the uplink, and
   routes each rule to a backend:
   - Frames from subscribers: backend A when the PON driver supports traps,
     otherwise backend B.
   - Frames from the uplink (DHCP server replies, IGMP queries): backend B.
   - Identity: backend A frames carry their GEM port. For backend B the
     component maps (PON port's SAI port, VID) to the GEM port: with 1:1
     VLANs through the GEM port's flows and SAI bridge port binding, with
     N:1 VLANs through the internal tag. Without internal tag support only
     1:1 VLANs are offered on backend B.
   - UNI: neither backend sees it. Applications register which GEM port and
     VID a UNI uses (the OpenOLT flow carries `uni_id`), and the component
     adds it.

   Backend A was implemented first: vpai and its simulated ONUs exercise it end to end.
   Backend B (`pai/hostpath/sai.h`) loads a SAI library at run time and
   uses ACL user-defined traps for every rule, since one mechanism covers
   both directions and the custom matches; each rated rule gets its own
   trap group and packet policer. Frames are read and sent on per-port
   hostif netdevs. A frame read from a netdev does not say which trap
   lifted it, so the backend matches it again in software against its
   rules for that port. Only `hostpath/` sees the SAI headers (vendored in
   `third_party/sai`); PAI itself still does not depend on SAI. It is
   tested against the SAI virtual switch (`docker/Dockerfile.saivs`).

## Consequences

- The PAI / SAI split holds: PAI still describes only what happens on the
  PON (which frames of a GEM port are lifted), SAI the switch, and the
  combination lives above both.
- `pai_drv.h` grows by one object type, one notification, one optional
  function and one GEM port attribute, all appended (API 0.4).
- Capabilities differ between drivers and between backends (scopes, custom
  matches, rate limits). Requests a backend cannot honour fail with
  `NOT_SUPPORTED`; they are never widened, so a CPU is not flooded with
  frames nobody asked for.
- With both backends in one box, a subscriber rule and the uplink rules of
  the same service live on different chips. `hostpath` creates and removes
  them together and rolls back on failure.
- vpai gains a frame path to the simulated ONUs (`pkt.upstream` / `pkt.downstream`), so
  the e2e suites can run the ONOS DHCP, IGMP and 802.1X applications against
  simulated subscribers.
