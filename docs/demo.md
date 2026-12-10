# Demo

One command shows what a PON MAC vendor gets by writing one PAI driver: an
application, VOLTHA's southbound and the conformance suite run on it
unchanged.

```sh
demo/run.sh            # acts 1 to 4, about a minute after the first build
demo/run.sh --step     # pause before each act, for presenting
demo/run.sh --voltha   # add act 5 (pulls the VOLTHA and ONOS images)
ONUS=1024 PONS=16 demo/run.sh
```

It needs Docker. The first run builds the `pai-dev` image and the tree
(`build/dev`); act logs go to `build/dev/demo`.

## What is real and what is simulated

```mermaid
flowchart TB
  subgraph above["Unchanged software above PAI"]
    App["paictl (PAI C++ API)"]
    Agent["pai-openolt-agent (OpenOLT gRPC)"]
    Conf["pai-conformance"]
    Voltha["VOLTHA + ONOS (act 5)"]
  end
  Voltha --> Agent
  App --> PAI["PAI core + driver API (pai_drv.h)"]
  Agent --> PAI
  Conf --> PAI
  PAI --> Vpai["vpai: virtual OLT driver"]
  Vpai <-->|"PLOAM, OMCI, DBA, frames over Kafka"| Sim["pai-onusim: simulated ONUs"]
  Conf -. fixture script .-> Sim
```

The software above the PAI API is the same that would run on a real OLT.
`vpai` stands in for a vendor's driver: it is a complete PAI driver whose
"chip" exchanges PLOAM, OMCI and DBA messages with `pai-onusim` over Kafka
instead of light on a fibre. The simulated ONUs follow G.9807.1 activation
and answer OMCI with a G.988 MIB, so the driver runs the real protocol
state machines; only the optics are missing.

## Acts

**1. A PAI application brings up the ONUs and rides out faults.** `paictl`
is written against the PAI API only. It discovers and activates every ONU
(serial number, ONU-ID, ranging), uploads each OMCI MIB, and creates
T-CONTs, GEM ports and flows. Then it breaks things: LOS on one ONU, a
power-off with dying gasp on another, an ONU that ignores Deactivate_ONU-ID,
a feeder cut under Type-B protection (the ONUs move to the protect port
without LOS), and a warm restart of the driver where every ONU stays in O5
and keeps its object ID. The act prints activation latency, recovery times
and switchover times.

**2. VOLTHA's southbound on any PAI driver.** `pai-openolt-agent` serves
`openolt.proto` on top of PAI, so VOLTHA's openolt adapter can manage an OLT
whose vendor ships a PAI driver rather than an OpenOLT agent. A client makes
the calls the adapter makes: ONU activation, OMCI, tech profile (T-CONTs,
GEM ports), flows, statistics and ONU removal ([mapping](openolt.md)).

**3. The conformance suite judges the driver.** `pai-conformance` runs
against `vpai` with the simulator as the test bed. A fixture script cuts
fibres and powers ONUs off through the simulator's HTTP API, where a lab
script would drive power outlets and optical switches
([certification](certification.md)). Tests needing a stimulus that
interface cannot apply (attenuator, rogue transmitter, an ONU ignoring
Deactivate_ONU-ID, feeder switch, second OLT) are skipped, and their tiers
reported as partial or not tested rather than passed. Act 1 applies some of
these through vpai's own test hooks, and so does the in-tree conformance run
(`ctest -L conformance`).

**4. The claim.** `pai-conformance-report` checks the report and renders the
Markdown a vendor publishes with a claim in [docs/claims](claims/README.md).

**5. VOLTHA and ONOS (`--voltha`).** Unmodified VOLTHA (rw-core, openolt and
openonu adapters) manages two PAI OLTs through `pai-openolt-agent`, and ONOS
with the access apps provisions a subscriber on every UNI and removes them
again. Then the simulator powers one ONU off: vpai raises dying gasp and
LOS, the agent passes them on as OpenOLT alarm indications, and VOLTHA
publishes `ONU_DYING_GASP_RAISE_EVENT` and `ONU_LOSS_OF_SIGNAL_RAISE_EVENT`
on `voltha.events` and shows the ONU `UNREACHABLE`. Powered on, the ONU
activates again, both alarms clear and VOLTHA has it `ACTIVE REACHABLE`.
Protection switchover stays in act 1: OpenOLT has no protection, so VOLTHA
cannot show it. Act 5 needs `voltctl` on `PATH` and access to the VOLTHA
images.

## For a vendor

What a vendor writes is one shared library implementing `pai_drv.h` for its
PON MAC (the [driver skeleton](../examples/driver-skeleton) is the starting
point). The programs of acts 1 to 4 take that library in place of `vpai`
(`paictl --driver`, `pai-openolt-agent --driver`, `PAI_CONFORMANCE_DRIVER`),
with real ONUs and the lab script of the [certification](certification.md)
test bed in place of the simulator.
