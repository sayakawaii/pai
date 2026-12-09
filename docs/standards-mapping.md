# Standards mapping

Where each PAI concept comes from. Clause numbers refer to the public ITU-T
and Broadband Forum documents; PAI reuses their terminology so that a reader
of the standard recognizes the objects.

## Transmission convergence and activation

| PAI | Standard | Notes |
| --- | --- | --- |
| `pai_onu_state_t` O1..O9 | G.9807.1 Annex C, C.12 (ONU activation state machine), G.989.3 clause 12 | O1 Initial (with substates), O2-3 Serial number, O4 Ranging, O5 Operation, O6 Intermittent LODS, O7 Emergency stop, O8/O9 wavelength tuning (NG-PON2 only). GPON uses O1..O7 from G.984.3 clause 10. |
| `OnuDiscovered` | G.9807.1 C.11.3.4.1 Serial_Number_ONU | Reported once per serial number until the ONU object exists. |
| ONU `onu_id` range | G.9807.1 C.11.3.3.2 Assign_ONU-ID (0..1020, 1023 broadcast); G.984.3 (0..253) | Validated by the driver. |
| ONU `eqd` | G.9807.1 C.11.3.3.3 Ranging_Time | Equalization delay in bit periods. |
| ONU `password`, `auth_mode` | G.989.3 11.3.3.6 Request_Registration / 11.3.4.3 Registration; G.984.3 Password message | Serial number + registration ID authentication. |
| Tcont `alloc_id` | G.989.3 11.3.3.x Assign_Alloc-ID (Alloc-ID type 1 = XGEM); G.984.3 Assign_Alloc-ID | Ranges 256..4095 (GPON), 1024..16383 (XG-PON family). Default Alloc-ID = ONU-ID. |
| Tcont `state` | Assign_Alloc-ID acknowledgement | `Assigned` after the ONU's Acknowledge. |
| GemPort `gem_id` | G.987.3 / G.9807.1 XGEM port-ID; G.984.3 GEM port-ID | OMCC uses the ONU-ID as XGEM port-ID. |
| Encryption, KEY_ROTATED | G.987.3 clause 15 / G.9807.1 C.15 (Key_Control, Request_Key, Key exchange) | Driver-internal handshake, event on completion. |
| `power_mw` | G.9807.1 Power_Consumption_Inquiry / Report (power levelling) | Also used by vpai as the keep-alive probe. |
| ONU `disabled` | G.9807.1 C.11.3.3.5 Disable_Serial_Number (0xFF deny, 0x00 allow); state O7 Emergency stop | Broadcast ONU-ID; the serial number in the message selects the ONU. |

## Defects and alarms

| PAI alarm | Standard | Notes |
| --- | --- | --- |
| LOS | TR-385 `bbf-xpon-defects`, items detected at OLT for v-ANI: LOBi (loss of burst); G.9807.1 C.14 LOBi | Raised when an active ONU stops answering. |
| DYING_GASP | TR-385 DGi; G.9807.1 dying gasp indication in the upstream PLOAM / burst header | |
| SUF | TR-385 SUFi; G.984.3 / G.9807.1 start-up failure | Activation retries exhausted. |
| DF | TR-385 DFi; G.984.3 DFi (no reaction to three Deactivate_ONU-ID) | vpai probes the old ONU-ID after each Deactivate_ONU-ID. |
| ROGUE | G.9807.1 rogue ONU behaviour, TR-385 rogue detection | vpai: an impaired ONU transmitting outside its grants. |
| AUTH_FAIL | Registration ID mismatch | |
| SD / SF | G.984.3 SDi / SFi (BER thresholds 10^-x, 10^-y); TR-385 sd-threshold / sf-threshold | BER estimated from FEC corrections. |

## Performance monitoring

| PAI | Standard | Notes |
| --- | --- | --- |
| ONU `fec_*` stats | Upstream FEC: RS(255,239) G.984.3, RS(248,232) G.987.3, RS(248,216) G.9807.1 / G.989.3, LDPC G.9804.2 | Corrected / uncorrectable codewords, corrected symbols. |
| ONU `bip_errors` | G.984.3 upstream BIP-8 | G-PON only. |
| ONU `hec_errors` | GEM header HEC (G.984.3), XGEM header HEC (G.987.3 / G.9807.1) | |
| GemPort stats | G.988 9.2.13 GEM port network CTP PM | Seen from the OLT: US = received. |

## Protection

| PAI | Standard | Notes |
| --- | --- | --- |
| ProtectionGroup (working / protect port) | G.984.1, G.987.1, G.9807.1 PON protection, Type B (duplicated OLT ports and feeder fibre) | ONUs keep their registration; the new port re-ranges them. |
| `command`, `revertive`, `wtr_sec`, `hold_off_ms`, request priority | G.808.1 linear protection (lockout of protection, forced switch, manual switch, wait-to-restore, hold-off) | Signal degrade is not modelled. |
| Signal fail | Loss of all upstream bursts on the active port | Suppresses per-ONU LOBi while the hold-off timer runs. |

## NG-PON2

| PAI | Standard | Notes |
| --- | --- | --- |
| ChannelGroup | G.989.1 TWDM channel group: the channel terminations sharing one ODN | |
| PON port `channel_id` | G.989.3 TWDM channel (Channel_Profile PON-ID / channel index) | 0..15; wavelength plans stay in the driver. |
| `channel_termination`, `Onu::tune` | G.989.3 Tuning_Control (Request, Complete_d) and states O8 / O9 | ONU-ID, Alloc-IDs and GEM ports are kept. |
| `ONU_TUNED` success = false | G.989.3 tuning rollback | |

## Management channel

| PAI | Standard | Notes |
| --- | --- | --- |
| `OmciChannel`, `OMCI_RX`, `omci_send` | G.988 (OMCI), OMCC transport per G.984.3 / G.987.3 / G.9807.1 | The chip moves OMCI messages; it does not interpret them. |
| `omci_format = G988_BINARY` | G.988 baseline / extended message set | For hardware drivers. |
| Raw OMCI towards a vOMCI function | TR-451 (vOMCI) | `OmciChannel` is the OLT end of the vOMCI proxy. |

## Configuration model

| PAI | Standard | Notes |
| --- | --- | --- |
| PonPort | TR-385 channel termination | NG-PON2 channel pairs map to one PonPort per channel termination. |
| Onu | TR-385 v-ANI / ONU | |
| DbaProfile | TR-385 `bbf-xpongemtcont` traffic descriptor profile (fixed, assured, maximum, additional BW eligibility) | Same four parameters. |
| Tcont / GemPort | TR-385 `bbf-xpongemtcont` tconts / gemports | |
| Transceiver | SFF-8472 / SFF-8636 DDM | |
| Flow | IEEE 802.1Q tags (VID, PCP, TPID/EtherType); OpenOLT flow classifier and action | PON half of an OpenOLT flow; the rest is SAI ([sai-mapping.md](sai-mapping.md)). |
| GemPort.sai_bridge_port | SAI `SAI_OBJECT_TYPE_BRIDGE_PORT` (sub-port) | Opaque OID binding the GEM port to the switch. |

## Interface model

| PAI | Reference | Notes |
| --- | --- | --- |
| Object/attribute model, create/remove/set/get, bulk, capability query, custom range | SAI (OCP) | Same paradigm, PON objects. |
| Abstraction level | OpenOLT agent southbound (ONF, Apache-2.0) | Activation and DBA below the line, OMCI passed through. |
