# Contributing to PAI

Thanks for helping. PAI is meant to be implemented by every PON chip vendor
and used by every OLT stack, so the bar for changes is that they keep it
neutral, standard-based and stable.

## Ground rules

- **Public sources only.** Names, constants, state machines and comments
  come from public specifications: ITU-T (G.984, G.987, G.9807, G.989,
  G.988, G.9804), BBF (TR-156, TR-280, TR-385, TR-489), the OpenOLT and
  VOLTHA protos, SAI. Do not contribute anything derived from a vendor's
  confidential SDK, datasheet or product documentation, and do not name
  vendors or products in code or documentation.
- **No vendor bias.** An attribute or behaviour goes into the ABI only if
  more than one chip family can implement it from the standards. Chip-
  specific features belong in a driver's own extension range
  (`PAI_*_ATTR_CUSTOM_RANGE_START`, see `drivers/vpai/vpai_ext.h`).
- **The ABI is a contract.** Read the [ABI policy](docs/abi-policy.md)
  before touching `include/pai/drv/pai_drv.h` or `include/pai/pai.h`.
  Every change to them needs a specification clause in
  [docs/spec.md](docs/spec.md), an implementation in vpai, and conformance
  tests.

## Developer Certificate of Origin

Every commit must carry a `Signed-off-by` line with your real name, which
certifies the [Developer Certificate of Origin 1.1](https://developercertificate.org/):
you wrote the change, or have the right to submit it under the project's
license (Apache-2.0).

```sh
git commit -s
```

CI rejects pull requests with commits that are not signed off.

## Building and testing

```sh
docker build -t pai-dev -f docker/Dockerfile.dev docker
docker run --rm -u "$(id -u):$(id -g)" -v "$PWD:/src" pai-dev sh -c \
  'cmake --preset dev && cmake --build --preset dev && ctest --preset dev'
```

A pull request must build without warnings and pass `ctest`. Changes to vpai,
the OpenOLT agent or the host path should also pass the end-to-end runs that
cover them (`tests/e2e/run.sh`, see [docs/openolt.md](docs/openolt.md)).

## What a change contains

| Change | Needs |
| --- | --- |
| New attribute, object type or function in the driver ABI | spec clause, `pai_drv.h` and metadata, vpai implementation, conformance test in the right tier, CHANGELOG entry, minor API version bump |
| New behaviour in an existing object | spec clause, vpai, conformance test |
| Northbound C API | `pai.h`, `cmake/pai_c.map`, `tests/unit/capi_test.c` |
| OpenOLT agent | unit test in `tests/openolt`, the e2e run if it touches VOLTHA |
| Documentation only | nothing else |

Design decisions with lasting effect get an ADR in `docs/adr`.

## Style

- C++26 with modules in the core, C++17 in vpai, C99 in public C headers.
- Match the surrounding code: naming, comment density, no commentary about
  the change itself.
- Commit messages: a short summary line, a blank line, then what changed
  and why, wrapped at 72 columns.
- LF line endings (`.gitattributes` enforces them).

## Reviews

Maintainers ([MAINTAINERS.md](MAINTAINERS.md)) review pull requests. ABI
changes need the approval of two maintainers, preferably from different
organisations, as [GOVERNANCE.md](GOVERNANCE.md) describes.

Security issues go through [SECURITY.md](SECURITY.md), not public issues.
