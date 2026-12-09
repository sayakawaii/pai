# PAI driver specification (API 0.6)

This document is normative. It states what a PAI driver has to do so that any
PAI application can drive it. [object-model.md](object-model.md) lists every
attribute with its type and flags, and `include/pai/drv/pai_drv.h` gives the C
identifiers; both are part of this specification by reference. Where this
document and the header disagree, the header's numeric values win and this
document's behaviour wins.

The key words MUST, MUST NOT, REQUIRED, SHALL, SHALL NOT, SHOULD, SHOULD NOT,
RECOMMENDED, MAY and OPTIONAL are to be interpreted as described in
BCP 14 (RFC 2119, RFC 8174) when, and only when, they appear in all capitals.

Clause numbers (S-x.y) are stable and are what [conformance](conformance.md)
tests and issue reports refer to.

## 1. Roles

- **Driver**: a shared library implementing `pai_drv_api_t` for one chip
  family.
- **Core**: the PAI library that loads drivers and validates calls against
  the metadata tables (`src/core/metadata.cpp`).
- **Application**: code above the core (northbound API).
- **Instance**: one `initialize` … `shutdown` lifetime, controlling one OLT
  chip (one `PAI_OBJECT_TYPE_OLT` object).

Clauses addressed to "the driver" bind driver implementers. Clauses addressed
to "the core" describe guarantees a driver can rely on.

## 2. Loading and versioning

- **S-2.1** The library MUST export `pai_drv_get_api` (`PAI_DRV_ENTRY_SYMBOL`)
  with C linkage. It MUST return a pointer to a table that stays valid and
  unchanged until the library is unloaded, and it MUST be callable before
  any instance exists.
- **S-2.2** `api_version` MUST be the `PAI_API_VERSION` of the header the
  driver was built against. `name` MUST be a non-empty lowercase identifier
  that is stable across releases (it names the fixture library and appears in
  reports).
- **S-2.3** Every member that exists in the driver's header version and is
  not marked optional MUST be non-NULL. Optional members (`create_objects_bulk`,
  `shutdown_warm`, `reconcile_end`, `packet_send`) MAY be NULL.
- **S-2.4** The core rejects a driver whose major version differs from its own,
  and reads a member added in minor *n* only if the driver's minor is at
  least *n*. The full compatibility rules are in [abi-policy.md](abi-policy.md).
- **S-2.5** A library MUST support several concurrent instances (one per chip)
  in one process. Instances MUST NOT share object IDs, notifications or
  configuration.

## 3. Instance lifecycle

### initialize

- **S-3.1** `initialize` MUST either succeed and return a context and the OLT
  object ID, or fail and leave nothing behind (no threads, no notifications).
- **S-3.2** The driver MUST reject `init->api_version` with a different major
  (`PAI_STATUS_VERSION_MISMATCH`). It MUST NOT read members of
  `pai_drv_init_t` beyond those that existed in the version `init->api_version`
  names.
- **S-3.3** Configuration keys starting with `pai.` are defined by PAI
  (`PAI_CONFIG_*`). Other keys are driver-specific. The driver SHOULD ignore
  keys it does not know and MAY log them. It MUST fail with
  `PAI_STATUS_INVALID_PARAMETER` for a known key with an unusable value.
- **S-3.4** After `initialize`, the OLT object exists, and its RO attributes
  (vendor, model, max_pon_ports, omci_format, driver_version) MUST be
  readable. No PON port exists yet, and no ONU is activated until the
  application creates and enables one.

### shutdown

- **S-3.5** `shutdown` MUST deactivate every ONU the instance activated, stop
  all PON transmission it started, release every resource, and return only
  once no further notification will be delivered for this instance.
- **S-3.6** After `shutdown` or a successful `shutdown_warm`, the context
  pointer is invalid. The core does not call any entry point with it again.

### Warm restart (optional, 0.2)

A driver supports warm restart if `shutdown_warm` and `reconcile_end` are
both non-NULL. It MUST provide either both or neither.

- **S-3.7** `shutdown_warm` MUST save enough state to restore every object
  with its ID and attributes, then release the context like `shutdown`, but
  without deactivating ONUs or interrupting the PON: active ONUs MUST stay in
  O5 and keep their ONU-ID, Alloc-IDs, GEM ports and keys. On failure the
  context MUST stay valid.
- **S-3.8** `initialize` with `pai.warm_boot=1` and a saved state for the same
  OLT MUST restore it. `PAI_OLT_ATTR_WARM_BOOT` then reads true and
  `PAI_OLT_ATTR_RECONCILING` reads true until reconciliation ends. Without
  usable saved state, the driver MUST start cold and report
  `PAI_OLT_ATTR_WARM_BOOT` false. A saved state MUST NOT be restored twice.
- **S-3.9** While reconciling, `create_object` whose identity attributes match
  a restored, unconfirmed object MUST return that object's ID and confirm
  it. The identity attributes are:

  | Object | Identity |
  | --- | --- |
  | PonPort | index, tech |
  | Onu | onu_id and serial_number under the same parent |
  | Tcont | alloc_id under the same ONU |
  | GemPort | gem_id, direction under the same T-CONT |
  | DbaProfile | all attributes |
  | Transceiver | pon_port |
  | ProtectionGroup | working_port, protect_port |
  | Flow | all CO attributes (classifier and action) under the same GEM port |
  | Trap | protocol and match attributes under the same scope |

  CS attributes given in the create call MUST be applied as if set. CS
  attributes the call leaves out MUST keep their restored value. If identity
  attributes conflict with a restored object, the driver MUST remove the
  restored object and its subtree and create a new one. Examples are the same
  ONU-ID with another serial number, or a flow with the same classifier but
  another action or on another GEM port.
- **S-3.10** `reconcile_end`, or `pai.reconcile_window_ms` expiring (0 = never),
  MUST remove every object still unconfirmed (deactivating such ONUs) and
  report how many were removed.
- **S-3.11** A warm restart MUST NOT emit state-change or alarm notifications
  for objects whose state did not change.

## 4. Threading

- **S-4.1** Every entry point MUST be safe to call from any thread, including
  concurrently for different objects. Entry points MUST NOT block on the
  network or the chip for longer than a single register or mailbox
  transaction. Multi-step procedures (activation, ranging, Alloc-ID
  assignment, protection switching) MUST run asynchronously and report
  through notifications.
- **S-4.2** The driver MAY call `notify` from any thread, including from inside
  an entry point. It MUST NOT call it concurrently with itself for the same
  instance, and MUST NOT hold a lock while calling it that an entry point
  also takes. The core's callback does not block and does not call back into
  the driver.
- **S-4.3** Notifications for one object MUST be delivered in the order the
  events happened.

## 5. Objects

- **S-5.1** Object IDs are assigned by the driver. They MUST be non-zero, unique
  within the instance and never reused while the instance runs.
  `object_type_query` MUST return the type of a live object and
  `PAI_OBJECT_TYPE_NULL` for any other ID. After a warm restart, restored
  objects keep their IDs.
- **S-5.2** A driver MUST support the OLT, PonPort, Onu, Tcont, GemPort and
  DbaProfile object types. Transceiver, Flow, ProtectionGroup, ChannelGroup
  and Trap are OPTIONAL. `query_object_support` MUST report support exactly.
  `create_object` for an unsupported type MUST fail with
  `PAI_STATUS_NOT_SUPPORTED`.
- **S-5.3** The parent of each type is fixed (object-model.md); a GEM port's
  is a T-CONT, or a PON port for a multicast GEM port (S-8.29). Create with a
  parent of the wrong type, or with a parent that does not exist, MUST fail
  with `PAI_STATUS_INVALID_OBJECT_ID`.
- **S-5.4** `remove_object` MUST fail with `PAI_STATUS_OBJECT_IN_USE`, changing
  nothing, while the object has children or is referenced (object-model.md,
  "Removal rules"). A successful remove MUST undo everything the object did on
  the PON: deactivate the ONU, de-assign the Alloc-ID, stop forwarding on the
  GEM port, uninstall the flow.
- **S-5.5** Identifier rules, each violation failing the create with the
  status shown and changing nothing:

  | Rule | Status |
  | --- | --- |
  | ONU-ID, Alloc-ID, GEM port ID outside the range in `PAI_PON_PORT_ATTR_MIN/MAX_*` | `INVALID_ATTR_VALUE` |
  | ONU-ID already used on the PON (or protection or channel group) | `ITEM_ALREADY_EXISTS` |
  | serial number already used on the OLT | `ITEM_ALREADY_EXISTS` |
  | Alloc-ID or GEM port ID already used on the PON (or channel group) | `ITEM_ALREADY_EXISTS` |
  | PON port index already created, or ≥ `MAX_PON_PORTS` | `ITEM_ALREADY_EXISTS` / `INVALID_ATTR_VALUE` |
  | `sai_bridge_port` non-zero and already bound to another GEM port of the OLT | `ITEM_ALREADY_EXISTS` |
  | flow classifier already used in its scope (S-8.14) | `ITEM_ALREADY_EXISTS` |
  | trap match already used in its scope (S-8.25) | `ITEM_ALREADY_EXISTS` |
  | `internal_tag` non-zero and already used by another GEM port of the PON port (S-8.28) | `ITEM_ALREADY_EXISTS` |

  The ranges a driver reports MUST lie within the ones the ITU-T
  recommendation of the PON technology allows.
- **S-5.6** `create_objects_bulk`, if provided, MUST behave as consecutive
  `create_object` calls with per-object statuses. It returns success if the
  call itself was well-formed, even when individual objects failed.

## 6. Attributes

- **S-6.1** The core checks attribute IDs, value kinds and flags (MC, CO, RO)
  against the metadata before calling the driver. The driver MUST still check
  values (ranges, enumerations, references, uniqueness). It MUST NOT assume
  that a value that passed the core's checks is meaningful.
- **S-6.2** `set_attribute` on a CO or RO attribute MUST fail with
  `PAI_STATUS_ATTR_NOT_SETTABLE`. A failed create or set MUST leave the object
  unchanged.
- **S-6.3** `get_attribute` MUST return the current value of every readable
  attribute, including defaults for attributes never set. If one attribute in
  the list fails, the call fails. The status is that of the first failing
  attribute.
- **S-6.4** `chardata` values MUST be NUL-terminated within `PAI_CHARDATA_LEN`.
  For `u8list` the caller provides the buffer. If it is too small, the driver
  MUST set `count` to the required size and return
  `PAI_STATUS_BUFFER_OVERFLOW`.
- **S-6.5** `query_attr_capability` MUST report, for every attribute of every
  supported type, whether create, set and get are implemented, and the valid
  range for numeric attributes that have one. An attribute in the metadata
  that the driver does not implement MUST be reported as not implemented, and
  create or set with it MUST fail with `PAI_STATUS_NOT_SUPPORTED`. The MC
  attributes of a supported type MUST be implemented.
- **S-6.6** Attribute IDs from `PAI_ATTR_CUSTOM_RANGE_START` up are the
  driver's. The core passes them through without validation. The driver MUST
  return `PAI_STATUS_INVALID_ATTRIBUTE` for one it does not define, and MUST
  NOT give a standard attribute a different meaning.

## 7. Statistics

- **S-7.1** Counters MUST be monotonic, starting at 0 when the object is
  created and surviving a warm restart. `get_stats` for a counter the driver
  does not implement MUST fail with `PAI_STATUS_NOT_SUPPORTED`.
- **S-7.2** (0.3) The upstream PHY counters of an ONU count what the OLT
  receives in that ONU's bursts. `US_BITS` MUST be implemented. With upstream
  FEC enabled, the `FEC_*` counters SHOULD be implemented: codewords
  received, corrected, and uncorrectable, and symbols corrected (bits for
  the G.9804 LDPC code). `BIP_ERRORS` is the G.984.3 upstream BIP-8 count and
  exists only on G-PON ports; on other technologies it MUST fail with
  `NOT_SUPPORTED`. `HEC_ERRORS` counts GEM / XGEM headers that failed their
  HEC. The matching PON port counters are sums over all ONUs the port has
  served, including removed ones.
- **S-7.3** (0.3) GEM port counters follow the G.988 GEM port network CTP PM
  seen from the OLT: `US_*` received from the ONU, `DS_*` sent to it,
  `KEY_ERRORS` frames received with an unknown key index. A driver without a
  data path MAY implement a subset.

## 8. Object behaviour

### PON port

- **S-8.1** A PON port with `admin_state` false MUST NOT transmit. Setting it
  true MUST start downstream framing and serial number acquisition (G.984.3 /
  G.987.3 / G.9807.1 / G.989.3 activation). Setting it false MUST deactivate its
  ONUs. `oper_status` MUST be up only while the port transmits and its
  optics report no fault. It MUST go down on a feeder fault the chip can
  detect (loss of all upstream). Each change MUST be reported with
  `PON_STATE_CHANGE`.
- **S-8.2** For every serial number seen on an enabled port that no ONU object
  of the OLT claims, the driver MUST emit `ONU_DISCOVERED`, and MUST repeat
  it at intervals of no more than 5 s while the ONU keeps announcing itself.
  It SHOULD NOT repeat it more often than once per second per serial number.

### ONU

- **S-8.3** Creating an ONU MUST NOT start activation by itself. Activation
  starts when `admin_state` is true, the PON port is enabled, and the ONU's
  serial number is seen. This is the case whichever of the three happens
  last, so pre-provisioning and creating in response to `ONU_DISCOVERED` both
  work.
- **S-8.4** Activation MUST follow the activation procedure of the PON
  technology: ONU-ID assignment, ranging (EqD), and with `auth_mode` password
  the registration check. The driver MUST report each state change with
  `ONU_STATE_CHANGE` and MUST reach O5 only once the ONU is ready for OMCI.
- **S-8.5** An activation that does not complete MUST end with
  `ONU_ACTIVATION_FAILED` and a reason, and `last_fail` MUST hold the same
  reason:

  | Reason | When |
  | --- | --- |
  | TIMEOUT | the ONU stopped answering during a step (also raises SUF) |
  | AUTH | the registration ID does not match `password` (also raises AUTH_FAIL) |
  | ADMIN_DOWN | `admin_state` was set false during activation |
  | ID_CONFLICT | another ONU answered on the ONU-ID |

  After AUTH, the driver MUST NOT retry activation for that ONU until the
  application changes `password`, sets `admin_state` again, or recreates the
  ONU.
- **S-8.6** Setting `admin_state` false on an active ONU MUST deactivate it
  (Deactivate_ONU-ID) and leave it out of O5. The ONU object, its T-CONTs and
  GEM ports remain.
- **S-8.7** When an active ONU is lost (S-9.3), the driver MUST keep the ONU
  object and its subtree. T-CONTs MUST return to PENDING with
  `TCONT_STATE_CHANGE`. The driver MUST activate the ONU again as soon as it
  reappears, without application action, and restore its Alloc-IDs once it is
  in O5.
- **S-8.8** With `encryption` true, the driver MUST run key exchange when the
  ONU activates, and every `key_rotate_sec` if non-zero, reporting each new
  key with `KEY_ROTATED`.
- **S-8.30** Setting `disabled` true (0.6) MUST send Disable_Serial_Number
  denying the ONU's serial number upstream access, and leave the ONU in O7
  with `ONU_STATE_CHANGE`, wherever it was. The driver MUST NOT raise LOS for
  that, nor activate the ONU while `disabled` is true. Setting it false MUST
  send Disable_Serial_Number allowing the serial number again and move the
  ONU to O1, from where S-8.3 applies. T-CONTs return to PENDING as in S-8.7.
  An ONU created with `disabled` true is denied at once. Drivers built against
  an earlier minor reject the attribute (`INVALID_ATTRIBUTE`).

### T-CONT and DBA profile

- **S-8.9** A T-CONT MUST be PENDING until the ONU has acknowledged its
  Alloc-ID, then ASSIGNED, with `TCONT_STATE_CHANGE` on each change. Creating
  one on an ONU that is not in O5 is allowed; assignment then follows
  activation.
- **S-8.10** The driver owns DBA. Per T-CONT it MUST grant at least
  `fixed_bps` + `assured_bps` when the T-CONT has traffic, and MUST NOT grant
  more than `max_bps`. Bandwidth beyond the assured share MUST be shared
  according to `additional` (G.983.4 / TR-385 eligibility).
  `max_bps < fixed_bps + assured_bps` MUST be rejected with
  `INVALID_ATTR_VALUE`. Changing a profile in use MUST take effect on all
  T-CONTs using it without reassigning Alloc-IDs.

### GEM port and flow

- **S-8.11** A GEM port carries traffic only while its T-CONT is ASSIGNED, or
  downstream only for a downstream-only port. `sai_bridge_port` is opaque to
  the driver. It MUST be stored, returned and kept unique (S-5.5), and its
  binding is released when the GEM port is removed.
- **S-8.12** A flow MUST be rejected with `INVALID_ATTR_VALUE` if a match field
  is out of range, if the action is POP or TRANSLATE on untagged frames, if an
  inner VID is matched on untagged frames, if `action_vid` is given with NONE
  or POP, or if the flow is upstream on a downstream-only GEM port. PUSH and
  TRANSLATE without `action_vid` MUST be rejected with
  `MANDATORY_ATTR_MISSING`.
- **S-8.13** An enabled flow MUST steer every frame its classifier matches to
  its GEM port (upstream: arriving on the GEM port from the ONU; downstream:
  sent to the PON on the GEM port) and apply its outer-tag action. When
  several flows in a scope match, the one with the higher `priority` MUST
  win. A frame matched by no enabled flow MUST be dropped. A disabled flow
  matches nothing.
- **S-8.14** The classifier (direction, match fields, priority) MUST be unique
  per ONU for upstream flows and per PON port for downstream flows. A
  downstream flow on a GEM port with an internal tag (S-8.28) only needs to
  be unique on that GEM port, since the tag selects the GEM port first.
- **S-8.29** Multicast GEM ports (0.5) are OPTIONAL. A multicast GEM port
  is created on a PON port instead of a T-CONT; a driver without them MUST
  fail the create with `PAI_STATUS_NOT_SUPPORTED`, and
  `PAI_OLT_ATTR_MULTICAST_GEM` MUST read true exactly when it has them. It
  is downstream-only:
  `direction` defaults to DOWNSTREAM, and BIDIRECTIONAL or `encrypted` true
  MUST be rejected with `INVALID_ATTR_VALUE`. Its GEM port ID is in the PON
  port's GEM port ID space (S-5.5), and its `tcont` reads as null. A frame
  sent on it, by a downstream flow or `packet_send`, MUST go onto the PON
  once, for every ONU of the port; the ONUs that pass it on to a UNI are the
  ones configured for it through OMCI (multicast GEM interworking
  termination point, G.988), which is the application's. `packet_send` on
  it needs only the PON port enabled. Its downstream flows are among the PON
  port's for S-8.14, unless it has an internal tag.

### Protection group (optional)

- **S-8.15** Creating a group requires two PON ports of the same technology
  that have no ONUs and belong to no other group. While grouped, ONUs MUST be
  created under the group, and creating them under either port MUST fail.
  The group MUST report itself as the ONUs' `pon_port`.
- **S-8.16** On signal fail of the active port (loss of all upstream on it),
  the driver MUST switch to the other port after `hold_off_ms` if that port is
  not failed, and re-range the ONUs there. It MUST keep ONU-ID, Alloc-IDs,
  GEM ports, flows and object IDs, and MUST NOT report LOS for the ONUs
  that reach O5 on the new port. It MUST report `PROTECTION_SWITCH` with the
  previous port and reason, and increment `switch_count`.
- **S-8.17** Commands and revertive behaviour follow G.808.1: LOCKOUT keeps
  or brings traffic on working even under signal fail of working, FORCED_SWITCH
  moves it to protect regardless, MANUAL_SWITCH moves it only if protect is
  healthy, and CLEAR removes the command. In revertive mode, traffic returns to
  working once working has been free of signal fail for `wtr_sec`
  (reason WTR_EXPIRED). In non-revertive mode it stays.

### Transceiver (optional)

- **S-8.18** Values MUST be the PON-side optics' digital diagnostics in the
  units given in the header, refreshed at least every 10 s.

### Upstream signal quality (0.3)

- **S-8.19** The driver MUST estimate each active ONU's upstream bit error
  rate (from FEC corrections, or from BIP-8 without FEC) and raise SF when it
  is at least 10^-`sf_threshold`, SD when it is at least 10^-`sd_threshold`
  (G.984.3 SFi / SDi). Each clears when the rate falls below a tenth of its
  threshold. The measurement interval MUST be long enough to see about ten
  errors at the threshold, so detection of a low SD threshold takes longer.
  The ONU stays in O5. `sf_threshold` MUST accept 3 to 8 (default 5) and
  `sd_threshold` 4 to 10 (default 9). A value that would leave
  `sd_threshold <= sf_threshold` MUST be rejected with `INVALID_ATTR_VALUE`.
  Both alarms clear when the ONU leaves O5.
- **S-8.20** A driver that detects upstream transmission outside the grants
  of an identified ONU (rogue ONU) SHOULD raise ROGUE on that ONU in any
  state, and clear it once the transmission stops. Isolating the ONU is the
  application's decision.
- **S-8.21** After deactivating an ONU because `admin_state` went false, the
  driver SHOULD check that the ONU went quiet on its ONU-ID, and if it still
  answers after three Deactivate_ONU-ID messages, raise DF (G.984.3 DFi). It
  keeps retrying, and clears DF once the ONU is quiet, or when the ONU next
  reaches O5.

### Channel group (optional, 0.3)

An NG-PON2 channel group is the set of TWDM channel terminations (PON ports)
on one ODN (G.989.1). A driver that supports it reports
`PAI_OBJECT_TYPE_CHANNEL_GROUP`.

- **S-8.22** A PON port joins a group at creation with `channel_group` and a
  `channel_id` of 0 to 15 unique in the group; both are create-only. Only
  NG-PON2 ports can join (`INVALID_ATTR_VALUE` otherwise), and a port in a
  channel group cannot join a protection group (`OBJECT_IN_USE`). ONUs MUST
  be created under the group, and creating them under a member port MUST
  fail; the group is the ONUs' `pon_port`. ONU-IDs, Alloc-IDs and GEM port
  IDs MUST be unique across the group (`ITEM_ALREADY_EXISTS`). A group with
  member ports cannot be removed.
- **S-8.23** `active_channel_termination` is the port the ONU is on. An
  unprovisioned ONU is found on the admin-up member with the lowest channel
  ID. Setting `channel_termination` to a member port tunes an operational ONU
  there (G.989.3 Tuning_Control), and tunes the ONU once it reaches O5 if it
  is not yet operational; any other port MUST be rejected with
  `INVALID_ATTR_VALUE`, and setting it while a tuning is under way with
  `OBJECT_IN_USE`. While tuning the ONU passes through O8 and O9 and returns
  to O5 on the target, keeping ONU-ID, Alloc-IDs, GEM ports, flows and object
  IDs, without raising LOS. The driver MUST report `ONU_TUNED` with the
  previous port and `success`; when the target is down or never ranges the
  ONU, `success` is false and the ONU stays on, or returns to, the previous
  port.
- **S-8.24** When a member port goes admin down, its ONUs are lost as with any
  port; an ONU that announces itself again SHOULD be activated on the default
  member port (S-8.23).

### Trap and host path (optional, 0.4)

A driver that can lift frames arriving from ONUs to the host reports
`PAI_OBJECT_TYPE_TRAP` and provides `packet_send`. Traps on the switch side
of an OLT (frames from the uplink) are outside PAI; see
[ADR 0005](adr/0005-host-path.md).

- **S-8.25** A trap's parent is its scope: the OLT, a PON port, an ONU or a
  GEM port. It matches frames as received on a GEM port in its scope, before
  any flow's tag operation, by `protocol` (the header fields the header
  comments name) and `match_outer_vid` (`PAI_VLAN_UNTAGGED` matches untagged
  frames). With CUSTOM, `match_ethertype` is mandatory
  (`MANDATORY_ATTR_MISSING`) and `match_ip_protocol` and `match_l4_port`
  narrow it; `match_l4_port` requires `match_ip_protocol` 6 or 17, and the
  custom fields with another protocol MUST be rejected with
  `INVALID_ATTR_VALUE`. Scope, protocol and match attributes MUST be unique.
  When several enabled traps match a frame, the one with the most specific
  scope applies (GEM port, ONU, PON port, OLT); within a scope, one with a VID
  beats one on any VID. A disabled trap matches nothing.
- **S-8.26** With action TRAP the frame goes to the host only, with COPY to
  the host and on through the flows, with DROP nowhere. Frames to the host
  beyond `rate_pps` per second (0 = no limit) MUST be dropped and counted as
  `RATE_DROPS`; frames lifted are counted as `PACKETS`, frames dropped by
  DROP as `DROPS`. A GEM port, ONU or PON port with traps in its scope cannot
  be removed (`OBJECT_IN_USE`).
- **S-8.27** `packet_send` MUST transmit the frame downstream on the GEM port
  unchanged, without applying flows, and count it in the GEM port's `DS_*`
  counters if implemented. It MUST fail with `PAI_STATUS_UNINITIALIZED` if the
  GEM port's ONU is not in O5, and with `INVALID_PARAMETER` for a frame
  shorter than an Ethernet header (14 octets).
- **S-8.28** `internal_tag` is OPTIONAL (S-6.5). A driver implementing it
  MUST push a tag with that VID as the outermost tag on every upstream frame
  of the GEM port towards the switch, and expect and remove it downstream,
  so that the switch can tell GEM ports apart that share a line VID. Values
  above 4094 MUST be rejected with `INVALID_ATTR_VALUE`. The tag is pushed
  after the flow's tag operation. Classification of such a GEM port's
  frames is the switch's: an upstream frame no flow of the GEM port matches
  goes to the switch unchanged under the tag, and a downstream frame
  carrying the tag that no flow of the GEM port matches is sent on it
  unchanged (S-8.13 drops neither). Clearing the tag MUST fail with
  `ITEM_ALREADY_EXISTS` while a downstream flow of the GEM port has the
  classifier of another on the PON port (S-8.14).

## 9. Notifications

- **S-9.1** `pon_port` MUST be set for every notification. For ONUs in a
  protection group it is the group's currently active port; in a channel
  group, the port the ONU is on.
  `object` is the subject (ONU, T-CONT, GEM port or protection group), or NULL
  for PON-level events.
- **S-9.2** The driver MUST NOT emit notifications for objects it has already
  removed, or after `shutdown` returns.
- **S-9.3** `ONU_ALARM` raised/cleared for the defects detected at the OLT
  (TR-385 items detected at the OLT, G.984.3 / G.9807.1 defect definitions):

  | Alarm | Raise | Clear |
  | --- | --- | --- |
  | LOS | LOSi / LOBi: no upstream from an active ONU for the detection time, or an active ONU restarting activation | ONU back in O5 |
  | DYING_GASP | dying gasp indication from the ONU | ONU back in O5 |
  | SUF | activation step timed out | ONU back in O5 |
  | AUTH_FAIL | registration ID mismatch | ONU back in O5 |
  | ROGUE | an ONU transmitting outside its grants (S-8.20, OPTIONAL) | condition gone |
  | DF | deactivation not acknowledged (S-8.21, OPTIONAL) | ONU quiet or back in O5 |
  | SD | upstream BER at or above 10^-`sd_threshold` (S-8.19) | BER below a tenth of it, or ONU out of O5 |
  | SF | upstream BER at or above 10^-`sf_threshold` (S-8.19) | BER below a tenth of it, or ONU out of O5 |

  A loss MUST be reported as LOS within `keepalive_ms` × `los_threshold` plus
  1 s, and the ONU's state MUST leave O5 with `ONU_STATE_CHANGE`. Each raise
  and each clear MUST be reported once.
- **S-9.4** `OMCI_RX` carries one OMCI message from the ONU. The data pointer
  is valid only during the callback.
- **S-9.5** `ONU_TUNED` (0.3) reports the end of a tuning (S-8.23): `pon_port`
  is the port the ONU is on afterwards, `data.onu_tuned.from` the one before.
- **S-9.6** `PACKET_RX` (0.4) carries one frame a trap lifted (S-8.25):
  `object` is the GEM port it arrived on, `data.packet_rx.onu` its ONU and
  `data.packet_rx.trap` the trap. The frame runs from the destination MAC
  address to the end of the payload, tagged as received on the GEM port. The
  data pointer is valid only during the callback.

## 10. OMCI

- **S-10.1** `omci_send` MUST deliver one OMCI message to the ONU on its OMCC
  in the format `PAI_OLT_ATTR_OMCI_FORMAT` names, and fail with
  `PAI_STATUS_UNINITIALIZED` for an ONU that is not in O5. The driver MUST
  NOT interpret, reorder, retry or answer OMCI itself, and MUST deliver every
  OMCI message received from the ONU as `OMCI_RX`. The OMCI transaction layer
  (TCI, retries, MIB upload) is the application's.
- **S-10.2** A driver for real hardware MUST use `PAI_OMCI_FORMAT_G988_BINARY`.
  A baseline message (device identifier `0x0A`) is the 48-octet G.988 message
  without the MIC: transaction correlation identifier (2), message type (1),
  device identifier (1), managed entity identifier (4), message contents (32)
  and the trailer octets CPCS-UU, CPI and SDU length (`0x0028`), 44 octets in
  all. The driver adds and checks the MIC. Messages received from the ONU MUST
  be delivered in this 44-octet form; `omci_send` MUST accept it and SHOULD
  also accept 40 octets (no trailer) and 48 octets (MIC ignored). An extended
  message (device identifier `0x0B`) runs from the transaction correlation
  identifier through the end of its contents; a driver that does not support
  the extended message set MUST fail it with `PAI_STATUS_NOT_SUPPORTED`.
  `PAI_OMCI_FORMAT_JSON` is for simulators.

## 11. Status codes

| Status | Meaning |
| --- | --- |
| `SUCCESS` | done |
| `FAILURE` | chip or internal error not covered below |
| `NOT_SUPPORTED` | object type, attribute, counter or optional function not implemented |
| `NO_MEMORY` | allocation failed |
| `INVALID_PARAMETER` | NULL pointer, bad count, unusable configuration |
| `INVALID_OBJECT_ID` | object does not exist or has the wrong type |
| `INVALID_ATTRIBUTE` | unknown attribute ID for the type, including custom IDs the driver does not define |
| `INVALID_ATTR_VALUE` | value out of range or inconsistent with other attributes |
| `MANDATORY_ATTR_MISSING` | MC attribute missing, or an attribute required by another one's value |
| `ATTR_NOT_SETTABLE` | set on a CO or RO attribute |
| `ITEM_ALREADY_EXISTS` | uniqueness rule violated (S-5.5) |
| `ITEM_NOT_FOUND` | referenced item (other than an object ID) does not exist |
| `OBJECT_IN_USE` | remove of an object with children or references |
| `TABLE_FULL` | chip resource exhausted (ONUs, Alloc-IDs, GEM ports, flow rules) |
| `BUFFER_OVERFLOW` | caller buffer too small (S-6.4) |
| `BUSY` | the object is in a transition that rejects this request; retrying later can succeed |
| `UNINITIALIZED` | instance not initialized or shut down, or (OMCI) the ONU's OMCC is not up |
| `TIMEOUT` | a synchronous chip transaction did not complete |
| `VERSION_MISMATCH` | incompatible API major |

A driver MUST use the most specific status that applies.

## 12. Conformance

The [conformance suite](conformance.md) checks these clauses. Each test
records the clauses it covers (`CLAUSES(...)`), and the JSON report lists
them per test. A driver that passes a tier conforms to the clauses that tier
covers. Behaviour that the suite cannot observe with a vpai-style test
bed (DBA fairness in S-8.10, the data plane in S-8.13, transceiver values) is
still REQUIRED and is verified by the vendor's own tests.
