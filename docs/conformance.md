# Driver conformance

`pai-conformance` checks a driver against the [driver specification](spec.md). It is a
GoogleTest program built from `tests/conformance` and installed to `bin/`. It
groups its tests into tiers, and a driver claims a tier for an API version
when every test in that tier passes.

## Tiers

| Tier | Suites | What it covers | Needs |
| --- | --- | --- | --- |
| core | `Core` | identity and capability queries, discovery and activation to O5, T-CONT / GEM provisioning, ONU-ID / serial number rules, removal order, OMCI passthrough (MIB upload), serial-number and password authentication, deactivation, upstream bit counter, SD / SF threshold validation | nothing beyond the driver |
| alarms | `Alarms` | LOS raised and cleared, dying gasp on power loss, re-activation on power return, LOS for every ONU on a feeder cut, SD / SF following the upstream bit error rate, rogue ONU, deactivation failure | a fixture |
| flow | `Flows` | flow creation and read-back, rule validation, classifier conflicts per scope, GEM port dependencies, SAI bridge port binding | `PAI_OBJECT_TYPE_FLOW` |
| protection | `Protection` | Type-B switchover on signal fail, revertive WTR, operator commands (forced switch, clear, lockout) | `PAI_OBJECT_TYPE_PROTECTION_GROUP`; a fixture for the signal-fail test |
| twdm | `Twdm` | NG-PON2 channel group rules (channel IDs, ID uniqueness across the group, membership), tuning an ONU between channel terminations and back, tuning at creation, recovery on another channel when one goes down | `PAI_OBJECT_TYPE_CHANNEL_GROUP`; NG-PON2 ports 0 and 1 on one ODN |
| host-path | `HostPath` | trap creation, validation and match uniqueness, frames lifted with their GEM port, ONU and trap, most specific scope winning, rate limiting, downstream injection, internal tag uniqueness per PON port | `PAI_OBJECT_TYPE_TRAP` and `packet_send`; a fixture that sends upstream frames |
| multicast | `Multicast` | multicast GEM ports on a PON port: downstream only, not encrypted, GEM port ID shared with the ONUs' GEM ports, `packet_send` without an ONU in O5, downstream flows competing with the PON port's, removal order | `PAI_OLT_ATTR_MULTICAST_GEM`; `packet_send` and `PAI_OBJECT_TYPE_FLOW` for some checks |
| multi-olt | `MultiOlt` | three instances of the driver on one run loop | the default configuration (skipped with `PAI_CONFORMANCE_CONFIG`) |
| warm-restart | `WarmRestart` | cold start without saved state, ONUs kept in O5 with the same IDs, reconciliation of T-CONTs, GEM ports, flows, bridge ports, channel groups, traps and internal tags | `shutdown_warm`, `reconcile_end` |

Each tier gets one verdict:

- **PASS**: every test ran and passed.
- **PARTIAL**: nothing failed, but some tests were skipped (an optional
  object type is missing, or the fixture cannot perform an action).
- **NOT TESTED**: every test was skipped.
- **FAIL**: at least one test failed.

Only PASS counts as a claim.

## Running it

```sh
PAI_CONFORMANCE_DRIVER=mychip \
PAI_CONFORMANCE_CONFIG="device=/dev/mychip0" \
PAI_CONFORMANCE_FIXTURE=/opt/lab/libpai_fixture_mylab.so \
PAI_CONFORMANCE_REPORT=report.json \
  pai-conformance
```

| Variable | Meaning | Default |
| --- | --- | --- |
| `PAI_CONFORMANCE_DRIVER` | driver name (looked up like `Context::open`) or path | `vpai` |
| `PAI_CONFORMANCE_CONFIG` | driver configuration, `k=v,k=v` | vpai in-process loopback |
| `PAI_CONFORMANCE_TECH` | `gpon`, `xgpon`, `xgspon`, `ngpon2` or `50gpon`; the twdm tier always uses `ngpon2` | `xgspon` |
| `PAI_CONFORMANCE_FIXTURE` | fixture library path, or `none` | `libpai_fixture_<driver>.so` next to the driver, on `PAI_DRIVER_PATH`, or in `<libdir>/pai` |
| `PAI_CONFORMANCE_FIXTURE_CONFIG` | fixture configuration, `k=v,k=v` | empty |
| `PAI_CONFORMANCE_REPORT` | write the JSON report to this file | none |

The test bed needs:

- PON ports 0 and 1 of the chip connected to the same 2:N splitter (Type-B
  protection), with at least four ONUs behind it. For the twdm tier, ports 0
  and 1 are NG-PON2 channel terminations on one ODN with tunable ONUs.
- ONUs that announce themselves without pre-provisioning, and whose password
  (for the password test) is their serial number as text.
- No other application driving the chip.

`MultiOlt` opens three instances with the default configuration and is
skipped when `PAI_CONFORMANCE_CONFIG` is set; it has a tier of its own so
that a hardware driver can still pass core.

## Fixtures

Some tests need something to happen on the fibre: an ONU losing signal or
power, or a feeder being cut. No PAI function does that, so the runner asks a
fixture, a shared library implementing `include/pai/test/pai_fixture.h`:

| Action | Effect expected by the tests |
| --- | --- |
| `PAI_FIXTURE_ONU_LOS` | the ONU loses downstream signal briefly and recovers |
| `PAI_FIXTURE_ONU_POWER_OFF` / `_ON` | the ONU sends dying gasp and goes silent / comes back |
| `PAI_FIXTURE_FEEDER_CUT` / `_RESTORE` | the feeder of one PON port is cut / restored |
| `PAI_FIXTURE_ONU_SIGNAL_DEGRADE` / `_FAIL` / `_RESTORE` | the ONU's upstream reaches a pre-FEC bit error rate of about 10^-7 / 10^-4 / is clean |
| `PAI_FIXTURE_ONU_ROGUE_START` / `_STOP` | the ONU transmits outside its grants / stops |
| `PAI_FIXTURE_ONU_IGNORE_DEACTIVATE` / `_OBEY_DEACTIVATE` | the ONU stops / resumes acting on Deactivate_ONU-ID |

The host-path tests also need subscriber frames sent upstream from an ONU's
UNI. Fixture version 2 adds an optional `send_upstream(target, gem_id,
frame)`; a fixture without it (or a version 1 fixture) skips those tests.

Each action names its target by PON port index and object, and for ONU
actions by ONU-ID and serial number. A lab fixture typically maps the serial
number to a power relay and the PON index to an optical switch, and the
signal actions to a variable optical attenuator in the ONU's drop. The rogue
and deactivation actions need an ONU with a test mode for them. A fixture for
a simulated chip can use the host callbacks to set the driver's own vendor
attributes; `drivers/vpai/fixture.cpp` does that with vpai's test hooks. A
fixture reports the actions it supports, and the runner skips the tests that
need the others. `close` undoes whatever is still in effect.

## Report

The summary is printed at the end of every run:

```text
PAI conformance: PAI vpai virtual OLT (driver vpai 0.5.0)
  core          PASS       10 passed, 0 failed, 0 skipped
  alarms        PASS       6 passed, 0 failed, 0 skipped
  flow          PASS       5 passed, 0 failed, 0 skipped
  protection    PASS       2 passed, 0 failed, 0 skipped
  twdm          PASS       2 passed, 0 failed, 0 skipped
  host-path     PASS       6 passed, 0 failed, 0 skipped
  multicast     PASS       2 passed, 0 failed, 0 skipped
  warm-restart  PASS       6 passed, 0 failed, 0 skipped
  multi-olt     PASS       1 passed, 0 failed, 0 skipped
```

With `PAI_CONFORMANCE_REPORT`, the same summary is written as JSON, with the
API version, the driver identity (`PAI_OLT_ATTR_VENDOR`, `_MODEL`,
`_DRIVER_VERSION`), the fixture, and every test's status, the spec clauses
it covers, and the reason for each skip or failure. The format, the lab
test bed and how to publish a claim are in [certification](certification.md).
