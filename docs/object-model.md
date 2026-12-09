# PAI object model (API 0.4)

Every object has a type, a 64-bit object ID assigned by the driver, a parent,
and attributes. Attribute flags follow SAI:

| Flag | Meaning |
| --- | --- |
| MC | mandatory on create |
| CO | create only (cannot be set later) |
| CS | create and set |
| RO | read only |

The authoritative table is `src/core/metadata.cpp`; the C identifiers live in
`include/pai/drv/pai_drv.h`.

```mermaid
flowchart TB
  OLT --> PON["PonPort (channel termination)"]
  OLT --> PROF[DbaProfile]
  OLT --> PG[ProtectionGroup]
  PG -.working / protect.-> PON
  PG --> ONU
  OLT --> CG[ChannelGroup]
  CG -.members.-> PON
  CG --> ONU
  PON --> ONU
  PON --> TRX[Transceiver]
  ONU --> TC["Tcont (Alloc-ID)"]
  TC --> GEM[GemPort]
  TC -.uses.-> PROF
  GEM --> FLOW[Flow]
  OLT & PON & ONU & GEM -.scope.-> TRAP[Trap]
```

## Olt (implicit, created by `initialize`)

| Attribute | Type | Flags | Notes |
| --- | --- | --- | --- |
| vendor | chardata | RO | |
| model | chardata | RO | |
| max_pon_ports | u32 | RO | |
| omci_format | u32 | RO | `G988_BINARY` (G.988 message, spec S-10.2) or `JSON` (the simulator's envelope); vpai selects with `omci.format` |
| driver_version | chardata | RO | |
| warm_boot | bool | RO | 0.2: this instance restored saved state |
| reconciling | bool | RO | 0.2: restored objects not yet confirmed by a replayed create |

## PonPort

Parent: OLT. One per channel termination (per wavelength pair for NG-PON2).

| Attribute | Type | Flags | Notes |
| --- | --- | --- | --- |
| index | u32 | MC, CO | physical port index |
| tech | u32 | MC, CO | GPON, XG-PON, XGS-PON, NG-PON2, 50G-PON; EPON values reserved |
| admin_state | bool | CS | enabling starts discovery |
| oper_status | u32 | RO | |
| auth_mode | u32 | CS | serial number only, or serial number + password (Registration) |
| encryption | bool | CS | run key exchange when ONUs activate |
| key_rotate_sec | u32 | CS | 0 = no periodic rotation |
| keepalive_ms | u32 | CS | ONU liveness probe period |
| los_threshold | u32 | CS | missed probes before LOS |
| onu_count | u32 | RO | |
| min/max_onu_id, min/max_alloc_id, min/max_gem_id | u16 | RO | technology ranges |
| sf_threshold | u32 | CS | 0.3: SF at upstream BER 10^-n, 3..8, default 5 |
| sd_threshold | u32 | CS | 0.3: SD at upstream BER 10^-n, 4..10, default 9, above sf_threshold |
| channel_group | oid | CO | 0.3: NG-PON2 channel group the port is a channel termination of |
| channel_id | u32 | CO | 0.3: TWDM channel 0..15, unique in the group; required with channel_group |

Stats: ds_ploam_tx, us_ploam_rx, sn_rx, omci_tx, omci_rx, dba_cycles; 0.3: us_bits,
us_fec_codewords, us_fec_corrected_codewords, us_fec_uncorrectable_codewords,
us_bip_errors (G-PON), us_hec_errors, summed over the port's ONUs.

## Onu

Parent: PonPort. Created by the application, usually in reaction to
`OnuDiscovered`. Pre-provisioning (creating an ONU before it is seen) is
allowed.

| Attribute | Type | Flags | Notes |
| --- | --- | --- | --- |
| pon_port | oid | RO | the parent: PON port, protection group or channel group |
| serial_number | sn | MC, CO | unique per OLT |
| onu_id | u16 | MC, CO | unique per PON; 0..253 GPON, 0..1020 XG(S)-PON / NG-PON2 |
| password | chardata | CS | Registration ID when auth_mode = password |
| admin_state | bool | CS | up = activate, down = Deactivate_ONU-ID |
| state | u32 | RO | O1..O9 per G.9807.1 |
| eqd | u32 | RO | assigned equalization delay |
| omcc_gem_id | u16 | RO | OMCC port, equals the ONU-ID in XG(S)-PON |
| power_mw | u32 | RO | last Power_Consumption_Report |
| last_fail | u32 | RO | last activation failure reason |
| channel_termination | oid | CS | 0.3, channel group only: member port to tune the ONU to; 0 = none |
| active_channel_termination | oid | RO | 0.3: the port the ONU is on |
| disabled | bool | CS | 0.6: true = serial number denied upstream access (Disable_Serial_Number), ONU in O7 |

Stats: activations, los_events, omci_tx, omci_rx, ploam_rx, key_rotations; 0.3
upstream PHY: us_bits, fec_codewords, fec_corrected_codewords,
fec_uncorrectable_codewords, fec_corrected_symbols, bip_errors (G-PON),
hec_errors.

## Tcont

Parent: Onu.

| Attribute | Type | Flags | Notes |
| --- | --- | --- | --- |
| onu | oid | RO | |
| alloc_id | u16 | MC, CO | unique per PON; 256..4095 GPON, 1024..16383 otherwise |
| dba_profile | oid | MC, CS | |
| state | u32 | RO | pending until the ONU acknowledges Assign_Alloc-ID |

Stats: granted_bytes, reported_bytes.

## GemPort

Parent: Tcont, or PonPort for a multicast GEM port (0.5, optional):
downstream-only, sent once to every ONU of the PON port, with the ONUs that
receive it configured through OMCI.

| Attribute | Type | Flags | Notes |
| --- | --- | --- | --- |
| tcont | oid | RO | null for a multicast GEM port |
| gem_id | u16 | MC, CO | unique per PON; 256..4094 GPON, 1024..65534 otherwise |
| direction | u32 | CO | bidirectional or downstream-only (multicast) |
| encrypted | bool | CS | |
| sai_bridge_port | u64 | CS | 0.2: SAI bridge port OID for this GEM port, 0 = none; opaque, unique per OLT |
| internal_tag | u16 | CS | 0.4, optional: VID the PON MAC pushes upstream towards the switch and removes downstream, 0 = none; unique per PON port |

Stats: us_frames, us_bytes, ds_frames, ds_bytes, key_errors (0.3).

## DbaProfile

Parent: OLT. Traffic descriptor shared by T-CONTs.

| Attribute | Type | Flags | Notes |
| --- | --- | --- | --- |
| fixed_bps | u64 | CS | |
| assured_bps | u64 | CS | |
| max_bps | u64 | CS | must be ≥ fixed + assured |
| additional | u32 | CS | none, non-assured, best-effort |

A profile in use by a T-CONT cannot be removed (`OBJECT_IN_USE`).

## Transceiver

Parent: PonPort. Read-only DDM values (temperature, voltage, tx_bias,
tx_power).

## ProtectionGroup (0.2)

Parent: OLT. A Type-B pair of PON ports; see design.md, "Type-B protection".

| Attribute | Type | Flags | Notes |
| --- | --- | --- | --- |
| working_port | oid | MC CO | idle PON port (no ONUs), not in another group |
| protect_port | oid | MC CO | same technology as the working port |
| revertive | bool | CS | default true |
| wtr_sec | u32 | CS | wait-to-restore, default 300 |
| hold_off_ms | u32 | CS | default 0 |
| active_port | oid | RO | |
| command | u32 | CS | `CLEAR`, `LOCKOUT`, `FORCED_SWITCH`, `MANUAL_SWITCH` (G.808.1) |
| switch_count | u32 | RO | |

ONUs created under a group report the group as their `pon_port`.

## ChannelGroup (0.3)

Parent: OLT. NG-PON2 TWDM channel terminations on one ODN; see design.md,
"NG-PON2 channel groups". Member PON ports name the group at creation.

| Attribute | Type | Flags | Notes |
| --- | --- | --- | --- |
| port_count | u32 | RO | member PON ports |
| onu_count | u32 | RO | |

ONUs are created under the group; ONU-IDs, Alloc-IDs and GEM port IDs are
unique across it.

## Flow (0.2)

Parent: GemPort. An IEEE 802.1Q classifier and outer-tag operation; see
[sai-mapping.md](sai-mapping.md).

| Attribute | Type | Flags | Notes |
| --- | --- | --- | --- |
| gem_port | oid | RO | |
| direction | u32 | MC, CO | upstream or downstream; no upstream on a downstream-only GEM port |
| match_outer_vid | u16 | CO | 0..4094, `PAI_VLAN_ANY` (default) or `PAI_VLAN_UNTAGGED` |
| match_inner_vid | u16 | CO | 0..4094 or `PAI_VLAN_ANY`; must be any for untagged frames |
| match_outer_pcp | u8 | CO | 0..7 or `PAI_PCP_ANY` |
| match_ethertype | u16 | CO | ≥ 0x0600, 0 = any |
| vlan_action | u32 | CO | none, push, pop, translate; no pop or translate on untagged frames |
| action_vid | u16 | CO | required by push and translate, rejected otherwise |
| action_pcp | u8 | CO | 0..7, `PAI_PCP_ANY` = 0 |
| priority | u32 | CO | higher matches first |
| admin_state | bool | CS | default true |

Classifier (direction, match fields, priority) is unique per ONU for upstream
and per PON port for downstream (`ITEM_ALREADY_EXISTS`).

## Trap (0.4)

Parent: OLT, PonPort, Onu or GemPort, the scope. Lifts frames arriving from
ONUs to the host as PACKET_RX; see [ADR 0005](adr/0005-host-path.md) and
spec S-8.25.

| Attribute | Type | Flags | Notes |
| --- | --- | --- | --- |
| scope | oid | RO | the parent |
| protocol | u32 | MC, CO | EAPOL, DHCPv4, DHCPv6, IGMP, MLD, PPPoE discovery, ARP, ND, CFM, custom |
| match_outer_vid | u16 | CO | 0..4094, `PAI_VLAN_ANY` (default) or `PAI_VLAN_UNTAGGED` |
| match_ethertype | u16 | CO | custom only, mandatory there; ≥ 0x0600 |
| match_ip_protocol | u8 | CO | custom only, 0 = any |
| match_l4_port | u16 | CO | custom only, UDP / TCP source or destination port, 0 = any; needs IP protocol 6 or 17 |
| action | u32 | CS | trap (default), copy, drop |
| rate_pps | u32 | CS | frames per second to the host, 0 = unlimited |
| admin_state | bool | CS | default true |

Scope, protocol and match attributes are unique (`ITEM_ALREADY_EXISTS`). The
most specific scope matching a frame wins. Stats: packets, rate_drops, drops.

## Notifications

| Notification | Object | Payload |
| --- | --- | --- |
| ONU_DISCOVERED | NULL | serial number, upstream line rate |
| ONU_STATE_CHANGE | ONU | from, to (reaching O5 is "OnuActivated") |
| ONU_ACTIVATION_FAILED | ONU | timeout, auth, admin-down, ID conflict |
| ONU_ALARM | ONU | LOS, dying gasp, rogue, SUF, DF, auth failure, SD, SF; raised/cleared |
| OMCI_RX | ONU | raw OMCI bytes |
| KEY_ROTATED | ONU | key index |
| PON_STATE_CHANGE | PON | oper status |
| TCONT_STATE_CHANGE | T-CONT | pending / assigned |
| PROTECTION_SWITCH (0.2) | ProtectionGroup | previously active port, reason (signal fail, WTR expired, command); `pon_port` is the new active port |
| ONU_TUNED (0.3) | ONU | previous channel termination, success; `pon_port` is the port the ONU is on |
| PACKET_RX (0.4) | GEM port | the frame, its ONU and the trap that lifted it |

## Removal rules

An object cannot be removed while it has children or is referenced:
PonPort with ONUs or multicast GEM ports or in a protection group (or, while other members remain,
the first member of a channel group), ProtectionGroup with ONUs,
ChannelGroup with member ports, ONU
with T-CONTs, T-CONT with GEM ports, GEM port with flows, DbaProfile used by
a T-CONT, and a PonPort, ONU or GEM port that is the scope of a trap. The driver returns `PAI_STATUS_OBJECT_IN_USE`.
