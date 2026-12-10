# PAI and SAI

PAI describes the PON side of an OLT; the Ethernet switch behind it (NNI
ports, bridging, VLAN stacking, ACLs, policers, traps) is described with
[SAI](https://github.com/opencomputeproject/SAI)'s core API. SAI's
experimental PON API is a different layer, a model of a whole managed OLT;
see [below](#sais-experimental-pon-api). An OLT application, or an
adapter that exposes the whole OLT as one SAI switch, programs both and ties
them together through two things: the PON port's SAI port and each GEM port's
SAI bridge port.

```mermaid
flowchart LR
  subgraph SAI["SAI switch"]
    NNI[port: NNI] --- BR[bridge / VLAN]
    BR --- BP1[bridge port: sub-port<br/>PON port, VID 3]
    BR --- BP2[bridge port: sub-port<br/>PON port, VID 4]
  end
  subgraph PAI["PAI (PON MAC)"]
    G1[GemPort 1025] --- F1[Flow up / down]
    G2[GemPort 1026] --- F2[Flow up / down]
  end
  BP1 -. sai_bridge_port .- G1
  BP2 -. sai_bridge_port .- G2
```

## Object correspondence

| Concern | PAI | SAI |
| --- | --- | --- |
| Chip instance | `Olt` (one `Context`) | `SAI_OBJECT_TYPE_SWITCH` |
| PON port (channel termination) | `PonPort`: activation, ranging, PLOAM, keys | `SAI_OBJECT_TYPE_PORT` on the switch side of the PON MAC |
| Subscriber service on the PON | `GemPort` + `Flow` (classifier, outer-tag operation) | `SAI_OBJECT_TYPE_BRIDGE_PORT`, type `SAI_BRIDGE_PORT_TYPE_SUB_PORT`, `PORT_ID` = PON port, `VLAN_ID` = line-side VID |
| Binding between the two | `GemPort.sai_bridge_port` | the bridge port's `sai_object_id_t` |
| Upstream bandwidth | `DbaProfile` on a `Tcont` (fixed / assured / max, additional eligibility) | none: the OLT grants upstream, it does not queue it |
| Downstream QoS | none | `SAI_OBJECT_TYPE_QUEUE`, `SCHEDULER`, `POLICER` on the PON port |
| NNI, S-tag, forwarding | none | `PORT`, `VLAN`, `VLAN_MEMBER`, `BRIDGE` |
| ACLs, protocol traps (DHCP, PPPoE, IGMP) | none | `ACL_TABLE` / `ACL_ENTRY`, `HOSTIF_TRAP` |
| Multicast | multicast GEM port on a `PonPort` (one copy per PON port) | `L2MC_GROUP` / `L2MC_ENTRY` on the multicast VLAN: copies to the PON ports with members ([below](#multicast-replication-on-the-switch)) |
| Protection | `ProtectionGroup` (Type-B, G.808.1 commands) | the PON port's SAI port follows the active PAI port |
| ONU management | OMCI channel (raw or JSON), alarms | none |

What decides the split is who owns the wire: frames inside a GEM port and
grants on the PON are the PON MAC's business, everything that has an
Ethernet port on both sides is the switch's.

## Flow and OpenOLT

An OpenOLT flow names an ONU, a UNI, an Alloc-ID, a GEM port, an NNI, a
classifier and an action. In PAI the GEM port already implies the ONU and the
Alloc-ID (through its T-CONT), so a PAI `Flow` keeps only what the PON side
needs: direction, classifier, outer-tag operation and priority. The NNI, any
second tag and trap-to-host actions are SAI objects.

| OpenOLT flow field | PAI | SAI |
| --- | --- | --- |
| `onu_id`, `alloc_id`, `gemport_id` | `GemPort` parent chain | none |
| `flow_type` upstream / downstream | `Flow.direction` | none |
| classifier `o_vid`, `i_vid`, `o_pbits`, `eth_type` | `match_outer_vid`, `match_inner_vid`, `match_outer_pcp`, `match_ethertype` | none |
| action `add_outer_tag`, `remove_outer_tag`, outer-tag translation | `vlan_action` push / pop / translate, `action_vid`, `action_pcp` | none |
| `network_intf_id` | none | NNI `PORT`, `VLAN_MEMBER` |
| action `trap_to_host` | none | `HOSTIF_TRAP` / ACL |
| `priority` | `Flow.priority` | ACL priority when the rule lives in the switch |
| UNI port on the ONU | none (OMCI, e.g. G.988 extended VLAN tagging) | none |

## Worked example: 1:1 VLAN residential service

Subscriber traffic leaves the ONU with C-VID 10. On the PON each ONU gets its
own line VID (here `2 + ONU-ID`), and the switch stacks the S-tag of the PON
port at the NNI. This is exactly what `paictl bringup` provisions.

1. SAI: create the PON port's bridge port for the ONU
   (`SAI_BRIDGE_PORT_TYPE_SUB_PORT`, `PORT_ID` = PON port, `VLAN_ID` = line
   VID) and the VLAN membership that pushes the S-tag towards the NNI.
2. PAI: on the activated ONU create the T-CONT, then the GEM port with
   `sai_bridge_port` set to the OID from step 1.
3. PAI: create two flows on the GEM port:

```cpp
const auto line_vid = static_cast<std::uint16_t>(2 + onu_id);
auto gem = tcont->create_gem_port({.gem_id = 1025, .sai_bridge_port = bridge_port_oid});
gem->create_flow({.direction = pai::FlowDirection::Upstream,
                  .match_outer_vid = 10,
                  .action = pai::VlanAction::Translate,
                  .action_vid = line_vid});
gem->create_flow({.direction = pai::FlowDirection::Downstream,
                  .match_outer_vid = line_vid,
                  .action = pai::VlanAction::Translate,
                  .action_vid = 10});
```

Tear-down runs in reverse: PAI flows, GEM port (which drops the binding),
T-CONT, then the SAI bridge port.

## Host path on the switch

When the switch lifts protocol frames (an uplink's DHCP replies and IGMP
queries always, a subscriber's when the PON MAC has no traps), `hostpath`'s
`SaiBackend` programs it ([ADR 0005](adr/0005-host-path.md)):

| Host path | SAI |
| --- | --- |
| a port's frame I/O | `HOSTIF` type `NETDEV` on the port, and one `HOSTIF_TABLE_ENTRY` `WILDCARD` with channel `NETDEV_PHYSICAL_PORT` |
| rule (protocol, optional outer VID, on one port or every port of a side) | `ACL_ENTRY` per classifier in an ingress `ACL_TABLE` bound to the ports (`PORT_ATTR_INGRESS_ACL`): EtherType, IP protocol, L4 port, ICMPv6 type, `OUTER_VLAN_ID`, `IN_PORTS`; action `PACKET_ACTION` TRAP / COPY / DROP with `USER_TRAP_ID` |
| rule on a GEM port | the same on its PON port, with `OUTER_VLAN_ID` the internal tag and `INNER_VLAN_ID` the line VID (or `OUTER_VLAN_ID` the line VID when no other GEM port of the PON port uses it) |
| priority | ACL priority grows with the rule's specificity (a VID, a port) |
| rate limit | per rule `POLICER` (`PACKETS`, `SR_TCM`, CIR = CBS = rate) on its own `HOSTIF_TRAP_GROUP` |
| send to the uplink or a subscriber | write the frame to the port's netdev; to a subscriber with its internal tag pushed, or its outer VID set to the GEM port's line VID |

The netdev does not say which trap lifted a frame, so the backend matches
the frame again against its rules for that port. A rule it cannot express
(a scope that is not one of its ports, a custom match with no EtherType) is
refused with `NOT_SUPPORTED`; it is never widened.

## Multicast replication on the switch

A multicast stream crosses the PON once per PON port, on its multicast GEM
port (S-8.29); getting it to the PON ports that have members is the
switch's job. `hostpath`'s `SaiMulticast` keeps one L2MC group per
multicast VLAN and IPv4 group address:

| Multicast | SAI |
| --- | --- |
| multicast VLAN | `VLAN` with `IPV4_MCAST_LOOKUP_KEY_TYPE` `XG` and `UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE` `NONE`: groups nobody joined are not flooded |
| the uplink the stream enters on, a PON port it leaves on | `VLAN_MEMBER` `TAGGED` on the port's `BRIDGE_PORT` (type `PORT`, in the default .1Q bridge; created if the port has none) |
| group and its PON ports | `L2MC_GROUP`, one `L2MC_GROUP_MEMBER` per PON-facing port (`L2MC_OUTPUT_ID` its bridge port) |
| (VLAN, group address) | `L2MC_ENTRY` type `XG`, `bv_id` the VLAN, `PACKET_ACTION` `FORWARD`, `OUTPUT_GROUP_ID` the group |

It syncs to a wanted set: entries, members and VLANs no longer wanted go
first, then new ones come. Before a VLAN member or VLAN is removed, the
dynamic FDB entries learnt there are flushed (`flush_fdb_entries` by VLAN and
bridge port), since they hold it. A VLAN with that ID created by anyone else
is refused. The OpenOLT agent derives the set from multicast flows and
groups ([OpenOLT](openolt.md#multicast)).

## Rules

- `sai_bridge_port` is opaque to the PAI driver, unique per OLT, and 0 means
  "not bound". The driver neither creates nor checks SAI objects.
- Upstream classifiers are unique per ONU and downstream classifiers per PON
  port, for the same priority. Different priorities may overlap; the higher
  one matches first.
- A flow's classifier and action are create-only; change them by creating the
  new flow and removing the old one. Only `admin_state` is settable.
- After a warm restart the application replays flows like any other object;
  identical rules get their old IDs back, and a rule with the same classifier
  but a different action replaces the restored one.

## SAI's experimental PON API

SAI 1.19 adds an experimental extension API, `SAI_API_PON`
(`experimental/saiexperimentalpon.h`, `third_party/sai`). It models a whole
managed OLT: a controller, OLT interfaces, ONUs, services with their T-CONTs
and GEM ports, protection groups, firmware, and ONU configuration as objects
modelled on G.988 managed entities, which the implementation turns into OMCI
itself. Configuration, state and counters are separate object types, and
objects refer to each other by name or serial number rather than by object
ID. There is no PON switch type, and no attribute ties a PON object to a SAI
port or bridge port.

That is the level of an OLT management system, above PAI, not the level of
a PON MAC:

| Concern | PAI | SAI experimental PON |
| --- | --- | --- |
| Scope | one PON MAC chip | an OLT with its ONUs and their services |
| Hierarchy | parent object ID on create, removal rules | flat objects joined by name |
| ONU activation | state machine, discovery and activation events, authentication mode | ONU state read back |
| OMCI | raw channel per ONU, owned by the application | owned by the implementation, configured through profile objects |
| Technology | GPON, XG-PON, XGS-PON, NG-PON2 per PON port, TWDM channels | not modelled |
| Events | typed notifications (ONU, alarms, protection, packets) | one generic state-change notification |
| Protection | Type-B within the chip, G.808.1 commands | between OLTs |
| Switch binding | PON port's SAI port, GEM port's SAI bridge port | none |
| Host path | traps, lifted and injected frames | one `HOSTIF` trap type for PON control traffic |

So the two stack rather than compete: an implementation of the SAI PON API
can run on PAI for the PON MAC (activation, T-CONTs, GEM ports, DBA, the OMCI
channel) with an OMCI engine of its own on top, and on SAI's core API for the
switch. The other way round does not work; the PON API has no discovery,
raw OMCI, technology or per-ONU alarms for PAI to drive.

### A prototype on PAI

`adapters/sai_pon` builds `libpai-sai-pon`, a SAI library (`sai_api_initialize`,
`sai_api_query`, ...) that implements the core of `SAI_API_PON` on the
northbound C API, to try the stacking above. Its method table is generated
from the vendored header at build time, so every entry exists; the ones
below are implemented and every other returns `SAI_STATUS_NOT_IMPLEMENTED`.

| SAI PON object | PAI | Notes |
| --- | --- | --- |
| `PON_CONTROLLER` | none | attributes stored; `ALLOW_UNPROVISIONED_ONUS` must stay false |
| `PON_OLT_INTF` | PON port | `PORT_ID`: the PON port index in decimal; `PON_ENABLE`: `admin_state`; `ENCRYPTION`: `encryption` (downstream and bidirectional alike, broadcast not supported); `ENCRYPTION_KEY_TIME`: `key_rotate_sec`; settings PAI has no counterpart for accept only their default |
| `PON_OLT_INTF_ONU` | ONU | `ONU_SERIAL_NUMBER`: vendor ID and VSSN in hex, e.g. `ABCD0000002A`; `DISABLE`: `disabled` |
| `PON_OLT_INTF_ONU_SERVICE_TCONT` | T-CONT | one best-effort DBA profile for all, its maximum from the profile |
| `PON_OLT_INTF_ONU_SERVICE_GEMPORT` | GEM port | `TCONT_REF`: the Alloc-ID of a T-CONT of the same ONU; encrypted when its interface is |
| `PON_OLT_INTF_STATE` | PON port, read back | `LOSS_OF_SIGNAL`: enabled and operationally down; `PROTECTION_ROLE` unknown |
| `PON_OLT_INTF_ONU_STATE`, `..._OPERATIONAL_STATE` | ONU, read back | `OPERATIONAL_STATE`: the activation state number, 5 for O5 |
| `..._TCONT_STATE`, `..._GEMPORT_STATE` | T-CONT, GEM port, read back | |

Objects are joined by name as the API intends: an ONU names its OLT
interface, a T-CONT or GEM port its interface and ONU serial number, and
each must exist when the object is created; removal goes from the GEM ports
up. The library creates one state object per configuration object (two per
ONU), reports their creation, changes and removal through
`SAI_SWITCH_ATTR_PON_STATE_CHANGE_NOTIFY` from its own thread, and lists
them through `sai_get_object_key`.

Of `SAI_API_SWITCH` there are create, remove, set and get. Creating the
switch opens the driver; its profile keys are `PAI_DRIVER` (default
`vpai`), `PAI_CONFIG` (driver configuration, `key=value,key=value`),
`PAI_PON_TECH` (`gpon`, `xgpon`, `xgspon` (default), `ngpon2`, `50gpon`) and
`PAI_DBA_MAX_BPS` (default 1000000000). The header leaves the meaning of
several attributes open (`PORT_ID`, `TCONT_REF`, `OPERATIONAL_STATE`); the
readings above are this prototype's. `tests/sai_pon` runs an ONU to O5 with
a T-CONT and a GEM port through the method tables, on vpai's loopback.

What the prototype leaves out is what the API does above a PON MAC: the
OMCI side (`PON_ONU*`, service configuration profiles, firmware), SLA
profiles, protection groups, networks and counters.

PAI keeps its own names and model while that API is experimental. What would
let the two meet cleanly is on SAI's side: object-ID references between PON
objects, a link from PON and GEM port objects to SAI ports and bridge ports,
a technology attribute, and typed discovery and alarm notifications.
