# ADR 0004: A small built-in coroutine runtime instead of stdexec

Status: accepted (revisit when `std::execution` ships in libstdc++)

## Context

The initial plan was to build the async layer on P2300 senders/receivers via
NVIDIA stdexec, switching to `std::execution` once the standard library
provides it. In practice:

- libstdc++ 15 does not ship `std::execution` (P2300) yet.
- stdexec is header-only but large, tracks the draft closely and changes
  API between snapshots; pinning it adds a fetch step to every build.
- PAI's async needs are narrow: await an event with a timeout, sleep, run a
  batch concurrently, and marshal driver callbacks onto one thread.

## Decision

`module pai :async` provides `Task<T>` (lazy, symmetric transfer),
`RunLoop` (single-threaded executor with timers and cross-thread `post`),
`spawn`, `block_on` and `when_all`. Around 300 lines, no dependency.

## Consequences

- No external dependency; builds offline in the dev image.
- The public API exposes only `Task<T>` and awaitables. When
  `std::execution` is available, `RunLoop` can expose a scheduler and
  `Task<T>` can become a sender without changing application code that only
  uses `co_await`.
- No work-stealing or multi-threaded scheduling; an application that needs
  parallelism runs several contexts on several loops.
