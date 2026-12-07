# ADR 0003: Chip-SDK-level abstraction

Status: accepted

## Context

Three levels were considered:

1. Register / firmware-message level: the host runs the PLOAM state machine
   and DBA. Maximum control, but every chip's firmware split differs, so the
   interface would either be lowest-common-denominator or full of vendor
   escapes.
2. Chip SDK level: the chip SDK runs activation, ranging, PLOAM, DBA and
   key exchange; the host manages objects and reacts to events. This is
   the split behind the OpenOLT agent's southbound and the PON chip SDKs
   it is built on.
3. Service level (TR-385 YANG): too high; it already exists as a northbound
   model and belongs above PAI.

## Decision

Level 2. The application creates PonPort/Onu/Tcont/GemPort/DbaProfile
objects, sets admin state and consumes notifications. OMCI is passed through
raw because it terminates in the management plane (or a vOMCI function), not
in the chip.

## Consequences

- Timing-critical protocol work stays in the driver, where it already is in
  every commercial SDK.
- Applications cannot tune PLOAM timers beyond the exposed attributes
  (`keepalive_ms`, `los_threshold`, ...). New knobs become attributes or
  vendor-range attributes.
- The conformance suite tests behaviour at the object/event level, which is
  what makes it portable across drivers.
