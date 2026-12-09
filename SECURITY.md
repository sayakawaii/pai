# Security policy

## Reporting a vulnerability

Please do not open a public issue. Report it privately through GitHub's
[private vulnerability reporting](https://github.com/sayakawaii/pai/security/advisories/new)
for this repository, with the affected version, a description, and steps to
reproduce.

You will get an acknowledgement within five working days. We aim to agree a
fix and a disclosure date with you within 90 days of the report, and credit
you in the advisory unless you prefer otherwise.

## Scope

In scope:

- the core library, the northbound C API and the driver loader (`src/`,
  `modules/`, `include/`);
- the OpenOLT agent (`adapters/openolt`), which listens on the network;
- the host path (`hostpath/`), which handles subscriber frames;
- vpai and `pai-onusim`, as far as they parse input from Kafka or HTTP.

Out of scope: vendor drivers maintained outside this repository, and the
test fixtures and end-to-end scripts.

## Supported versions

Before 1.0 only the latest release receives fixes. From 1.0 on, the latest
minor release of each supported major version does.

## Deployment notes

- `pai-openolt-agent` serves gRPC without TLS, like the OpenOLT agents it
  replaces; run it on a management network or behind a TLS proxy.
- `pai-onusim` and vpai's Kafka transport are test tools with no
  authentication; do not expose them beyond a test network.
