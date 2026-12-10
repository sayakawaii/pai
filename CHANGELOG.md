# Changelog

Versions are those of the driver API (`PAI_API_VERSION`) and the project
(`project(pai VERSION ...)`). Before 1.0 each minor version may break the
ABI ([ABI policy](docs/abi-policy.md)).

## Unreleased (0.6)

- ONU `disabled` (`PAI_ONU_ATTR_DISABLED`): Disable_Serial_Number, the ONU
  stops in O7 without LOS until cleared (S-8.30); vpai implements it and the
  core tier tests it. OpenOLT agent: `DisableOnu`, `EnableOnu`,
  `DisableOnuSerialNumber`, `EnableOnuSerialNumber`.
- `pai-onusim`: simulated ONUs on Kafka for vpai, sharing one ONU model with
  the loopback transport; the end-to-end suites run on it
  ([simulator](docs/simulator.md)).
- Governance: contributing guide with DCO sign-off, governance, maintainers,
  security policy, code of conduct, NOTICE.
- Certification: lab test bed and claim process, versioned report schema
  ([certification](docs/certification.md)).
- OpenOLT agent: `CollectStatistics`, `GetPonPortStatistics`,
  `GetNniPortStatistics` (SAI port counters) and `GetAllocIdStatistics`.
- vpai: the Kafka transport resolves the log end when it reopens, so replies
  are not lost across a warm restart.
- Multicast replication in the switch: `hostpath::SaiMulticast` (SAI L2MC
  groups and entries on the multicast VLAN); the OpenOLT agent's
  `--switch-multicast` programs them from multicast flows and groups.
- Documentation: PAI placed against SAI's experimental PON API
  ([SAI mapping](docs/sai-mapping.md)).
- `libpai-sai-pon` (prototype): SAI's experimental PON API on the C API;
  OLT interfaces, ONUs, T-CONTs and GEM ports and their state objects, every
  other entry `SAI_STATUS_NOT_IMPLEMENTED`
  ([SAI mapping](docs/sai-mapping.md#a-prototype-on-pai)).
- `openolt` driver: PAI on an OLT running an OpenOLT agent (gRPC client);
  PON ports, ONUs, T-CONTs, GEM ports, OMCI, alarms, statistics, flows,
  traps and the host path. Core, flow and host-path conformance tiers
  except password authentication, PLOAM counters and the trap `COPY` action
  ([OpenOLT](docs/openolt.md#pai-driver-over-an-openolt-agent)); verified
  against BBSim (`tests/openolt/bbsim.sh`).
- VOLTHA end-to-end and demo act 5 (`LOS=1`): an ONU's power-off is seen in
  VOLTHA as dying gasp and LOS events with the ONU unreachable, and its
  power-on as the clear events and the ONU back in service.
- Conformance: the DHCP test frame is a complete DHCPDISCOVER, and the OMCI
  MIB upload test accepts ONU2-G as well as ONU-G.

## 0.5.0

- Multicast GEM ports on a PON port (`PAI_OLT_ATTR_MULTICAST_GEM`): downstream
  only, unencrypted, `packet_send` without an ONU in O5. Conformance tier
  `multicast`.
- OpenOLT agent: multicast groups on the PON ports' multicast GEM ports.
- vpai: multicast frames reach every ONU of the PON with that GEM port; OMCI
  multicast MEs (281, 309, 310).

## 0.4.0

- Host path: traps, packet-in with GEM port, ONU and trap, packet-out,
  internal tags; one API over PON-side and switch-side lifting, with a SAI
  switch backend. Conformance tier `host-path`.
- OpenOLT agent: trap flows, PacketIndication, OnuPacketOut, NNI traps and
  UplinkPacketOut; N:1 VLANs with subscriber frames lifted in the switch.
- End-to-end: DHCP relay and IGMP proxy through ONOS on a virtual SAI switch.

## 0.3.0

- Upstream PHY counters, signal degrade and signal fail, rogue ONU and
  deactivation failure detection. Conformance tier `alarms` extended.
- NG-PON2 channel groups and ONU tuning. Conformance tier `twdm`.
- Northbound C API (`libpai_c`) with C and Python examples.
- OpenOLT gRPC agent on the C API, run under VOLTHA with two OLTs and
  provisioned through ONOS at fleet scale.
- vpai: G.988 baseline binary OMCI.
- Normative driver specification; conformance fixture interface and tiered
  report.

## 0.2.0

- Warm restart with reconciliation. Conformance tier `warm-restart`.
- Type-B protection. Conformance tier `protection`.
- Flows, and their mapping to SAI bridge ports. Conformance tier `flow`.
- Several OLT chips on one run loop.
- Vendor kit: CMake package, pkg-config file, examples, ABI policy, CI.

## 0.1.0

- C99 driver ABI (`pai_drv.h`), the `pai` C++26 module with a coroutine run
  loop and driver loader.
- vpai virtual chip over Kafka and in-process loopback.
- `paictl` (bring-up, events, info); unit, conformance and end-to-end tests.
