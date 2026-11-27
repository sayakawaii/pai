# PAI — PON Abstraction Interface

A vendor-neutral programming interface for PON OLT chips, in the spirit of
[SAI](https://github.com/opencomputeproject/SAI) for switch ASICs. Covers the
ITU-T family (GPON, XG-PON, XGS-PON, NG-PON2) at the abstraction level of
Broadcom BAL / OpenOLT: the driver runs activation, ranging, PLOAM, DBA and
key exchange; the application manages objects and reacts to events.

PAI 是一套面向 PON OLT 芯片的厂商无关编程接口，思路与交换芯片的 SAI 一致。
首版覆盖 ITU 家族（GPON、XG-PON、XGS-PON、NG-PON2），抽象层级对齐 BAL /
OpenOLT：激活、测距、PLOAM、DBA、密钥交换由驱动完成，上层只负责创建对象、
配置属性和订阅事件。

- Northbound: C++26 module `pai` with coroutines (`import pai;`).
- Southbound: C99 header [`pai_drv.h`](include/pai/drv/pai_drv.h); a driver
  is a shared library exporting `pai_drv_get_api`, so vendors can stay on
  C or C++14/17.
- `vpai`: a virtual chip that speaks gopon's PLOAM/OMCI/DBA JSON over Kafka
  (or an in-process loopback) for testing without hardware.

## Layout

| Path | Content |
| --- | --- |
| `include/pai/drv/pai_drv.h` | driver ABI (C99) |
| `modules/pai/` | the `pai` module interface |
| `src/core/` | metadata, driver loading, validation, event dispatch |
| `drivers/vpai/` | virtual chip driver (C++17) |
| `tools/paictl/` | command line client |
| `tests/` | unit, conformance, e2e |
| `docs/` | [design](docs/design.md), [object model](docs/object-model.md), [standards mapping](docs/standards-mapping.md), [ADRs](docs/adr) |

## Build

The host compiler must support C++26 modules (GCC 15, CMake 3.30+, Ninja).
The dev image has everything:

```sh
docker build -t pai-dev -f docker/Dockerfile.dev docker
docker run --rm -v "$PWD:/src" pai-dev sh -c \
  'cmake --preset dev && cmake --build --preset dev && ctest --preset dev'
```

## Try it

```sh
# In-process loopback, 64 ONUs on 2 PONs, with OMCI MIB upload and a LOS / dying-gasp check
build/dev/tools/paictl/paictl bringup --driver build/dev/drivers/vpai/libpai_drv_vpai.so \
  -c transport=loopback -c loopback.onus=64 -c loopback.pons=2 \
  --pons 2 --onus 64 --mib-upload --fault-test

# Against gopon's ont-simulator over Kafka (1024 ONUs, 16 PONs)
GOPON_DIR=~/project/gopon tests/e2e/run.sh
```

Reference run (WSL2 laptop, gopon ont-simulator, 1024 ONUs on 16 XGS-PON
ports): all ONUs discovered, activated (O5), given a T-CONT and GEM port, and
MIB-uploaded over OMCI in 31.5 s end to end; per-ONU activation p50 795 ms,
p99 1318 ms. LOS (`inject_los`) and dying gasp (`onu_power_off`) on PON 0 were
both reported and the ONUs re-activated.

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
    tc->create_gem_port({.gem_id = 1025});
    co_return 0;
}

int main() {
    auto ctx = pai::Context::open("vpai", {{"transport", "loopback"}});
    return (*ctx)->loop().block_on(bring_up(**ctx));
}
```

## Writing a driver

Implement the functions in `pai_drv_api_t`, export
`const pai_drv_api_t* pai_drv_get_api(void)`, and install the library as
`libpai_drv_<name>.so` in `$PAI_DRIVER_PATH` or `<libdir>/pai`. Run the
conformance suite against it:

```sh
PAI_CONFORMANCE_DRIVER=/path/libpai_drv_mychip.so PAI_CONFORMANCE_CONFIG="k=v,k=v" \
  build/dev/tests/pai_conformance
```

## License

Apache-2.0
