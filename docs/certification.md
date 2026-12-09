# Certification

A driver is **PAI conformant** for an API version, a PON technology and a set
of tiers when a published `pai-conformance` report shows PASS for each of
those tiers. This page describes the lab test bed that produces such a
report, how to describe it, and how to publish the claim. The tiers and the
runner are described in [conformance](conformance.md).

## Reference test bed

```mermaid
flowchart LR
  Host["test host: pai-conformance, driver, fixture"] --> OLT["OLT under test"]
  OLT -->|PON 0| SW0["optical switch"]
  OLT -->|PON 1| SW1["optical switch"]
  SW0 --> SPL["2:N splitter"]
  SW1 --> SPL
  SPL --> V1["attenuator"] --> O1["ONU 1"]
  SPL --> V2["attenuator"] --> O2["ONU 2"]
  SPL --> V3["attenuator"] --> O3["ONU 3"]
  SPL --> V4["attenuator"] --> O4["ONU 4"]
  Host -.-> Relay["power relay, one outlet per ONU"]
  Host -.-> SW0
  Host -.-> SW1
  Host -.-> V1
  Relay -.-> O1
```

| Item | Requirement | Used by |
| --- | --- | --- |
| OLT | PON ports 0 and 1 of the chip under test, of the claimed technology | all tiers |
| Feeders | ports 0 and 1 both reach one 2:N splitter (Type-B protection), each through an optical switch that can open the feeder | `alarms` (feeder cut), `protection` |
| ONUs | at least four, of the claimed technology, announcing themselves without pre-provisioning; password (registration ID) equal to the serial number as text | all tiers |
| Power relay | one outlet per ONU | `alarms` (dying gasp, power return) |
| Attenuators | a variable optical attenuator in each ONU's drop, able to reach a pre-FEC BER of about 10^-7 and 10^-4 upstream, and loss of signal | `alarms` (LOS, signal degrade and fail) |
| ONU test mode | an ONU that can transmit outside its grants and ignore Deactivate_ONU-ID | `alarms` (rogue ONU, deactivation failure) |
| Subscriber frames | a traffic generator or ONU test mode that sends a given Ethernet frame on a given GEM port | `host-path` |
| NG-PON2 | ports 0 and 1 as channel terminations on one ODN, with tunable ONUs | `twdm` |

Nothing else may drive the OLT during a run. Optical levels are set so that
all ONUs range with margin when the attenuators are at 0 dB.

## Fixture

The runner produces stimuli through a fixture ([conformance](conformance.md#fixtures)).
`libpai_fixture_command.so`, installed with PAI, hands each one to a lab
script, so a bed can be driven by the tools it already has:

```sh
PAI_CONFORMANCE_FIXTURE=libpai_fixture_command.so
PAI_CONFORMANCE_FIXTURE_CONFIG=script=/opt/lab/pon-bed,timeout_ms=10000
```

| Call | Meaning |
| --- | --- |
| `<script> actions` | prints the supported actions, one per line |
| `<script> <action> <pon> <onu-id> <sn>` | applies the action; exit status 0 on success |
| `<script> send-upstream <pon> <onu-id> <sn> <gem> <frame hex>` | the ONU sends the frame upstream on that GEM port |

Actions: `onu-los`, `onu-power-off`, `onu-power-on`, `feeder-cut`,
`feeder-restore`, `onu-signal-degrade`, `onu-signal-fail`,
`onu-signal-restore`, `onu-rogue-start`, `onu-rogue-stop`,
`onu-ignore-deactivate`, `onu-obey-deactivate`, `send-upstream`. Serial
numbers are the vendor ID and eight hex digits (`ABCD0000001F`). The script
runs without a shell and inherits the runner's environment. When a test ends,
the fixture undoes what is still in effect with the inverse actions.
`share/pai/fixtures/lab-script.example` is a template that maps serial
numbers to relay outlets and attenuator channels and PON ports to optical
switch ports.

A lab may write its own fixture against `include/pai/test/pai_fixture.h`
instead.

## Test bed description

`PAI_CONFORMANCE_TESTBED` names a JSON file that the report embeds. It
should identify everything a reader needs to reproduce the run:

```json
{
  "lab": "Example lab, Building 2",
  "date": "2026-12-09",
  "olt": {"chip": "...", "board": "...", "firmware": "...", "driver_build": "..."},
  "onus": [{"vendor_id": "ABCD", "model": "...", "firmware": "...", "count": 4}],
  "optics": {"splitter": "1:8", "feeder_loss_db": 3.5, "drop_loss_db": 17},
  "equipment": {"power_relay": "...", "optical_switch": "...", "attenuator": "..."},
  "fixture": "libpai_fixture_command.so with pon-bed rev 3",
  "notes": ""
}
```

## Running a claim

```sh
PAI_CONFORMANCE_DRIVER=mychip \
PAI_CONFORMANCE_CONFIG="device=/dev/mychip0" \
PAI_CONFORMANCE_TECH=xgspon \
PAI_CONFORMANCE_FIXTURE=libpai_fixture_command.so \
PAI_CONFORMANCE_FIXTURE_CONFIG=script=/opt/lab/pon-bed \
PAI_CONFORMANCE_TESTBED=/opt/lab/testbed.json \
PAI_CONFORMANCE_REPORT=report.json \
  pai-conformance
pai-conformance-report report.json -o report.md
```

Use a `pai-conformance` built from the PAI release of the claimed API
version. A claimed tier must pass in three consecutive runs on the same bed;
submit the last one. Values of configuration keys that look like credentials
are redacted in the report; check it for anything else that must not be
published before submitting it.

## Report

The JSON report follows [conformance-report.schema.json](conformance-report.schema.json)
(`"schema": "pai-conformance-report/1"`): runner and API version,
technology, driver identity, redacted driver and fixture configuration, the
test bed description, every test with its status, duration, spec clauses
and the reason for a skip or failure, the verdict per tier, and `claim`:
exactly the tiers that passed. `pai-conformance-report` checks the report's
consistency and renders it as Markdown.

## Publishing a claim

Open a pull request that adds `docs/claims/<vendor>-<model>-<api version>-<tech>.json`
(the report) and the rendered `.md` next to it, and a line in
`docs/claims/README.md`. Maintainers check the report with
`pai-conformance-report`, and may ask for a rerun or for access to the bed
to reproduce it ([governance](../GOVERNANCE.md#conformance-claims)). A claim
holds for the API version it names; a new minor version needs a new run.

## Simulated test bed

`CLIENT=conformance tests/e2e/run.sh` runs this whole path against vpai over
Kafka, with `libpai_fixture_command.so` driving `pai-onusim` as the test bed
through `tests/fixture/onusim-bed` and `tests/fixture/onusim-bed.json` as
the description. The simulator offers LOS, power and upstream frames but no
feeder cut, attenuation or ONU test modes, so those tests are skipped:

```text
PAI conformance: PAI vpai virtual OLT (driver vpai 0.6.0)
  core          PASS       10 passed, 0 failed, 0 skipped
  alarms        PARTIAL    2 passed, 0 failed, 4 skipped
  flow          PASS       5 passed, 0 failed, 0 skipped
  protection    PARTIAL    1 passed, 0 failed, 1 skipped
  twdm          PASS       2 passed, 0 failed, 0 skipped
  host-path     PASS       6 passed, 0 failed, 0 skipped
  multicast     PASS       2 passed, 0 failed, 0 skipped
  warm-restart  PASS       6 passed, 0 failed, 0 skipped
  multi-olt     NOT TESTED 0 passed, 0 failed, 1 skipped
```
