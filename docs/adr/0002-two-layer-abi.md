# ADR 0002: C++26 northbound, C99 southbound

Status: accepted

## Context

Chip vendors build SDKs with older compilers and ship binaries. A C++ ABI
(name mangling, standard library layout, exceptions) cannot cross that
boundary safely, and requiring C++26 from vendors would block adoption.

## Decision

Two layers:

1. `include/pai/drv/pai_drv.h`: a C99 header defining object types,
   attribute IDs and values, notifications and a function table
   `pai_drv_api_t`. A driver is a shared library exporting
   `pai_drv_get_api`.
2. `module pai`: the C++26 API. Its core loads drivers with `dlopen`,
   validates calls against metadata, and turns callbacks into events on a
   run loop.

## Consequences

- A vendor driver can be written in C, C++11 or anything with a C FFI.
  `vpai` is deliberately built as C++17 to prove this.
- Metadata (which attributes exist, their kinds and flags) lives in the core,
  so validation is uniform across drivers.
- The C header is checked in CI with `-std=c99 -pedantic -Werror`.
- Every API addition has to be expressed twice (C enum plus C++ wrapper); the
  metadata table keeps the two in sync.
