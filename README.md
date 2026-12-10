# PAI — PON Abstraction Interface

A vendor-neutral programming interface for PON OLT chips, in the spirit of
[SAI](https://github.com/opencomputeproject/SAI) for switch ASICs. Covers the
ITU-T family (GPON, XG-PON, XGS-PON, NG-PON2) at the level of a PON chip
SDK, the OpenOLT agent's southbound: the driver runs activation, ranging,
PLOAM, DBA and key exchange; the application manages objects and reacts to
events.

- Northbound: C++26 module `pai` with coroutines (`import pai;`), and a C
  API ([`pai.h`](include/pai/pai.h), `libpai_c`) over it for Go, Python and
  other languages with a C FFI.
- Southbound: C99 header [`pai_drv.h`](include/pai/drv/pai_drv.h); a driver
  is a shared library exporting `pai_drv_get_api`, so vendors can stay on
  C or C++14/17.
- `vpai`: a virtual chip that speaks PLOAM/OMCI/DBA as JSON over Kafka (or an
  in-process loopback) for testing without hardware, and `pai-onusim`, the
  simulated ONUs on the other side ([simulator](docs/simulator.md)).

Features since 0.1, all implemented in vpai and covered by the conformance
suite (the Kafka end-to-end test adds what the simulator models):

- Warm restart: save the driver state, restart without touching the ONUs,
  replay the configuration and reconcile.
- Type-B PON protection: working/protect port pairs, switchover on signal
  fail, revertive WTR, G.808.1 operator commands.
- Multiple OLT chips: one `Context` per chip, several sharing one run loop.
- Flows and SAI: IEEE 802.1Q classifier and tag operations on GEM ports,
  with each GEM port bound to a SAI bridge port; the forwarding side stays
  in SAI ([mapping](docs/sai-mapping.md)).
- G.988 binary OMCI (0.3 in vpai): 44-octet baseline messages at the PAI
  boundary, translated to the simulator's envelope inside vpai.
- PHY performance monitoring (0.3): upstream FEC, BIP-8 and HEC counters per
  ONU and PON port, GEM port counters, SD / SF alarms against configurable
  BER thresholds, rogue ONU and deactivation failure detection.
- NG-PON2 TWDM (0.3): channel groups of channel terminations on one ODN,
  ONU tuning between them with rollback, IDs unique per group.
- C API (0.3): `pai.h` / `libpai_c` for C, Go (cgo) and Python (ctypes).
- OpenOLT agent (0.3): `pai-openolt-agent` serves VOLTHA's OpenOLT gRPC
  API on any PAI driver ([mapping](docs/openolt.md)), tested against VOLTHA
  (rw-core, openolt and openonu adapters) with two OLTs, and with ONOS
  provisioning a subscriber on each of 256 ONUs.
- Host path (0.4): traps that lift subscriber protocols (EAPOL, DHCP, IGMP,
  PPPoE...) to the host and frame injection on a GEM port; `hostpath/` puts
  PAI traps and SAI host interface traps behind one API, for 1:1 and N:1
  VLANs ([design](docs/design.md#host-path-api-04)).
- Multicast GEM ports (0.5, optional): a downstream-only GEM port on a PON
  port, sent once for all ONUs; the OpenOLT agent maps multicast groups and
  flows onto them.
- Disabled ONUs (0.6): `disabled` denies an ONU's serial number upstream
  access (Disable_Serial_Number, O7) until it is cleared.
- OpenOLT driver (0.6): `libpai_drv_openolt` puts the PAI object model in
  front of any OpenOLT agent (BBSim, a hardware OLT's agent, or
  `pai-openolt-agent`): PON ports, ONUs, T-CONTs, GEM ports, OMCI, alarms,
  statistics, flows, traps and the host path, checked by the conformance
  suite against both `pai-openolt-agent` and BBSim
  ([OpenOLT](docs/openolt.md#pai-driver-over-an-openolt-agent)).
- Multicast replication in the switch (0.6): SAI L2MC groups on the
  multicast VLAN, programmed by the OpenOLT agent from multicast flows
  ([SAI mapping](docs/sai-mapping.md#multicast-replication-on-the-switch)).
- SAI PON prototype (0.6): `libpai-sai-pon` implements SAI's experimental
  PON API on PAI's C API for its core objects
  ([SAI mapping](docs/sai-mapping.md#a-prototype-on-pai)).

## Layout

| Path | Content |
| --- | --- |
| `include/pai/drv/pai_drv.h` | driver ABI (C99) |
| `include/pai/pai.h`, `src/capi/` | northbound C API (`libpai_c`) |
| `modules/pai/` | the `pai` module interface |
| `src/core/` | metadata, driver loading, validation, event dispatch |
| `drivers/vpai/` | virtual chip driver (C++17) |
| `drivers/openolt/` | driver for an OLT running an OpenOLT agent ([OpenOLT](docs/openolt.md#pai-driver-over-an-openolt-agent)) |
| `tools/paictl/` | command line client |
| `tools/onusim/` | `pai-onusim`: simulated ONUs on Kafka for vpai ([simulator](docs/simulator.md)) |
| `adapters/openolt/` | OpenOLT gRPC agent on the C API |
| `third_party/voltha-protos/` | OpenOLT protos, vendored unmodified (Apache-2.0) |
| `tests/` | unit, conformance, package, e2e |
| `examples/` | minimal C99 driver, C++ application, C and Python (ctypes) clients of the C API |
| `docs/` | [driver spec](docs/spec.md), [design](docs/design.md), [object model](docs/object-model.md), [standards mapping](docs/standards-mapping.md), [SAI mapping](docs/sai-mapping.md), [OpenOLT agent](docs/openolt.md), [ABI policy](docs/abi-policy.md), [conformance](docs/conformance.md), [certification](docs/certification.md), [demo](docs/demo.md), [simulated ONUs](docs/simulator.md), [ADRs](docs/adr) |

## Build

The host compiler must support C++26 modules (GCC 15, CMake 3.30+, Ninja).
gRPC C++ is optional (the OpenOLT agent is skipped without it). The dev
image has everything; behind a slow Debian mirror add
`--build-arg DEBIAN_MIRROR=http://<mirror>/debian`:

```sh
docker build -t pai-dev -f docker/Dockerfile.dev docker
docker run --rm -v "$PWD:/src" pai-dev sh -c \
  'cmake --preset dev && cmake --build --preset dev && ctest --preset dev'
```

The host path's SAI switch backend is tested against the SAI virtual switch
(its library comes from the `docker-sonic-vs` image); those tests are
skipped in the dev image:

```sh
docker build -t pai-saivs -f docker/Dockerfile.saivs docker
docker run --rm --cap-add NET_ADMIN --device /dev/net/tun -v "$PWD:/src" -w /src \
  pai-saivs build/dev/tests/pai_saivs_tests
```

## Try it

`demo/run.sh` runs the whole story in about a minute: an application, the
OpenOLT agent and the conformance suite on one driver, ending in a
publishable claim ([demo](docs/demo.md)). `demo/run.sh --voltha` adds VOLTHA
and ONOS on two OLTs, where an ONU's power-off shows up as dying gasp and
LOS events and its power-on clears them.

```sh
# In-process loopback, 64 ONUs on 2 PONs, with OMCI MIB upload and a LOS / dying-gasp check
build/dev/tools/paictl/paictl bringup --driver build/dev/drivers/vpai/libpai_drv_vpai.so \
  -c transport=loopback -c loopback.onus=64 -c loopback.pons=2 \
  --pons 2 --onus 64 --mib-upload --fault-test

# Against pai-onusim over Kafka (1024 ONUs, 16 PONs)
tests/e2e/run.sh

# Two OLTs at once (two simulators), one run loop
OLTS=2 tests/e2e/run.sh

# The OpenOLT driver against BBSim (Docker), conformance core, flow and host-path tiers
tests/openolt/bbsim.sh
```

Reference run (WSL2 laptop, pai-onusim, 1024 ONUs on 16 XGS-PON ports):

- Bring-up takes 4.4 s end to end. Every ONU is discovered, activated to O5,
  given a T-CONT, a GEM port bound to a SAI bridge port and two flows, and
  MIB-uploaded over OMCI. Per-ONU activation p99 is 649 ms.
- LOS (`inject_los`) and dying gasp (`onu_power_off`) are both reported, and
  the ONUs re-activate. An ONU ignoring Deactivate_ONU-ID raises DF, which
  clears once it complies.
- A Type-B switchover of 64 ONUs switches in under 100 ms, with all of them
  back in O5 within about 120 ms and no LOS.
- A warm restart under the live PON keeps all 1024 ONUs in O5 with the same
  object and flow IDs and no events.

With `OLTS=2`, both OLTs (2 × 1024 ONUs) pass the same checks concurrently in
about 13 s.

## API at a glance

```cpp
import pai;
using namespace std::chrono_literals;

pai::Task<int> bring_up(pai::Context& ctx) {
    auto profile = ctx.create_dba_profile({.assured_bps = 10'000'000, .max_bps = 100'000'000});
    auto pon = ctx.create_pon_port({.index = 0, .tech = pai::Tech::XgsPon, .admin_up = true});
    auto disc = ctx.subscribe({.kinds = pai::EventFilter::bit(pai::EventKind::OnuDiscovered)});

    auto ev = co_await disc.next(10s);
    auto onu = pon->create_onu({.serial = ev->as<pai::OnuDiscovered>()->serial, .onu_id = 1});
    if (auto r = co_await onu->activate(); !r) co_return 1;   // PLOAM + ranging in the driver
    auto tc = onu->create_tcont({.alloc_id = 1025, .dba_profile = profile->id()});
    auto gem = tc->create_gem_port({.gem_id = 1025});
    // C-VID 10 from the subscriber rides the PON as VID 101.
    gem->create_flow({.direction = pai::FlowDirection::Upstream, .match_outer_vid = 10,
                      .action = pai::VlanAction::Translate, .action_vid = 101});
    co_return 0;
}

int main() {
    auto ctx = pai::Context::open("vpai", {{"transport", "loopback"}});
    return (*ctx)->loop().block_on(bring_up(**ctx));
}
```

## Install

```sh
cmake --install build/dev --prefix /opt/pai
```

This installs the driver header, the `pai` module interfaces and core
library, a CMake package and `pai-drv.pc`. A driver needs only the header:

```cmake
find_package(pai 0.6 REQUIRED)
add_library(pai_drv_mychip SHARED mychip.c)
target_link_libraries(pai_drv_mychip PRIVATE pai::drv_abi)
install(TARGETS pai_drv_mychip DESTINATION ${PAI_DRIVER_DIR})
```

```sh
cc -std=c99 -shared -fPIC $(pkg-config --cflags pai-drv) mychip.c -o libpai_drv_mychip.so
```

An application links `pai::core` and does `import pai;`. It must be built
with the same compiler and with `CXX_EXTENSIONS OFF`. Complete examples are in
[`examples/driver-skeleton`](examples/driver-skeleton) (C99) and
[`examples/app`](examples/app), and `tests/package/run.sh` builds both
against a staged install.

### From C, Go or Python

`libpai_c` wraps a `Context` behind an opaque handle. It reuses the driver
header's types (`pai_attribute_t`, `pai_notification_t`, status codes), so
the same metadata validation applies as in C++; notifications are pulled
from a queue instead of awaited:

```c
pai_handle_t *h;
pai_kv_t cfg[] = {{"transport", "loopback"}};
pai_open("vpai", 1, cfg, &h);                 /* name or path of a driver */
pai_create(h, PAI_OBJECT_TYPE_PON_PORT, pai_olt(h), 3, attrs, &pon);
pai_notification_t ev;
uint8_t omci[64];
uint32_t len = sizeof omci;                   /* OMCI_RX payload lands here */
while (pai_next_event(h, 1000, &ev, omci, &len) == PAI_STATUS_TIMEOUT) len = sizeof omci;
printf("%s\n", pai_last_error());             /* per-thread, after a failure */
pai_close(h);
```

```sh
cc -std=c99 $(pkg-config --cflags pai) app.c $(pkg-config --libs pai)
```

[`examples/c/pai_info.c`](examples/c/pai_info.c) and
[`examples/python/pai_bringup.py`](examples/python/pai_bringup.py) (ctypes,
activates an ONU on the loopback) are complete. Go uses the same header via
cgo.

## Writing a driver

Implement the functions in `pai_drv_api_t`, export
`const pai_drv_api_t* pai_drv_get_api(void)`, and install the library as
`libpai_drv_<name>.so` in `$PAI_DRIVER_PATH` or `<libdir>/pai`. The
[driver specification](docs/spec.md) states the required behaviour (MUST /
SHOULD, clause by clause), and the [ABI policy](docs/abi-policy.md) what stays
stable across releases.
Run the conformance suite against it:

```sh
PAI_CONFORMANCE_DRIVER=/path/libpai_drv_mychip.so PAI_CONFORMANCE_CONFIG="k=v,k=v" \
  PAI_CONFORMANCE_REPORT=report.json pai-conformance
```

It reports a verdict per tier (core, alarms, flow, protection, twdm,
host-path, multicast, warm-restart, multi-olt). Tests that need a physical
stimulus (an ONU losing power, a feeder cut) go through a test fixture:
`libpai_fixture_command.so` runs your lab's script for each one, or you
write your own. See [conformance](docs/conformance.md) and, for the lab test
bed and publishing a claim, [certification](docs/certification.md).

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) (commits are signed off under the DCO),
[GOVERNANCE.md](GOVERNANCE.md), [SECURITY.md](SECURITY.md) and the
[code of conduct](CODE_OF_CONDUCT.md). Changes are listed in
[CHANGELOG.md](CHANGELOG.md).

## License

Apache-2.0 ([LICENSE](LICENSE), [NOTICE](NOTICE)).
