# Simulated ONUs

vpai drives ONUs that exist only in software. They speak JSON over Kafka
topics, so the driver code path is the same whether the ONUs run in a
separate process (`pai-onusim`) or in the driver itself (`transport=loopback`).
Both use one model, `drivers/vpai/onu_fleet.{h,cpp}`; any other simulator that
implements this page works with vpai too.

The model follows the ITU-T recommendations, not a product: activation and
PLOAM from G.9807.1 (XGS-PON) and G.989.3, OMCI from G.988.

## pai-onusim

```sh
pai-onusim --brokers redpanda:9092 --olt olt-1 --onus SIMS:1024:16 [--onu-created-qos]
```

| Option | Default | |
| --- | --- | --- |
| `--brokers` | `localhost:9092` | Kafka bootstrap servers |
| `--olt` | `olt-1` | OLT ID: vpai's `olt_id`; messages of other OLTs are ignored |
| `--onus` | `SIMS:4:1` | `PREFIX:COUNT:PONS[:FIRST]`: serial numbers PREFIX + FIRST, FIRST + 1, … (8 hex digits), placed on PONs 0, 1, … in turn |
| `--stagger-ms` | 5 | delay between ONUs powering up |
| `--sn-interval-ms` | 250 | Serial_Number_ONU repetition in O2 |
| `--sr-interval-ms` | 500 | DBA status report period |
| `--unis` | 1 | Ethernet UNIs per ONU |
| `--onu-created-qos` | off | the ONU creates its T-CONTs, priority queues and traffic schedulers (below) |
| `--http` | `0.0.0.0:7200` | HTTP interface, or `off` |
| `--topic-wait-s` | 60 | how long to wait for the downstream topics |

One process serves one OLT; `tests/e2e/sim/docker-compose.yml` runs one per
OLT next to Redpanda.

## Topics

| Topic | Direction | Content |
| --- | --- | --- |
| `ploam.downstream`, `ploam.upstream` | OLT → ONU, ONU → OLT | PLOAM messages |
| `omci.downstream`, `omci.upstream` | OLT → ONU, ONU → OLT | OMCI requests and responses |
| `dba.sr` | ONU → OLT | DBA status reports |
| `dba.grants` | OLT → ONU | bandwidth maps (informational) |
| `commands` | both | physical stimuli; both sides consume it |
| `pkt.downstream`, `pkt.upstream` | OLT → ONU, ONU → OLT | subscriber frames |

Every topic must exist before either side starts; both sides assign all
partitions at the log end, so nothing from an earlier run is replayed. The
message key is the OLT ID. vpai drops upstream messages whose key is neither
empty, the OLT ID, nor `<olt id>/...`, so several OLTs can share a broker.

Every envelope routes with `olt`, `pon` (PON port index) and `onu` (ONU-ID);
serial numbers are JSON arrays of 8 numbers (vendor ID, then VSSN).

## PLOAM

```json
{"direction": "ds", "pon": 0, "onu": 1023, "olt": "olt-1", "tech": "XGSPON",
 "msg_id": 3, "seq_num": 12, "name": "Assign_ONU-ID", "payload_kind": "assign_onu_id",
 "payload_data": {"sn": [83, 73, 77, 83, 0, 0, 0, 1], "assigned_onu": 7}}
```

`msg_id` is the G.9807.1 message type; `payload_data` holds its fields. An
ONU powers up in O1 and moves to O2 on the first downstream PLOAM of its PON
(the OLT's Burst_Profile stands in for downstream sync). In O2 it repeats
Serial_Number_ONU on broadcast ONU-ID 1023.

| Downstream | ONU behaviour |
| --- | --- |
| Burst_Profile | O1 → O2 |
| Assign_ONU-ID (matching SN) | takes the ONU-ID, O3, Acknowledge |
| Ranging_Time | Acknowledge, O5 |
| Request_Registration | Registration; the registration ID is the serial number as text, zero-padded to 36 octets |
| Assign_Alloc-ID | adds the Alloc-ID (type 0xFF removes it), Acknowledge |
| Deactivate_ONU-ID | O1 (1023: every ONU on the PON) |
| Disable_Serial_Number | 0xFF: O7; 0x00: back to O1 |
| Key_Control | Acknowledge |
| Power_Consumption_Inquire | Power_Consumption_Report |
| Reboot_ONU | O1, then activates again |
| other | Acknowledge |

## OMCI

Requests and responses are G.988 messages as JSON. vpai translates them to
and from the 44-octet baseline format when `omci.format=g988`.

```json
{"olt": "olt-1", "pon": 0, "onu": 7, "tci": 4, "op": 9, "class": 256, "instance": 0,
 "attr_mask": 49152}
```

A response is the request with `"ak": true`, `attrs` filled in for Get and
MIB upload next, and `result` (G.988 table 11.2.2-1) present only when it is
not 0. Only ONUs in O5 answer. Attribute names are the keys of
`drivers/vpai/omci_me.cpp`.

| Operation | ONU behaviour |
| --- | --- |
| MIB reset | the MIB returns to the ONU-created MEs below; MIB data sync 0 |
| MIB upload | `extra.upload_count`: the number of ME instances |
| MIB upload next | one ME instance per response (`class`, `instance`, `attrs`); vpai splits it into baseline chunks |
| Create | 0x07 if the instance exists, 4 for an unknown class |
| Delete, Set, Get | 5 for an unknown instance; Set of a read-only attribute: 9 |
| Reboot | the response, then O1 and activation again |
| other | success |

Successful Create, Delete and Set (other than of ONU data) increment the MIB
data sync attribute, wrapping from 255 to 1 (G.988 9.1.3).

### ONU-created MEs

Always: ONU data (2/0), two software images (7/0 active and committed,
7/1), ONU-G (256/0), ONU2-G (257/0) and ANI-G (263/0x8001). With UNIs, a
circuit pack (6/0x0101) and per UNI *n* a PPTP Ethernet UNI and a UNI-G
(11 and 264, instance 0x0100 + *n*).

With `--onu-created-qos` (ONU-G traffic management option 2), per T-CONT
*t* = 0…7:

- T-CONT 262/0x8001 + *t*, Alloc-ID 0xFFFF until the OLT sets one;
- traffic scheduler 278/0x8000 + *t* pointing at it;
- eight upstream priority queues 277/0x8000 + 8*t* + *q*, related port
  T-CONT << 16 | *q*;

and per UNI *n* eight downstream priority queues 277/8(*n* − 1) + *q* + 1,
related port slot 1 << 24 | *n* << 16 | *q*. This is the model a management
system that Sets rather than creates these MEs expects.

## DBA status reports

Every `--sr-interval-ms`, each O5 ONU with Alloc-IDs reports:

```json
{"olt": "olt-1", "pon": 0, "onu": 7, "ts": "...", "cycle": 42,
 "entries": [{"alloc_id": 1024, "bytes_pending": 5120}]}
```

## Commands

```json
{"kind": "onu_power_off", "olt": "olt-1", "pon": 0, "onu": 7, "sn": [83, 73, 77, 83, 0, 0, 0, 1]}
```

The ONU is addressed by `sn`, or by `pon` and `onu`.

| Kind | ONU behaviour | vpai |
| --- | --- | --- |
| `onu_power_off` | goes dark (O1, no serial numbers) until powered on | raises dying gasp, then LOS |
| `onu_power_on` | powers up | |
| `inject_los` | loses downstream sync: O1, then activates again | LOS |
| `onu_send_packet` | sends `params.frame` (hex) on GEM port `params.gem`, in O5 | |

vpai publishes commands through `VPAI_OLT_ATTR_COMMAND` (`vpai_ext.h`).

## Frames

```json
{"olt": "olt-1", "pon": 0, "onu": 7, "gem": 1100, "frame": "ffffffffffff...", "ts": "..."}
```

A unicast downstream frame reaches its ONU in O5. One with `"multicast":
true` reaches every O5 ONU of the PON with a GEM port network CTP for that
GEM port ID. The simulator counts frames and keeps the last 32 downstream
ones per ONU.

## HTTP

| Request | |
| --- | --- |
| `GET /api/onus` | every ONU: serial number, PON, state, ONU-ID, power |
| `GET /api/packets/sn/<sn>` | `upstream_frames`, `downstream_frames`, `downstream_bytes`, `last` (`gem`, `frame`, `ts`) |
| `POST /api/packets/sn/<sn>` | `{"frame": "<hex>", "gem": n}` sends a frame upstream; without `gem` on the lowest GEM port carrying upstream traffic. 409 if the ONU is not in O5 or has no such port |
| `POST /api/onus/<sn>/power-off`, `power-on`, `los` | publishes the command on `commands`, so vpai sees it as well |

Serial numbers are vendor ID and 8 hex digits, e.g. `SIMS00000001`.

## Loopback

`transport=loopback` runs the same model in the driver, without a broker:

| Option | Default | pai-onusim |
| --- | --- | --- |
| `loopback.onus`, `loopback.pons`, `loopback.sn_prefix` | 8, 1, `LOOP` | `--onus` |
| `loopback.stagger_ms` | 2 | `--stagger-ms` |
| `loopback.sn_interval_ms`, `loopback.sr_interval_ms` | 100, 100 | `--sn-interval-ms`, `--sr-interval-ms` |
| `loopback.unis` | 0 | `--unis` |
| `loopback.persist` | 0 | with 1 the ONUs outlive the driver instance (warm restart tests) |
