# PAI and SAI

PAI describes the PON side of an OLT; the Ethernet switch behind it (NNI
ports, bridging, VLAN stacking, ACLs, policers, traps) is described with
[SAI](https://github.com/opencomputeproject/SAI). An OLT application, or an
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
