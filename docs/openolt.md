# OpenOLT agent

`pai-openolt-agent` serves the OpenOLT gRPC API
([voltha-protos](https://github.com/opencord/voltha-protos) `openolt.proto`)
on top of any PAI driver, so VOLTHA's openolt adapter can manage a PAI chip
the way it manages any other OpenOLT OLT. It talks to PAI only through the C
API (`pai.h`); it is an ordinary PAI application.

```sh
pai-openolt-agent --listen 0.0.0.0:9191 --driver vpai \
  --config transport=kafka,olt_id=olt-1,omci.format=g988 --tech xgspon
```

| Option | Default | Meaning |
| --- | --- | --- |
| `--listen` | `0.0.0.0:9191` | gRPC address (9191 is OpenOLT's usual port) |
| `--driver` | `vpai` | PAI driver name or `.so` path |
| `--config K=V[,K=V]` | | driver configuration, repeatable |
| `--pon-ports N` | all | PON ports to create, index 0..N-1 |
| `--tech` | `xgspon` | `gpon`, `xgpon`, `xgspon`, `ngpon2`, `50gpon` |
| `--nni-ports N` | 1 | NNI ports reported (forwarding is SAI's) |
| `--device-id MAC` | derived | `DeviceInfo.device_id`; VOLTHA turns it into the logical device's datapath ID, so it must be a MAC. By default it is a locally administered MAC hashed from driver and configuration, stable across restarts |
| `--serial-number` | device ID | `DeviceInfo.device_serial_number`, the OLT's name in VOLTHA |
| `--sai-library` | | SAI library (`.so`) of the switch behind the PON ports; enables the switch side of the host path |
| `--sai-profile K=V[,K=V]` | | SAI service profile (key / value pairs the library reads at switch creation), repeatable |
| `--sai-nni I=LANE[:NETDEV]` | | NNI `I` is the SAI port with lane `LANE`, its host interface netdev `NETDEV` (default `nni<I>`), repeatable |
| `--sai-pon I=LANE[:NETDEV]` | | PON port `I` is the SAI port with lane `LANE`, its host interface netdev `NETDEV` (default `pon<I>`), repeatable |
| `--subscriber-traps pon\|switch` | `pon` if the driver has traps, else `switch` when `--sai-pon` is given | where subscriber frames (DHCP, EAPOL, ...) are lifted. `switch` gives every GEM port an internal tag (lowest free VID per PON port) and binds it, with the line VID of each upstream flow that pushes or translates a tag, to its UNI |
| `--switch-multicast` | off | replicate multicast streams in the switch (SAI L2MC) to the `--sai-pon` ports of the PON ports a group has members on; needs `--sai-nni` and `--sai-pon` |

The driver must carry G.988 binary OMCI (`PAI_OLT_ATTR_OMCI_FORMAT`); the
agent refuses to start otherwise, since OpenOLT passes OMCI through
untouched.

## Lifecycle

- At start the agent opens the driver and creates the PON ports admin-down.
- The first `EnableIndication` brings them up. Every `EnableIndication`
  stream starts with `OltIndication`, one `IntfOperIndication` per NNI and
  per PON port, then the queued indications. A newer stream replaces the
  older one; indications raised while no stream is open are kept (up to
  65536, oldest dropped).
- `DisableOlt` / `ReenableOlt` set every PON port's admin state and send
  `OltIndication` down / up.
- `Reboot` (VOLTHA's last call when an OLT device is deleted) returns the
  chip to its start state: every ONU is removed with its flows, GEM ports,
  T-CONTs and DBA profiles, the PON ports go admin-down, the open
  indication stream ends with nothing queued, and the heartbeat signature
  changes. The next `EnableIndication` starts over as on a fresh OLT.

## RPCs

| RPC | PAI |
| --- | --- |
| `GetDeviceInfo` | OLT vendor, model, driver version; one resource range for all PON ports from the PON port ID ranges (`MIN/MAX_ONU_ID`, `_ALLOC_ID`, `_GEM_ID`), each start raised to at least 1 (OpenOLT reads 0 as unset) |
| `HeartbeatCheck` | constant signature per agent run (changes on restart and `Reboot`) |
| `Reboot` | remove every ONU and its resources, PON ports admin-down (Lifecycle) |
| `EnablePonIf` / `DisablePonIf` | PON port `ADMIN_STATE` |
| `GetPonInterfaceInfo` | `ADMIN_STATE`, `OPER_STATUS` |
| `ActivateOnu` | create ONU (SN, ONU-ID, admin up); an existing ONU is set admin up |
| `DeactivateOnu` | ONU `ADMIN_STATE` false |
| `DeleteOnu` | remove its flows, GEM ports, T-CONTs, DBA profiles, then the ONU |
| `GetOnuInfo` | ONU `STATE` (O5 = ACTIVE); DISABLED when admin down or `disabled` |
| `DisableOnu` / `EnableOnu` | ONU `DISABLED` (Disable_Serial_Number; O7 while disabled), then `OnuDisabledIndication` / `OnuEnabledIndication` |
| `DisableOnuSerialNumber` / `EnableOnuSerialNumber` | the same for the ONU with that serial number on the PON interface; NOT_FOUND when no ONU object has it |
| `GetOnuStatistics` | ONU PHY counters: BIP-8, FEC codewords / corrections, OMCI and PLOAM received |
| `OmciMsgOut` | `pai_omci_send`; hex text (as VOLTHA's adapter sends it) is decoded, binary taken as is |
| `CreateTrafficSchedulers` | per upstream scheduler: a DBA profile (GIR = fixed, CIR = assured, PIR = max, kbit/s; additional BW NA = non-assured, BestEffort / Auto = best effort) and a T-CONT with the Alloc-ID. Downstream schedulers are the switch's and are accepted without action |
| `RemoveTrafficSchedulers` | remove T-CONT and profile (FAILED_PRECONDITION while GEM ports remain) |
| `CreateTrafficQueues` | per GEM port ID: a bidirectional GEM port under the tech profile instance's T-CONT, `aes_encryption` = `ENCRYPTED`. The adapter may set up a downstream flow first; GEM ports and flows that arrive before their T-CONT are kept and created with it |
| `RemoveTrafficQueues` | remove the GEM port once both directions are gone (FAILED_PRECONDITION while flows remain) |
| `GetGemPortStatistics` | GEM port counters |
| `GetAllocIdStatistics` | upstream bytes of the GEM ports on the T-CONT with that Alloc-ID |
| `GetPonPortStatistics` | PON port BIP-8 errors and bits, OMCI received and sent; frames and bytes summed over its GEM ports (rx upstream, tx downstream, multicast GEM ports included) |
| `GetNniPortStatistics` | the NNI's SAI port counters (RFC 2863 interface, RFC 2819 etherStats and frame-length buckets); UNIMPLEMENTED without `--sai-nni` |
| `CollectStatistics` | one `port_stats` indication per PON port and per NNI with a SAI port, as the two calls above report them |
| `FlowAdd` / `FlowRemove` | PAI flows on the GEM port, or host-path traps, below |
| `OnuPacketOut` | host path to the GEM port (`pai_packet_send`); NOT_FOUND for an unknown GEM port, INVALID_ARGUMENT if it belongs to another ONU |
| `UplinkPacketOut` | host path to the NNI's SAI port (its hostif netdev); NOT_FOUND for an NNI not given with `--sai-nni` |
| `PerformGroupOperation` / `DeleteGroup` | multicast group members: per PON interface its multicast GEM port (below); EPON members are UNIMPLEMENTED |

`PortStatistics.intf_id` is the adapter's port number for the interface
(NNI `1 << 24 | intf_id`, PON `2 << 28 | intf_id`), as the adapter reads it.

Not implemented (gRPC UNIMPLEMENTED): `UplinkPacketOut` and NNI statistics
without a SAI switch; `GetPonRxPower` (PAI has no OLT receive power
measurement); `GetLogicalOnuDistance*` and `GetExtValue` (PAI reports EqD
but not the zero-distance reference it is taken against); `OnuItuPonAlarmSet`.
The NNI belongs to the switch side (SAI), which PAI does not cover.

## Indications

| PAI notification | OpenOLT indication |
| --- | --- |
| `ONU_DISCOVERED` | `OnuDiscIndication` |
| `ONU_STATE_CHANGE` into / out of O5 | `OnuIndication` oper up / down |
| `ONU_ACTIVATION_FAILED` | `OnuIndication` down with `fail_reason` (timeout = ranging, auth = password) and `OnuActivationFailureIndication` |
| `OMCI_RX` | `OmciIndication` |
| `PON_STATE_CHANGE` | `IntfOperIndication` type `pon` |
| `ONU_ALARM` LOS | `OnuAlarmIndication.los_status` |
| `ONU_ALARM` DYING_GASP | `DyingGaspIndication` |
| `ONU_ALARM` ROGUE | `OnuTransmissionInterferenceWarning` (TIWi) |
| `ONU_ALARM` SUF | `OnuStartupFailureIndication` |
| `ONU_ALARM` DF | `OnuDeactivationFailureIndication` |
| `ONU_ALARM` AUTH_FAIL | `OnuActivationFailureIndication` (password) |
| `ONU_ALARM` SD / SF | `OnuSignalDegradeIndication` / `OnuSignalsFailureIndication`, with the port's threshold exponent |
| `PACKET_RX` of a trap (through the host path) | `PacketIndication` `pon`: PON, ONU, UNI, GEM port, and the trap flow's `flow_id`, `port_no` and `cookie` |
| frame lifted by an NNI trap on the SAI switch | `PacketIndication` `nni`: the NNI and the trap flow's `flow_id` and `cookie` |

Key rotation, T-CONT state, protection switch and NG-PON2 tuning
notifications have no OpenOLT counterpart and are not forwarded.

## Flows

OpenOLT flows are keyed by `(flow_id, flow_type)`: `upstream`,
`downstream` and `multicast` (below). A flow that traps to the host goes to the
host path (`hostpath/`), when the driver supports it:

- On a subscriber interface it becomes one PAI trap per GEM port (each
  p-bit's GEM port of a `replicate_flow`), scoped to the ONU, matching the
  protocol from the classifier (EAPOL, DHCPv4 / v6, IGMP, PPPoE discovery,
  ARP, CFM by EtherType, IP protocol and UDP port; anything else as a
  custom match) and the outer VID. A trap whose GEM port is not created
  yet waits for it. A classifier with no protocol is UNIMPLEMENTED.
- On the NNI it becomes an ACL user-defined trap on the NNI's SAI port
  (the same protocol match, any outer VID for OpenOLT's `o_vid` 0, even
  with `pkt_tag_type` `untagged`, which VOLTHA's adapter sets on an NNI
  trap with no VLAN criterion such as IGMP's);
  without a SAI switch it is acknowledged with nothing programmed, as is a
  subscriber trap when the driver has no host path.

Each GEM port is bound to its UNI on the host path, so a lifted frame
resolves to the subscriber. A flow with no GEM port is an NNI function:
recorded and acknowledged with nothing programmed on the PON. For the
rest:

| OpenOLT | PAI flow attribute |
| --- | --- |
| `flow_type` | `DIRECTION` |
| `classifier.pkt_tag_type` `untagged` | `MATCH_OUTER_VID` = `PAI_VLAN_UNTAGGED` |
| `classifier.o_vid` (single / double tag) | `MATCH_OUTER_VID` |
| `classifier.i_vid` (double tag) | `MATCH_INNER_VID` |
| `classifier.o_pbits` 1..7 | `MATCH_OUTER_PCP` |
| `classifier.eth_type` | `MATCH_ETHERTYPE` |
| `action.cmd.translate_outer_tag` (or add + remove) | `VLAN_ACTION` TRANSLATE, `ACTION_VID` = `action.o_vid` |
| `action.cmd.add_outer_tag` | PUSH, `ACTION_VID`, `ACTION_PCP` = `action.o_pbits` |
| `action.cmd.remove_outer_tag` | POP |
| `priority` | `PRIORITY` |
| `replicate_flow` + `pbit_to_gemport` | one PAI flow per p-bit, on that p-bit's GEM port, matching that PCP |

Inner tag operations are rejected (UNIMPLEMENTED): double tagging beyond
one outer tag operation is the switch's, as in [the SAI mapping](sai-mapping.md).
So is a `classifier.dst_mac`, except on a downstream flow with
`--subscriber-traps switch`: there the switch has already picked the GEM
port through its internal tag, and the PAI flow does not match the MAC.

### Multicast

VOLTHA's adapter gives each PON interface one multicast GEM port, the
tech profile's multicast GEM port ID, and never sends it in
`CreateTrafficQueues`. A group member is that PON interface with that
GEM port; a `multicast` flow names a group and classifies on the
multicast VLAN. The agent keeps a multicast GEM port (S-8.29) on every
PON port some group has as a member, and on it one downstream flow per
multicast flow of those groups: the flow's VLAN match and priority, and
POP (the group's `remove_outer_tag`) unless untagged. A frame matching it
goes onto the PON once for all ONUs; those configured for the GEM port
through OMCI (by the openonu adapter, from the tech profile) pass it on.
PAI flows do not match IP addresses, so groups on the same VLAN share
one flow per PON port, and an ONU filters by its multicast operations
profile. Groups, flows and GEM ports are diffed and synced after every
change: flows and GEM ports nobody needs go first. Without multicast GEM
ports in the driver (`pai_supports_multicast_gem`) groups and multicast
flows are accepted with nothing programmed.

With `--switch-multicast` the switch replicates the stream as well: every
multicast flow that classifies on a VLAN and a group address
(`classifier.dst_ip`, which VOLTHA's adapter sets from the IPv4 destination
of the ONOS flow) gives that VLAN and address an L2MC group, entered from
the flow's `network_intf_id` and sent out of the `--sai-pon` port of every
PON port the flow's group has members on ([SAI mapping](sai-mapping.md#multicast-replication-on-the-switch)).
The agent logs the switch's groups on stderr after every change, e.g.
`pai-openolt-agent: switch multicast: VLAN 4000 239.1.1.1 to PON 0;`.

## Testing

`tests/openolt/agent_test.cpp` runs the agent in-process on vpai's loopback
and drives it over gRPC the way the adapter does: indications, discovery,
activation, OMCI round trip, tech profile, flows, teardown and error codes.
Over Kafka against pai-onusim, `pai-openolt-e2e` plays the
adapter against a running agent: it activates every ONU as it is
discovered, runs OMCI MIB reset and MIB upload on each (and a full
upload-next walk on a few), provisions a tech profile (T-CONT, GEM port)
and EAPOL / upstream / downstream flows per ONU, reads statistics and
deletes everything:

```sh
CLIENT=openolt tests/e2e/run.sh   # 1024 ONUs over 16 PONs
```

With 1024 ONUs it runs in about 20 s with no OMCI retries; most of that is
the 2048 OMCI round trips through Kafka.

### VOLTHA

`CLIENT=voltha` runs VOLTHA itself (`tests/e2e/voltha/docker-compose.yml`:
etcd, rw-core, openolt adapter, openonu adapter, on the simulators' Kafka) and one
`pai-openolt-agent` per OLT, then drives it with
[voltctl](https://github.com/opencord/voltctl) (`tests/e2e/voltha/check.sh`):
create and enable each OLT, wait until VOLTHA has the OLTs active and
every ONU through the openonu adapter's OMCI bring-up, check one logical
device per OLT, the PON and NNI ports and the ONUs per OLT, then disable
and delete everything.

```sh
CLIENT=voltha OLTS=2 ONUS=128 PONS=4 VOLTCTL=voltctl tests/e2e/run.sh
```

Each ONU must reach `ACTIVE REACHABLE initial-mib-downloaded` (`ONU_DONE`
picks another state). Two OLTs with 256 ONUs get there in about 30 s and
the whole run takes about 55 s.

With `LOS=1`, before the OLTs are deleted, the simulator powers
`SIMS00000002` off. VOLTHA must publish `ONU_DYING_GASP_RAISE_EVENT` and
`ONU_LOSS_OF_SIGNAL_RAISE_EVENT` on `voltha.events` and show the ONU
`UNREACHABLE`; powered on, both `_CLEAR_EVENT`s must follow and the ONU must
be back at `ONU_DONE`.

With `ONOS=1` the stack adds ONOS (the `voltha-onos` image with the olt
and sadis apps) and ofagent, and `check.sh` goes on to subscriber
provisioning through `tests/e2e/voltha/onos.py`:

- Setup keeps only the apps the olt app needs (the others install trap
  flows VOLTHA cannot place), stops the olt app removing meters (VOLTHA's
  meter statistics count no flows, so it would remove a bandwidth
  profile's meter still in use), has it trap DHCP and IGMP on the NNI,
  and pushes sadis entries: per OLT its serial number and NNI, per UNI
  (`<ONU serial>-1`) S-tag 10 + OLT, C-tag 100 + ONU, tech profile 64, a
  `Default` bandwidth profile, and DHCP and IGMP required.
- Once ONOS sees every UNI it provisions a subscriber on each
  (`POST /onos/olt/oltapp/<device>/<port>`, 4 per second:
  `ONOS_SUBSCRIBER_PACE`). It waits for the olt app's 3 + 7 × ONUs flows
  per OLT: LLDP, DHCP and IGMP traps on the NNI; per subscriber EAPOL,
  DHCP and IGMP traps and the data path on the UNI and the NNI. VOLTHA
  places 3 + 5 × ONUs of them on each OLT and 5 on each ONU (the traps
  get the subscriber's C-tag there). Then it removes the subscribers and
  waits until only the NNI traps and each UNI's default EAPOL flow are
  left.
- Before provisioning it checks the host path end to end with ONOS's aaa
  app: an EAPOL-Start sent from the first ONU's UNI (through the
  simulator's REST API, tagged with the default EAPOL VID 4091) is lifted
  by the OLT's EAPOL trap, reaches aaa through VOLTHA as packet-in, and
  aaa's EAP-Request/Identity has to come back to that ONU through
  `OnuPacketOut`.
- With `UPLINK=1` each agent runs in the `pai-saivs` image
  (`docker/Dockerfile.saivs`) over the SAI virtual switch, its NNI a veth
  pair whose far end is a DHCP server (`tests/e2e/voltha/uplink.py`), and
  setup also keeps dhcpl2relay (relaying through the OLT's uplink) and
  hostprovider (dhcpl2relay finds the client of a reply among the hosts it
  learns; its ARP / NDP intercepts are off). A DHCPDISCOVER from the first
  ONU's UNI on the subscriber's C-tag is lifted by the UNI trap, relayed
  by dhcpl2relay through `UplinkPacketOut` to the server with S- and
  C-tag, and the server's OFFER, lifted by the NNI trap, has to come back
  to that ONU. The far end is also a multicast router, and setup keeps
  igmpproxy and the mcast service: an IGMPv2 join for 239.1.1.1 from that
  ONU's UNI is lifted by the UNI's IGMP trap, igmpproxy reports the group
  out of the NNI on its multicast VLAN (4000), and the router's IGMPv3
  general query, lifted by the NNI's IGMP trap, has to be answered with
  another report. The tech profile (`tests/e2e/voltha/tech-profile-64.json`,
  written to etcd) has a multicast GEM port, 4069, so the mcast app's group
  for the join has to reach the first OLT with that PON's multicast GEM port
  as member. Without `UPLINK` DHCP is not relayed and IGMP is never proxied
  (igmpproxy and the mcast apps are off).
- With `N1=1` as well the VLANs are N:1: every subscriber of an OLT gets
  C-tag 100 under the OLT's S-tag, and its own MAC (sadis
  `configuredMacAddress`, so ONOS's downstream flows differ). Each PON
  port is a port of the virtual switch, wired to vpai's port towards the
  switch (`switch.netdev.<index>`), and the agent runs with
  `--subscriber-traps switch --switch-multicast`. EAPOL, DHCP and IGMP are
  lifted in the switch.
  The DHCP check runs for the first ONU and the next one on the same PON
  port, and each OFFER has to come back to its own ONU. After the join the
  agent has to have given VLAN 4000 and 239.1.1.1 an L2MC group with the
  joined ONU's PON port. libsaivs keeps L2MC objects but forwards nothing
  between ports (in SONiC the kernel's bridge does), so a frame for
  239.1.1.1 on VLAN 4000 is put on that PON port's link in place of the
  replicated stream; it has to reach that ONU on GEM 4069 untagged, and no
  ONU on another PON port.

```sh
ONOS=1 CLIENT=voltha OLTS=2 ONUS=128 PONS=4 VOLTCTL=voltctl tests/e2e/run.sh
docker build -t pai-saivs -f docker/Dockerfile.saivs docker   # once, for UPLINK=1
UPLINK=1 ONOS=1 CLIENT=voltha OLTS=1 ONUS=4 PONS=2 tests/e2e/run.sh
N1=1 UPLINK=1 ONOS=1 CLIENT=voltha OLTS=1 ONUS=4 PONS=2 tests/e2e/run.sh
```

Two OLTs with 256 subscribers take about 7 minutes, 2 × 16 about 4.
Notes on the stack:

- The openonu adapter only serves vendor IDs it is told to
  (`-allowed_onu_vendors`; the compose file lists the e2e fleet's).
- Its initial MIB download starts by setting ONU2-G (G.988 9.1.2) current
  connectivity mode, so the ONU must model ONU2-G attributes 11-14; tech
  profile configuration reads ONU2-G QoS configuration flexibility.
- The adapter uses the T-CONTs, traffic schedulers and priority queues
  the ONU creates itself (G.988 9.2.3, 9.11) and sets them rather than
  creating them; `run.sh` starts the simulator fleet with
  `onu_created_qos` for this, and with `optical_avc: false`, as the
  simulator's per-cycle optical AVCs for its dashboard would flood the
  adapter with unsolicited notifications.
- The adapter creates an Ethernet frame extended PM 64-bit ME (G.988
  9.3.32.1) per UNI and direction; `voltctl device getextval
  ethernet_frame_extended_pm <onu>` reads it. The simulator counts its
  synthetic upstream load there once a T-CONT has an Alloc-ID, so
  downstream counters and those of unprovisioned ONUs stay at zero. It
  also creates a GEM port network CTP PM history data ME (9.2.13) per GEM
  port; the simulator keeps no 15-minute intervals, so it reads zero.
- rw-core queues logical port events for the SDN controller and blocks
  once 100 are pending. Without ONOS a grpcurl container
  (`change-events`) reads `ReceiveChangeEvents` in its place; without it,
  deleting a few dozen active ONUs hangs the core.
- A subscriber flow on an ONU takes several OMCI round trips, and both
  adapters handle one ONU's flows in turn; the compose file raises
  rw-core's internal and RPC timeouts so that a burst of them does not
  expire and get reverted.
- Released openonu adapters start a MIB audit timer when an ONU syncs and
  dereference the ONU's state when it fires, even if the ONU was deleted
  meanwhile, which panics the adapter. The compose file turns the audit
  off (`OPENONU_MIB_AUDIT_INTERVAL`, default `0s`); set it with an
  adapter image that checks for the deleted ONU (`VOLTHA_OPENONU_IMAGE`).
- With many ONUs of one type starting their MIB upload at once, the
  openonu adapter can fail on its shared MIB template ("Unlock of unlocked
  RWMutex") and exit; this happened in one of several 2 × 128 runs.

## PAI driver over an OpenOLT agent

The other direction: `drivers/openolt` (`libpai_drv_openolt.so`, driver name
`openolt`) is a PAI driver whose chip is an OLT running any OpenOLT agent,
BBSim or a hardware OLT's agent as well as `pai-openolt-agent`. A PAI
application then manages an existing OpenOLT OLT the way VOLTHA's openolt
adapter would, through the PAI object model.

```sh
PAI_CONFORMANCE_DRIVER=openolt PAI_CONFORMANCE_CONFIG=address=10.0.0.5:9191 \
  PAI_CONFORMANCE_FIXTURE=none pai_conformance --gtest_filter='Core.*:Flows.*:HostPath.*'
```

| Key | Default | Meaning |
| --- | --- | --- |
| `address` | `127.0.0.1:9191` | the agent's gRPC address |
| `connect_timeout_ms` | 10000 | wait for the channel at initialization |
| `rpc_timeout_ms` | 10000 | deadline of each RPC |

At initialization the driver reads `GetDeviceInfo` (technology, ONU-ID,
Alloc-ID and GEM port ranges, firmware version), opens `EnableIndication`
and disables every PON interface; a PON port object enables its interface.

| PAI | OpenOLT |
| --- | --- |
| PON port, admin state | `EnablePonIf`, `DisablePonIf`; `IntfOperIndication` |
| ONU discovered | `OnuDiscIndication` for a serial number without an ONU object, on an enabled PON port |
| ONU create, admin state, remove | `ActivateOnu`, `DeactivateOnu`, `DeleteOnu`; `OnuIndication` up is O5, down O1 (O7 when disabled) |
| ONU disabled | `DisableOnuSerialNumber`, `EnableOnuSerialNumber` |
| T-CONT with its DBA profile | `CreateTrafficSchedulers` (one upstream and one downstream scheduler, tech profile 64 and up per ONU; fixed, assured and maximum rates as GIR, CIR and PIR in kbit/s) |
| GEM port | `CreateTrafficQueues` (all p-bits); encryption change re-creates the queues |
| OMCI | `OmciMsg` (hex) and `OmciIndication` |
| ONU alarms | LOS, dying gasp, startup failure, SD, SF, rogue (transmission interference warning), deactivation failure |
| ONU statistics | `GetOnuStatistics` (BIP, FEC, PLOAM, OMCI counters); activations, LOS events and OMCI messages counted by the driver |
| GEM port statistics | `GetGemPortStatistics` |
| flow on a GEM port | `FlowAdd` / `FlowRemove`, `upstream` or `downstream`, cookie = `flow_id`; untagged, single or double tagged classifier with p-bits and EtherType; push, pop or translate the outer tag with p-bit remark; admin down removes it |
| trap (OLT, PON port, ONU or GEM port scope) | an upstream `trap_to_host` flow per PON port at priority 10000, classifying EAPOL, DHCPv4, DHCPv6, IGMP, PPPoE discovery, ARP, CFM or a custom EtherType / IP protocol / L4 port, and the outer VID; an OLT trap is placed on each PON port without a PON port trap of the same match |
| `PACKET_RX` | `PacketIndication` `pon`, resolved through the trap flow's `flow_id` to the trap, ONU and GEM port; `RATE_PPS` is policed by the driver (`RATE_DROPS`) |
| `pai_packet_send` | `OnuPacketOut` to the GEM port's ONU |

OpenOLT knows an ONU only once it is activated, so an ONU created
administratively down is kept by the driver: its T-CONTs, GEM ports,
flows and traps are created on the agent when it is set admin up.

Not supported, because OpenOLT cannot express it: registration ID
(password) authentication, key rotation control, the PON port's serial
number and PLOAM counters, the equalization delay, multicast GEM ports,
TWDM channel terminations, protection and warm restart; internal-tag
flows, a flow on an inner VID without an outer one or a PCP 0 match,
trap actions other than `TRAP` (OpenOLT has no copy or drop), MLD and ND
traps, and traps on VID 0.

`tests/openolt/driver_conformance.sh` (ctest `openolt_driver_conformance`)
runs the conformance core, flow and host-path tiers through the driver
against `pai-openolt-agent` on vpai's loopback. All of them pass except
password authentication, the PON port's PLOAM counters and the trap
`COPY` action.

`tests/openolt/bbsim.sh` runs the same tiers against
[BBSim](https://github.com/opencord/bbsim) 1.16.2, VOLTHA's OLT simulator,
in Docker (CI job `e2e`). BBSim sizes its ONU-ID, Alloc-ID and GEM port
ranges from its ONU and UNI counts, so the script gives it wider ones in a
PON port configuration file. On top of the three gaps above, BBSim does
not implement `DisableOnuSerialNumber` and answers `GetOnuStatistics` and
`GetGemPortStatistics` with empty messages, so the disabled-ONU, upstream
BIP counter and downstream frame counter tests are excluded; ten tests
pass, and the five that lift frames need a fixture that BBSim's ONUs do not
offer. Its downstream path accepts only frames it can decode (EAPOL, DHCP,
IGMP, ICMP).

The protos are vendored unmodified under `third_party/voltha-protos`.
