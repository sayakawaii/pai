# PAI design

PAI (PON Abstraction Interface) is a vendor-neutral programming interface for
PON OLT MAC chips, in the spirit of SAI for switch ASICs. An OLT application
written against PAI can drive any chip whose vendor ships a PAI driver.

## Goals

- One object/attribute model for the ITU-T PON family (GPON, XG-PON,
  XGS-PON, NG-PON2), with room for 50G-PON and EPON in the enumerations.
- A stable binary boundary that vendors can implement with the toolchains
  they already have (C, C++14/17).
- A modern application API: C++26 modules, coroutines, `std::expected`.
- Testable without hardware: a virtual chip (`vpai`) and a driver-agnostic
  conformance suite.

Non-goals: the forwarding side of the OLT (NNI, bridging, ACLs, policing),
which belongs to SAI's core API (PAI describes only which frames ride which
GEM port; see [sai-mapping.md](sai-mapping.md)); OLT management above the
chip, the level of SAI's experimental PON API; and EPON MPCP.

## Abstraction level

PAI sits at the level of a PON chip SDK, the OpenOLT agent's southbound, not
at the register or firmware-message level. Below the line, the driver owns:

- the ONU activation state machine (serial number acquisition,
  Assign_ONU-ID, ranging and EqD, Registration / password check),
- PLOAM keep-alive and loss detection (LOBi, DGi, SUFi ...),
- Alloc-ID assignment and the DBA engine,
- data encryption key exchange,
- the OMCC (OMCI channel) GEM port.

Above the line, the application creates objects, sets administrative state
and reacts to notifications. It never sees a PLOAM message. OMCI is the one
exception: PAI exposes a raw OMCI channel per ONU because OMCI is end-to-end
between the OLT management plane (or a vOMCI function, TR-451) and the ONU;
the chip only transports it.

See [ADR 0003](adr/0003-chip-sdk-level-abstraction.md) for the alternatives.

## Layers

```mermaid
flowchart TB
  App["OLT application / paictl / tests"] --> Mod["module pai (C++26)"]
  Mod --> Core["pai core: validation, dispatch, run loop"]
  Core --> Abi["pai_drv.h (C99 ABI, dlopen)"]
  Abi --> Vpai["drivers/vpai (virtual chip)"]
  Abi --> Vendor["vendor drivers"]
  Vpai -->|"PLOAM / OMCI / DBA as JSON"| Kafka["Kafka"]
  Kafka --> Sim["pai-onusim (simulated ONUs)"]
```

### Northbound: `module pai`

`import pai;` exports four partitions:

| Partition | Content |
| --- | --- |
| `:base` | `Status`, `Error`, `Expected<T>`, `ObjectId`, enums, `SerialNumber` |
| `:async` | `Task<T>`, `RunLoop`, `when_all` |
| `:metadata` | attribute/stat metadata tables, `Value`, C conversion |
| `:api` | `Context`, typed handles (`PonPort`, `Onu`, `Tcont` ...), events, `Subscription`, `OmciChannel` |

Errors are values (`std::expected<T, pai::Error>`); exceptions are not used
for control flow. Handles are cheap, copyable references to driver objects;
lifetime is explicit through `remove()`, as in SAI.

```cpp
import pai;

pai::Task<int> bring_up(pai::Context& ctx) {
    auto profile = ctx.create_dba_profile({.assured_bps = 10'000'000, .max_bps = 100'000'000});
    auto pon = ctx.create_pon_port({.index = 0, .tech = pai::Tech::XgsPon, .admin_up = true});
    auto disc = ctx.subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered)});

    auto ev = co_await disc.next(10s);
    auto onu = pon->create_onu({.serial = ev->as<pai::OnuDiscovered>()->serial, .onu_id = 1});
    if (auto r = co_await onu->activate(); !r) co_return 1;      // PLOAM + ranging in the driver
    auto tc = onu->create_tcont({.alloc_id = 1025, .dba_profile = profile->id()});
    tc->create_gem_port({.gem_id = 1025});
    co_return 0;
}
```

### Southbound: `pai_drv.h`

A plain C99 header. A driver is a shared library exporting one symbol,
`pai_drv_get_api`, which returns a table of function pointers
(`pai_drv_api_t`): `initialize`, `shutdown`, `create_object`,
`remove_object`, `set_attribute`, `get_attribute`, `get_stats`,
`object_type_query`, `query_object_support`, `query_attr_capability`,
`omci_send`, and optional `create_objects_bulk`.

The core validates every call against the metadata tables before it reaches
the driver (unknown attribute, wrong value kind, read-only, missing
mandatory). Drivers still validate semantic constraints (ID ranges,
uniqueness, dependencies) and report them with SAI-like status codes.

Notifications flow up through one callback registered at `initialize`. The
core copies the payload and marshals it onto the application's `RunLoop`, so
application code never runs on a driver thread.

The normative contract for drivers is [spec.md](spec.md). See also
[ADR 0002](adr/0002-two-layer-abi.md).

## Concurrency model

- One `RunLoop` per `Context` (or a shared one passed to `Context::open`).
  It is a single-threaded executor with timers; `block_on` runs it until a
  task completes.
- `Task<T>` is a lazy coroutine with symmetric transfer. `RunLoop::spawn`
  starts detached tasks; `when_all` joins a batch.
- `Subscription` is a bounded queue of filtered events. It starts buffering
  when created, so subscribe *before* triggering the action you wait for
  (`Onu::activate` does exactly that). Overflow drops the oldest event and is
  counted in `dropped()`.
- Driver entry points are synchronous and must be thread-safe; drivers do
  their own work on internal threads and report completion through
  notifications.

`stdexec` was in the original plan; see
[ADR 0004](adr/0004-own-coroutine-runtime.md) for why 0.1 ships its own small
runtime instead.

## Activation flow (as implemented by vpai)

```mermaid
sequenceDiagram
  participant App
  participant Core as pai core
  participant Drv as driver
  participant ONU
  Drv->>ONU: Burst_Profile (periodic, per enabled PON)
  ONU->>Drv: Serial_Number_ONU
  Drv-->>App: OnuDiscovered(sn)
  App->>Core: create ONU {sn, onu_id}
  App->>Core: Onu::activate() = set admin_state=up, wait O5
  Drv->>ONU: Assign_ONU-ID
  ONU->>Drv: Acknowledge
  Drv-->>App: OnuStateChanged(O1->O4)
  opt auth_mode = password
    Drv->>ONU: Request_Registration
    ONU->>Drv: Registration(password)
  end
  Drv->>ONU: Ranging_Time(EqD)
  ONU->>Drv: Acknowledge
  Drv-->>App: OnuStateChanged(O4->O5)  (= OnuActivated)
  App->>Core: create T-CONT {alloc_id, profile}
  Drv->>ONU: Assign_Alloc-ID
  ONU->>Drv: Acknowledge
  Drv-->>App: TcontStateChanged(Assigned)
```

Each step is retried (`step_retries`) after `step_timeout_ms`; when retries
run out the driver raises SUF and emits `OnuActivationFailed(Timeout)`.
A password mismatch emits `OnuActivationFailed(Auth)`, raises the
authentication alarm and blocks the serial number until the ONU object is
recreated.

## Fault detection

| Condition | Detection in vpai | PAI event |
| --- | --- | --- |
| Loss of signal / PLOAM (LOBi) | `los_threshold` consecutive keep-alive probes (Power_Consumption_Inquiry every `keepalive_ms`) without a reply, or an active ONU re-announcing its serial number | `OnuAlarmChanged(Los, raised)`, `OnuStateChanged(O5->O1)`, T-CONTs back to `Pending` |
| Dying gasp (DGi) | Power-off event on the `commands` topic (the simulator does not model the DG flag in upstream bursts) | `OnuAlarmChanged(DyingGasp, raised)` |
| Start-up failure (SUFi) | Activation step retries exhausted | `OnuAlarmChanged(StartupFailure)`, `OnuActivationFailed(Timeout)` |
| Authentication | Registration password mismatch | `OnuAlarmChanged(AuthFailure)`, `OnuActivationFailed(Auth)` |
| Signal degrade / fail (SDi / SFi) | Upstream BER estimated from FEC corrections against `sd_threshold` / `sf_threshold` | `OnuAlarmChanged(SignalDegrade / SignalFail)` |
| Rogue ONU | An impaired ONU transmitting outside its grants, checked every DBA cycle | `OnuAlarmChanged(Rogue)` |
| Deactivation failure (DFi) | After an admin-down Deactivate_ONU-ID, a Power_Consumption_Inquiry on the old ONU-ID still answered after three rounds | `OnuAlarmChanged(DeactivationFailure)` |

LOS, dying gasp, SUF, authentication and DF clear when the ONU next reaches
O5; SD, SF, rogue and DF also clear when their condition goes away. Real
chips detect these in hardware; the contract at the PAI boundary is the same.

### Upstream PHY model

The simulator carries no line errors, so vpai models the upstream physical
layer itself. `VPAI_OLT_ATTR_IMPAIR` gives a physical ONU (by serial number)
a pre-FEC bit error rate, a rogue transmitter, or a habit of ignoring
Deactivate_ONU-ID; the vpai conformance fixture drives it. Every DBA cycle,
each active ONU receives its share of the upstream line rate (idle frames
fill unused grants). The bits go through the technology's upstream FEC code
(RS(255,239), RS(248,232), RS(248,216) or the 50G-PON LDPC code) with
Poisson-distributed symbol errors per codeword. That yields the FEC, BIP-8 and
HEC counters and the error count behind SD / SF. A rogue ONU adds a 10^-6
error rate to the other ONUs on its port. GEM port upstream bytes are the
granted bytes the ONU had queued, because there is no data path.

## OMCI

The application owns OMCI; the driver only carries messages on the OMCC.
vpai's `omci.format` selects what crosses the PAI boundary:

| `omci.format` | `OMCI_FORMAT` | Northbound message |
| --- | --- | --- |
| `json` (default) | `JSON` | the simulator's JSON envelope ([simulator](simulator.md)), passed through unchanged |
| `g988` | `G988_BINARY` | 44-octet G.988 baseline message ([spec](spec.md) S-10.2) |

In `g988` mode vpai translates at its edge, because the simulator speaks
JSON on Kafka. A table of the G.988 managed entities the simulator models
(class, attribute index, size, access) drives the conversion: set, get and
AVC attribute masks with big-endian values, create with set-by-create
attributes in index order, and get responses that report attributes beyond
the 25 content octets as failed (result 9). MIB upload is the exception the
envelope forces: the simulator returns whole instances, so vpai collects the
upload once, splits it into G.988 upload-next responses (one instance per
response, attributes never split) and answers the application's upload-next
requests from that list. Extended messages fail with `NOT_SUPPORTED`. A
hardware driver hands the same 44 octets to the chip.

## DBA

The driver owns the DBA engine. `DbaProfile` carries the TR-385 / G.983.4
style traffic descriptor (fixed, assured, maximum, additional eligibility).
vpai implements a three-pass allocator per cycle (`dba_cycle_ms`): fixed
bandwidth first, then assured up to the reported queue occupancy, then the
remainder water-filled among non-assured / best-effort T-CONTs up to their
maximum. Grants are published as a `GrantBatch` on `dba.grants`.

## Versioning

`PAI_API_VERSION` is `major << 16 | minor`. The core refuses drivers with a
different major. Minor additions must be backward compatible:

- new object types, attributes, stats and notification types are appended;
- new function-table members are appended at the end of `pai_drv_api_t`
  and are optional (NULL = not supported); the core checks the driver's minor
  before touching them;
- a driver advertises optional behaviour through `query_object_support` and
  `query_attr_capability`, never through version checks in applications.

Vendor extensions use attribute IDs from `PAI_ATTR_CUSTOM_RANGE_START`
(0x10000000); the core passes them through without metadata validation.

The full set of rules, and what freezes at 1.0, is in
[abi-policy.md](abi-policy.md).

## Warm restart (API 0.2)

Modelled on SAI warm boot: a planned driver restart (software upgrade, crash
recovery of the control process) must not take subscribers down.

```mermaid
sequenceDiagram
  participant App
  participant Core as module pai
  participant Drv as driver
  App->>Core: shutdown_warm()
  Core->>Drv: shutdown_warm()
  Drv->>Drv: save object table to pai.state_path
  Note over Drv: PON keeps running, ONUs stay in O5
  App->>Core: Context::open(..., pai.warm_boot=1)
  Core->>Drv: initialize()
  Drv->>Drv: load state, every object unconfirmed
  App->>Core: create_* (replay intended configuration)
  Core->>Drv: create_object()
  Drv-->>App: restored object ID
  App->>Core: end_reconcile()
  Drv->>Drv: remove objects not replayed
```

- `shutdown_warm` (driver and `Context`) saves the object table: IDs,
  attributes, ONU-ID / Alloc-ID / GEM assignments, ONU activation results
  (EqD, keys) and counters. ONUs are not deactivated; afterwards every call on
  the old context fails with `Status::Uninitialized`.
- `initialize` with `pai.warm_boot=1` restores it. `PAI_OLT_ATTR_WARM_BOOT`
  tells the application whether a restore happened (no saved state, or state
  for another `olt_id`, means a cold start). A saved state is used once.
- During reconciliation (`PAI_OLT_ATTR_RECONCILING`), a create call whose
  identity attributes match an unconfirmed object returns that object's ID:
  PON port by index and technology, ONU by ONU-ID and serial number, T-CONT
  by Alloc-ID, GEM port by GEM ID and direction, DBA profile by identical
  parameters, transceiver by PON port. Other create-and-set attributes are
  applied as `set`. An identity mismatch (the ONU-ID now belongs to another
  serial number, say) removes the restored subtree and creates afresh.
  Attributes the application leaves unset keep their restored value, which is
  why `OnuSpec::admin_up` and `PonPortSpec::admin_up` are optional: a replayed
  `create_onu` followed by `activate()` is a no-op for an ONU in O5.
- `end_reconcile()` (or `pai.reconcile_window_ms` expiring; 0 = never)
  removes everything still unconfirmed, deactivating ONUs that were not
  replayed, and returns the count.
- Active ONUs resume keepalive immediately; ranging is not repeated and no
  state-change notification is emitted.

A cold `shutdown` on the other hand deactivates every ONU it registered so
the next driver instance rediscovers them.

Function-table members added in 0.2 (`shutdown_warm`, `reconcile_end`) are
only read from drivers whose minor version is at least 2;
`Context::supports_warm_restart()` reports the result.

## Type-B protection (API 0.2)

Type B protects the OLT port and the feeder fibre: two PON ports reach the
same ODN through a 2:N splitter, and one of them is active at a time
(G.984.1 / G.987.1 / G.9807.1). Switching criteria and operator commands
follow G.808.1 linear protection.

```mermaid
flowchart LR
  W["PonPort working"] --- S((2:N splitter))
  P["PonPort protect"] --- S
  S --- O1[ONU] & O2[ONU] & O3[ONU]
  G[ProtectionGroup] -.working.-> W
  G -.protect.-> P
  G --> O1 & O2 & O3
```

- A `ProtectionGroup` binds two idle PON ports of the same technology.
  ONUs are created with the group as parent (`ProtectionGroup::create_onu`);
  the member ports no longer accept ONUs of their own and cannot be removed
  while grouped. Discovery events for the ODN carry the working port.
- Signal fail (SF) is loss of all upstream on a port, i.e. the OLT-side view
  of a feeder cut. With SF on the active port and the other port healthy,
  the driver waits `hold_off_ms`, then switches. While the hold-off runs,
  per-ONU LOS detection is suspended so that a switchover is not reported as
  N independent ONU losses.
- On a switchover each operational ONU sees a downstream interruption (O6);
  the newly active port re-ranges it with Ranging_Time and it returns to O5
  with its ONU-ID, Alloc-IDs and GEM ports unchanged. Applications see
  `ProtectionSwitched{from, reason}` on the group (with `Event::pon` = the new
  active port) and an O5→O6→O5 pair per ONU, but no LOS and no T-CONT change.
- Request priority is lockout > forced switch > SF > manual switch >
  wait-to-restore. In revertive mode the group returns to working after it
  has been healthy for `wtr_sec`; non-revertive groups stay where they are.
  Signal degrade is not modelled.
- Both ports failed: no switch, and ONUs go LOS as on an unprotected PON.

vpai emulates the feeder cut with the `VPAI_PON_ATTR_TRUNK_FAIL` extension
attribute (upstream through the port stops and its oper status goes down).
Because the simulated ONUs have a single PON index, vpai addresses the ODN by
the working port's index whichever port is active; the protect port's own
index carries no traffic.

## NG-PON2 channel groups (API 0.3)

NG-PON2 stacks up to eight TWDM channel pairs on one ODN (G.989.1); each
channel termination is a PON port, and a tunable ONU works on one of them at
a time. A `ChannelGroup` collects the channel terminations of one ODN:

- PON ports join at creation (`PonPortSpec::channel_group`, `channel_id`).
  ONUs are created under the group (`ChannelGroup::create_onu`), so ONU-IDs,
  Alloc-IDs and GEM port IDs are allocated per group and survive a move.
- An ONU nobody has provisioned is found on the admin-up member with the
  lowest channel ID, and is activated there.
- `Onu::tune(ct)` sets `channel_termination`. The source port sends
  Tuning_Control (Request) with the target channel; once the ONU
  acknowledges, it is in O8 then O9 and the target ranges it with
  Ranging_Time, re-assigns its Alloc-IDs and sends Tuning_Control
  (Complete_d). `OnuTuned{from, success}` reports the outcome on the ONU. If
  the target never ranges the ONU, the source re-ranges it (rollback,
  `success = false`). An ONU created with `channel_termination` is tuned there
  as soon as it reaches O5, which is how an operator spreads ONUs over the
  channels.
- When a channel termination goes down its ONUs are lost (LOS) and, when
  they announce themselves again, are activated on the default member.
- A port can be in a channel group or a protection group, not both.

Wavelength assignment, channel profiles and inter-channel-termination
protocol (ICTP) are inside the driver: PAI exposes channels, not
wavelengths. As with protection, vpai's simulated ONUs have one PON index,
so every member sends and receives on the first member's index (the group's
wire) and which channel an ONU is on is the member holding its record; only
the default member sends the Burst_Profile beacon, so unprovisioned ONUs
are discovered once.

## C northbound (`libpai_c`)

`pai.h` exposes the core to languages that cannot import a C++ module. It is
a thin layer over `Context`, not a second implementation:

- **Types.** Values, attributes, notifications and status codes are the
  driver header's. A C application and a C driver therefore share one
  vocabulary, and `pai_attr_info` / `pai_attr_find` / `pai_stat_find` expose
  the core's metadata table (name, value kind, flags) so bindings can be
  generated or checked at run time.
- **Validation.** `pai_create`, `pai_set` and `pai_get` go through the same
  metadata checks as the C++ API. Standard attributes carry their kind in
  the metadata; driver extensions (`PAI_ATTR_CUSTOM_RANGE_START` and up) do
  not, so they go through `pai_set_custom` / `pai_get_custom` with the kind
  spelled out.
- **Errors.** Every call returns a `pai_status_t`; the message of the last
  failure is kept per thread (`pai_last_error`), as `errno` is.
- **Events.** `pai_open` subscribes to every notification and starts one
  thread per handle that runs the context's loop. It moves events into a
  bounded queue (65536; the oldest is dropped and counted in
  `pai_events_dropped`). `pai_next_event` pops with a timeout, so Go
  goroutines or Python threads poll without callbacks crossing the FFI. An
  OMCI_RX payload is copied into the caller's buffer, and a buffer that is
  too small returns `BUFFER_OVERFLOW` with the size needed, keeping the
  event queued. `pai_set_event_mask` filters by notification type.
- **Threads.** Object calls are safe from any thread (they reach the driver
  directly, as `Context`'s synchronous methods do); one thread at a time
  should drain events.
- **Symbols.** Only `pai_*` is exported (linker version script); the C++
  runtime of the core stays inside the library, so the caller needs no C++
  toolchain.

Not exposed: coroutine helpers (`Onu::activate`, `Onu::tune`, OMCI
request/response matching). A C application drives the same state machine
by setting `admin_state` / `channel_termination` and waiting for the
notifications; the conformance specification defines both.

## OpenOLT agent

`adapters/openolt` puts PAI under VOLTHA: `pai-openolt-agent` implements the
OpenOLT gRPC service (the API VOLTHA's openolt adapter speaks to an OLT's
agent) with the C API as its only dependency on PAI. Tech profile objects
become DBA profiles, T-CONTs and GEM ports; OpenOLT flows become PAI flows;
PAI notifications become indications. What OpenOLT expects from the OLT's
switch side (NNI traps, uplink packet out) goes to a SAI switch through the
host path when one is configured, and is otherwise acknowledged or reported
unimplemented, keeping the PAI / SAI split. The full mapping is in
[openolt.md](openolt.md). It is built when gRPC C++ is found
(`PAI_BUILD_OPENOLT`).

## Multiple OLT chips

One `Context` per chip instance. The driver configuration selects the
instance (`olt_id` for vpai; a PCI address or chip index for hardware
drivers). Contexts opened with the same `RunLoop*` share it, so an application
drives a whole shelf from one thread:

```cpp
pai::RunLoop loop;
auto a = pai::Context::open("vpai", {{"olt_id", "olt-1"}, ...}, &loop);
auto b = pai::Context::open("vpai", {{"olt_id", "olt-2"}, ...}, &loop);
loop.spawn(bring_up(**a));
loop.spawn(bring_up(**b));
```

- The core has no global state. Each context owns its driver instance and
  event hub; a hub outlives its context for callbacks already queued on the
  shared loop.
- A driver library is `dlopen`ed once per context; the loader shares the
  mapping, so the driver must keep its state per `pai_drv_ctx_t`. vpai's only
  process-wide state is the loopback transport's optional persist registry
  (keyed by `olt_id`, for warm-restart tests).
- Event dispatch indexes subscriptions by object, so per-ONU subscriptions
  (OMCI channels, activation waits) cost O(1) per event rather than a scan
  over every channel of the chip.
- On a shared bus, vpai drops another OLT's upstream traffic by Kafka key
  (`<olt>` or `<olt>/<pon>/<onu>`) before parsing it.

`paictl bringup --olt-ids a,b` brings up several OLTs concurrently on one
loop, and `OLTS=2 tests/e2e/run.sh` runs the full end-to-end suite against
two simulators (2 × 1024 ONUs).

## Flows and the mapping to SAI (API 0.2)

An OLT is a PON MAC in front of an Ethernet switch. PAI covers the PON side
and leaves the switch to SAI, so that one forwarding model serves both
switches and OLTs:

- A `Flow` (child of a `GemPort`) is an IEEE 802.1Q classifier (outer and
  inner VID, outer PCP, EtherType, priority) and one outer-tag operation
  (none, push, pop, translate). It says which frames of a subscriber travel
  on that GEM port, which also fixes the ONU and the Alloc-ID, so a PAI flow
  is the PON half of an OpenOLT flow.
- `GemPort.sai_bridge_port` binds the GEM port to the SAI bridge port
  (`SAI_BRIDGE_PORT_TYPE_SUB_PORT` on the PON port's SAI port, tagged with the
  flow's line-side VID) that stands for it in the switch. The driver keeps it
  opaque and only enforces that it is unique per OLT.
- `DbaProfile` carries the upstream bandwidth parameters SAI's scheduler
  objects cannot express, since the OLT grants upstream rather than
  scheduling it.

Rules a driver enforces, tested by the conformance suite: value ranges,
actions that fit the match (no pop or translate on untagged frames, push and
translate need a VID), no upstream flow on a downstream-only GEM port, and no
two flows with the same classifier and priority in one scope (the ONU for
upstream, the PON port for downstream, because that is where a real
classifier table lives). A GEM port with flows cannot be removed. Flows and
bridge-port bindings survive a warm restart like every other object; a
replayed flow with the same classifier but a different action replaces the
restored one.

vpai has no data plane, so flows are validated and stored but move no frames
(the host path below is the exception).
`paictl bringup` gives every ONU a 1:1 VLAN service (C-VID 10 translated to a
per-ONU line VID upstream and back downstream) and a bridge-port binding, and
its warm-restart check verifies that all flow IDs survive the restart.

The full object correspondence and a worked example are in
[sai-mapping.md](sai-mapping.md).

## Host path (API 0.4)

Subscriber protocols an OLT terminates or relays itself (EAPOL, DHCP relay
with option 82 / LDRA, IGMP / MLD proxy, PPPoE intermediate agent, TR-101 /
TR-156) need their frames lifted to the host and frames injected back. Some
OLTs lift them in the PON MAC, some in the switch behind it; PAI covers the
first and leaves the second to SAI host interface traps
([ADR 0005](adr/0005-host-path.md)):

- A `Trap` matches a protocol (or a custom EtherType / IP protocol / L4 port)
  and optionally an outer VID, in a scope: the OLT, a PON port, an ONU or a
  GEM port. The most specific scope wins. Its action is trap, copy or drop,
  with an optional rate limit in frames per second.
- Lifted frames arrive as `PacketReceived` on the GEM port they came in on,
  with the ONU and the trap, exactly as received (before the flow's tag
  operation). `GemPort::send_packet` sends a frame as it is to appear on the
  PON.
- `GemPort.internal_tag` is an optional VID, unique per PON port, that a
  driver whose PON MAC cannot lift frames itself pushes on frames it hands
  to the switch, so a switch-side trap can still name the GEM port when
  several share one VLAN (N:1).

`hostpath/` (`pai::hostpath`, C++20 over the C API, `PAI_BUILD_HOSTPATH`)
puts one API over both kinds of hardware. A `Backend` lifts frames from
subscribers, from uplinks or both; `PonBackend` is the PON MAC through PAI
traps, and `SaiBackend` (`pai/hostpath/sai.h`, `PAI_HOSTPATH_SAI`, Linux)
is the switch: it loads a SAI library at run time, turns each rule into an
ACL entry with a user-defined trap (and its own trap group and policer when
rated) on the port's ingress ACL, reads and writes frames on per-port
hostif netdevs, and matches each frame read again against its rules to know
which one lifted it. Its tests run against the SAI virtual switch
(`tests/saivs`, image `docker/Dockerfile.saivs`). `HostPath` sends a
subscriber rule to the first backend that lifts subscriber frames and accepts it (a backend that cannot honour a
rule answers `NOT_SUPPORTED` and the next one is tried; nothing is widened),
an uplink rule to a backend that lifts uplink frames, and installs a set of
rules all or nothing. Applications bind GEM ports to UNIs
(`UniBinding`: the GEM port, its subscriber VID and, for a switch backend,
its line VID or internal tag); every `Packet` then carries the PON port,
ONU, GEM port and UNI. A frame lifted in the switch is attributed through
its internal tag, or its line VID when only one GEM port on the PON port
uses it; otherwise it is counted as unresolved and dropped.

Both are optional (`Context::supports_host_path`). vpai matches traps
against frames that the simulated ONUs send on `pkt.upstream` and sends
downstream frames on `pkt.downstream`; frames no trap lifts are counted on
the GEM port and dropped. A frame sent on a GEM port reaches the simulated
ONU only while the ONU is in O5. With `switch.netdev.<index>` set, vpai
also plays the PON MAC's port towards the switch on that netdev: upstream
frames no trap lifts leave after their flow and internal tag (dropped when
neither matches), and frames read from it reach the GEM port their internal
tag names, or else the one an untagged GEM port's downstream flow selects.

For N:1 the switch's rules on a GEM port match the internal tag as outer VID
and the GEM port's line VID (the subscriber VID after its upstream flow) as
inner VID. `HostPath` places such a rule again whenever a `UniBinding` of
the GEM port changes, undoes the line tag on lifted frames before
delivering them, and builds it (then the internal tag) on frames sent to
the subscriber.

## Multicast GEM ports (API 0.5)

A multicast stream crosses the PON once: the OLT sends it on one GEM port
that every ONU receives, and each ONU passes it to a UNI only when OMCI has
configured it to (multicast GEM interworking termination point, multicast
operations profile, G.988). PAI models the GEM port; the ONU side stays the
application's OMCI.

- A multicast GEM port is a `GemPort` whose parent is a `PonPort`
  (`PonPort::create_multicast_gem_port`, S-8.29): downstream only, never
  encrypted, its ID in the PON port's GEM port ID space, `tcont` null. It
  is optional; `Context::supports_multicast_gem` reads
  `PAI_OLT_ATTR_MULTICAST_GEM`.
- Its downstream flows select which frames from the switch go on it, as on
  any GEM port; replication to the PON ports a group reaches is the
  switch's (SAI L2MC / IPMC groups).
- `packet_send` on it needs only the PON port enabled.

vpai sends such a frame on `pkt.downstream` flagged multicast, and the
simulator delivers it to every O5 ONU of the PON with a GEM port network
CTP for that GEM port ID.

## Testing strategy

| Level | What | Where |
| --- | --- | --- |
| Unit | serial numbers, metadata tables, run loop, core validation against a mock driver, C99 header compile, vpai G.988 OMCI codec, vpai upstream FEC model and SD / SF detector | `tests/unit` |
| Conformance | tiered (core, alarms, flow, protection, twdm, host-path, multicast, warm-restart): activation, provisioning, ID ranges, dependencies, OMCI passthrough, authentication, admin down, LOS, dying gasp, feeder cut, PHY counters, SD / SF, rogue ONU, deactivation failure, Type-B switchover and commands, NG-PON2 channel groups and tuning, flow rules and conflicts, traps, frame lifting and injection, multicast GEM ports, warm restart (including flows, traps and multicast GEM ports); runs against any driver, with physical stimuli from a test fixture ([conformance](conformance.md)) | `tests/conformance` |
| Tool | `paictl bringup` over vpai's loopback transport with 64 ONUs and G.988 binary OMCI; Type-B switchover and revert plus a warm restart of 32 provisioned ONUs; two OLTs on one run loop | `tests/CMakeLists.txt` |
| End-to-end | `paictl bringup` over Kafka against pai-onusim with 1024 ONUs and G.988 binary OMCI (`OMCI_FORMAT=json` for the envelope), plus LOS, dying gasp, deactivation failure, a Type-B switchover of 64 ONUs and a warm restart under the live PON; `OLTS=2` repeats all of it on two OLTs at once | `tests/e2e/run.sh` |
