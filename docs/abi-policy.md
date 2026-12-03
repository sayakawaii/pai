# Driver ABI policy

The driver ABI is everything in `include/pai/drv/pai_drv.h`: the function
table, the structs passed through it, and the numeric values of every enum
and attribute / stat / notification ID. A driver built against one version of
the header has to keep working with a core built against a later one. This
document lists the rules that make that possible and that apply from 1.0 on.
Before 1.0 the same rules are followed on a best-effort basis, but a minor
release may still break them (see [Pre-1.0](#pre-10)).

`tests/unit/abi_layout_test.cpp` pins sizes, offsets and selected enum values
for LP64; a change that trips it is an ABI change and needs a major bump.

## Versioning

`PAI_API_VERSION` is `major << 16 | minor`.

- **Major**: the core refuses a driver with a different major
  (`Status::VersionMismatch`). A major bump is the only way to remove or
  reorder anything listed below.
- **Minor**: additions only. A driver with a lower minor than the core keeps
  working, and so does a driver with a higher one (the core does not read
  table members it does not know about).
- **Patch** releases do not touch the header.

## What is frozen

### Function table (`pai_drv_api_t`)

- Members are never removed, reordered or retyped.
- New members are appended at the end. They are optional: `NULL` means not
  supported, and the core reads a member added in minor *n* only when the
  driver's `api_version` minor is at least *n*.
- A driver must fill in every member that exists in the header version it was
  built against (with `NULL` where it has no implementation).

### Structs

- `pai_attribute_value_t` is a union fixed at 64 bytes. New value types use
  the existing space.
- The `data` union of `pai_notification_t` is fixed at 64 bytes by its
  `reserved` member. New notification payloads must fit.
- `pai_drv_init_t` may grow only at the end. A driver reads members past those
  defined in its own header version only if `init->api_version` says they
  exist.
- `pai_attribute_t`, `pai_attr_capability_t`, `pai_kv_t` and
  `pai_serial_number_t` do not change.

### Numeric values

- Object types, attribute IDs, stat IDs, notification types, status codes and
  every other enum keep their values. New values are appended. A retired value
  is marked deprecated and is never reused.
- Values marked *reserved* in the header (EPON technologies, for example) are
  allocated and keep their value when they become supported.
- `PAI_ATTR_CUSTOM_RANGE_START` (0x10000000) and up in every object type
  belongs to vendors. PAI never allocates there, and the core passes such
  attributes through without metadata validation.

### Behaviour

- The meaning of an existing attribute, status code or notification does not
  change in a minor release. Optional behaviour is discovered through
  `query_object_support` and `query_attr_capability`, never through version
  checks.
- The threading rules of the notification callback (any thread, never
  concurrently with itself, never under a lock an entry point takes) are part
  of the ABI.

### Symbols and files

- A driver is a shared object named `libpai_drv_<name>.so` that exports
  `pai_drv_get_api` with C linkage. No other symbols are required.
- The core finds drivers through `$PAI_DRIVER_PATH`, then `<libdir>/pai`
  (`PAI_DRIVER_DIR` in the CMake package, `driverdir` in `pai-drv.pc`).

### Northbound C API (`pai.h`, `libpai_c`)

From 1.0 the same rules apply to `pai.h`: functions are only added, their
signatures and the meaning of their status codes do not change, and the
soname is `libpai_c.so.<major>`. Before 1.0 the soname carries the minor
(`libpai_c.so.0.3`). Its structs are those of the driver header.

## Not covered

The C++ northbound (`import pai`) is a source-level API. Applications
rebuild against each release, and module interfaces are not
binary-compatible across compilers or compiler versions anyway. It follows
semantic versioning at source level from 1.0 on.

## Pre-1.0

Until 1.0 every minor release (0.2, 0.3, ...) may break the ABI. The core
still accepts any 0.x driver, but only the same minor is tested. The CMake
package therefore declares `SameMinorVersion` compatibility:
`find_package(pai 0.2)` does not accept 0.3. At 1.0 this becomes
`SameMajorVersion` and 0.x drivers are rejected by the major check.
