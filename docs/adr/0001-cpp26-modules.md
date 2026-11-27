# ADR 0001: C++26 with modules for the application API

Status: accepted

## Context

OLT software is mostly C and C++14/17. The application-facing API of a new
interface will live for a decade, and asynchronous control (activation,
ranging, OMCI request/response) dominates OLT control code. C++20 coroutines
make that code linear; C++23/26 add `std::expected`, `std::print`, deleted
functions with reasons, and usable named modules.

## Decision

The northbound API is the named module `pai`, built as C++26
(`CMAKE_CXX_STANDARD 26`, GCC 15). Errors are `std::expected`; async
operations are coroutines.

## Consequences

- Applications need a module-capable toolchain (GCC 15, Clang 19+, CMake
  3.30+ with Ninja). The repository ships `docker/Dockerfile.dev` for this.
- Vendors are not forced onto C++26: see ADR 0002.
- Module support in build tools is still maturing; the partitions are kept
  few and coarse (`:base`, `:async`, `:metadata`, `:api`).
