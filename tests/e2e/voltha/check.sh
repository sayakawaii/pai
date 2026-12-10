#!/usr/bin/env bash
# Provisions every PAI OLT in VOLTHA and waits until VOLTHA reports the OLTs
# active with their ports and every ONU through the openonu adapter's
# initial MIB download; with ONOS set, provisions a subscriber on every UNI
# through ONOS and removes them again. Run by tests/e2e/run.sh with
# CLIENT=voltha.
#   check.sh <olt count> <ONUs per OLT> <PONs per OLT> <timeout s>
# ONU_DONE overrides the "<oper status> <connect status> <reason>" regex an
# ONU must reach, e.g. "ACTIVATING REACHABLE discovery-mibsync-complete" to
# stop after the MIB upload.
set -euo pipefail

OLTS="$1" ONUS="$2" PONS="$3" TIMEOUT="$4"
VOLTCTL="${VOLTCTL:-voltctl}"
# With ONOS the UNI's default EAPOL flow may already be on the ONU.
ONU_DONE="${ONU_DONE:-ACTIVE REACHABLE (initial-mib-downloaded${ONOS:+|omci-flows-pushed})}"
v() { "$VOLTCTL" -s "${VOLTHA_NBI:-localhost:55555}" "$@"; }
deadline=$((SECONDS + TIMEOUT))
expect_onus=$((OLTS * ONUS))

fail() {
  echo "voltha e2e FAILED: $*" >&2
  v device list >&2 || true
  exit 1
}

until [[ "$(v adapter list -q 2>/dev/null | wc -l)" -ge 2 ]]; do
  ((SECONDS < deadline)) || fail "adapters did not register"
  sleep 2
done
v adapter list

# With UPLINK tech profile 64 has a multicast GEM port (4069) as well, for
# the groups the subscribers join.
if [[ -n "${UPLINK:-}" ]]; then
  docker exec -i pai-voltha-etcd etcdctl put service/voltha/technology_profiles/XGS-PON/64 \
    <"$(dirname "$0")/tech-profile-64.json" >/dev/null
fi

onos() { python3 "$(dirname "$0")/onos.py" "$@"; }
# sadis must know the OLTs and subscribers before their ports show up.
[[ -z "${ONOS:-}" ]] || onos setup "$OLTS" "$ONUS"

t0=$SECONDS
olt_ids=()
for ((i = 1; i <= OLTS; i++)); do
  id="$(v device create -t openolt -H "pai-olt-$i:9191")"
  # The core connects to an adapter a little after it registers.
  until v device enable "$id" >/dev/null 2>&1; do
    ((SECONDS < deadline)) || fail "cannot enable OLT $id"
    sleep 2
  done
  olt_ids+=("$id")
  echo "pai-olt-$i: VOLTHA device $id"
done

# Type, oper status, connect status and reason of every device.
states() { v device list -o json | python3 -c '
import json, sys
for d in json.load(sys.stdin):
    print(d.get("type", ""), d.get("operStatus", ""), d.get("connectStatus", ""), d.get("reason", "") or "-")'; }

last=""
while :; do
  s="$(states)"
  olts_ok="$(grep -c '^openolt ACTIVE REACHABLE' <<<"$s" || true)"
  onus_ok="$(grep -cE "^brcm_openomci_onu $ONU_DONE\$" <<<"$s" || true)"
  summary="$(awk '$1 != "openolt"' <<<"$s" | sort | uniq -c | tr -s ' ' | paste -sd ';')"
  if [[ "$summary" != "$last" ]]; then
    echo "[$((SECONDS - t0))s] OLTs active $olts_ok/$OLTS, ONUs done $onus_ok/$expect_onus: ${summary:-no ONUs yet}"
    last="$summary"
  fi
  [[ "$olts_ok" == "$OLTS" && "$onus_ok" == "$expect_onus" ]] && break
  ((SECONDS < deadline)) || fail "timed out"
  sleep 3
done
echo "all $OLTS OLTs active, $expect_onus ONUs at '$ONU_DONE' in $((SECONDS - t0)) s"

# One logical device per OLT, PON and NNI ports as the agents report them.
logical="$(v logicaldevice list -q | wc -l)"
[[ "$logical" == "$OLTS" ]] || fail "$logical logical devices, expected $OLTS"
for id in "${olt_ids[@]}"; do
  ports="$(v device port list -q --format '{{.Type}} {{.OperStatus}}' "$id")"
  pon="$(grep -c '^PON_OLT ACTIVE' <<<"$ports" || true)"
  nni="$(grep -c '^ETHERNET_NNI ACTIVE' <<<"$ports" || true)"
  [[ "$pon" == "$PONS" && "$nni" == 1 ]] || fail "OLT $id ports: $pon PON, $nni NNI active"
  onus="$(v device list -o json | python3 -c "
import json, sys
print(sum(1 for d in json.load(sys.stdin) if d.get('parentId') == '$id'))")"
  [[ "$onus" == "$ONUS" ]] || fail "OLT $id has $onus ONUs, expected $ONUS"
done
echo "logical devices: $logical; each OLT: $PONS PON + 1 NNI ports active, $ONUS ONUs"

# The ONOS olt app's flows over all OLTs: added, other.
olt_flows() { onos flows | awk '{a += $2; o += $3} END {print a + 0, o + 0}'; }
if [[ -n "${ONOS:-}" ]]; then
  until [[ "$(onos devices | awk -v n="$ONUS" '$2 == "true" && $3 == n' | wc -l)" == "$OLTS" ]]; do
    ((SECONDS < deadline)) || fail "ONOS does not see $OLTS OLTs with $ONUS UNIs: $(onos devices | paste -sd ';')"
    sleep 3
  done
  echo "[$((SECONDS - t0))s] ONOS: $OLTS OLTs, $ONUS UNIs each; olt app flows (added, pending) $(olt_flows)"
  # Host path both ways: an EAPOL-Start (tagged 4091, as the ONU's default
  # EAPOL flow sends it) from the first ONU of the first OLT is lifted by the
  # OLT's EAPOL trap and reaches ONOS's aaa app through VOLTHA; aaa's
  # EAP-Request/Identity comes back down to that ONU through OnuPacketOut.
  sim="${ONUSIM_REST:-http://127.0.0.1:7200}" sn=SIMS00000001
  eapol_start="0180c200000302000000000181000ffb888e01010000$(printf '%084d' 0)"
  eap_request() { curl -s "$sim/api/packets/sn/$sn" | python3 -c '
import json, sys
for r in json.load(sys.stdin).get("last") or []:
    f = bytes.fromhex(r["frame"])
    i = 16 if f[12:14] in (b"\x81\x00", b"\x88\xa8") else 12
    # EtherType EAPOL, packet type EAP, code Request, type Identity
    if f[i:i + 2] == b"\x88\x8e" and f[i + 3] == 0 and f[i + 6] == 1 and f[i + 10] == 1:
        print(r["gem"]); break'; }
  until [[ -n "$(eap_request)" ]]; do
    ((SECONDS < deadline)) || fail "no EAP-Request/Identity back at $sn"
    curl -s -X POST -d "{\"frame\":\"$eapol_start\"}" "$sim/api/packets/sn/$sn" >/dev/null
    sleep 3
  done
  echo "[$((SECONDS - t0))s] host path: EAPOL-Start from $sn lifted to ONOS aaa, EAP-Request/Identity back on GEM $(eap_request)"
  onos subscribers add
  # Per OLT the olt app traps LLDP, DHCP and IGMP on the NNI. Per subscriber
  # it installs 7 flows (EAPOL, DHCP and IGMP traps, and the data path on
  # the UNI and the NNI); VOLTHA places 5 on the OLT (the traps and the data
  # path both ways) and 5 on the ONU.
  nni=3 app=7 placed=5
  last=""
  until read -r added other < <(olt_flows) && ((other == 0 && added == OLTS * (nni + app * ONUS))); do
    now="$(states | awk '$1 != "openolt" {print $4}' | sort | uniq -c | tr -s ' ' | paste -sd ';')"
    [[ "$now" != "$last" ]] && echo "[$((SECONDS - t0))s] olt app flows (added, pending) $added $other; ONUs:${now}" && last="$now"
    ((SECONDS < deadline)) || fail "olt app flows (added, pending): $(olt_flows)"
    sleep 5
  done
  for id in "${olt_ids[@]}"; do
    until [[ "$(v device flows -q "$id" | wc -l)" == $((nni + placed * ONUS)) ]]; do
      ((SECONDS < deadline)) || fail "OLT $id has $(v device flows -q "$id" | wc -l) flows, expected $((nni + placed * ONUS))"
      sleep 3
    done
  done
  short=0
  for id in $(v device list -f Type=brcm_openomci_onu -q); do
    [[ "$(v device flows -q "$id" | wc -l)" == "$placed" ]] || short=$((short + 1))
  done
  ((short == 0)) || fail "$short ONUs without their $placed subscriber flows"
  # The reason is the ONU's last flow operation: removing the default EAPOL
  # flow after the subscriber's leaves some at omci-flows-deleted.
  echo "[$((SECONDS - t0))s] $expect_onus subscribers provisioned: olt app flows $(olt_flows)," \
    "$((nni + placed * ONUS)) flows per OLT and $placed per ONU in VOLTHA; ONUs:" \
    "$(states | awk '$1 != "openolt" {print $4}' | sort | uniq -c | tr -s ' ' | paste -sd ';')"
  if [[ -n "${UPLINK:-}" ]]; then
    # DHCP through the relay: a DHCPDISCOVER from subscriber s (C-tag 100 + s,
    # or 100 with N1, on the PON) is lifted by its UNI's DHCP trap (in the
    # switch with N1), dhcpl2relay sends it out of the OLT's NNI
    # (UplinkPacketOut, the switch's host interface) to the server behind
    # it; the DHCPOFFER comes in on the NNI, is lifted by the NNI's DHCP trap
    # in the switch and relayed back down to that subscriber's ONU.
    discover() { python3 -c '
import struct, sys
mac, ctag = bytes.fromhex(sys.argv[1]), int(sys.argv[2])
bootp = bytes([1, 1, 6, 0]) + struct.pack("!IHH", 0x7A1F0000 + mac[5], 0, 0x8000) + bytes(16) + mac + bytes(10 + 192)
bootp += bytes([0x63, 0x82, 0x53, 0x63, 53, 1, 1, 255]) + bytes(50)
udp = struct.pack("!HHHH", 68, 67, 8 + len(bootp), 0) + bootp
ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(udp), 0, 0, 64, 17, 0, bytes(4), b"\xff" * 4)
s = sum(struct.unpack("!10H", ip))
s = (s & 0xFFFF) + (s >> 16)
ip = ip[:10] + struct.pack("!H", ~s & 0xFFFF) + ip[12:]
print((b"\xff" * 6 + mac + b"\x81\x00" + struct.pack("!H", ctag) + b"\x08\x00" + ip + udp).hex())' "$@"; }
    dhcp_offer() { curl -s "$sim/api/packets/sn/$1" | python3 -c '
import json, sys
mac = bytes.fromhex(sys.argv[1])
for r in json.load(sys.stdin).get("last") or []:
    f = bytes.fromhex(r["frame"])
    i = 12
    while f[i:i + 2] in (b"\x81\x00", b"\x88\xa8"):
        i += 4
    u = i + 2 + (f[i + 2] & 15) * 4
    b = u + 8
    if (f[i:i + 2] == b"\x08\x00" and f[u:u + 4] == b"\x00\x43\x00\x44" and f[b] == 2
            and f[b + 28:b + 34] == mac and f[b + 240:b + 243] == b"\x35\x01\x02"):
        print(r["gem"], f[12:i].hex() or "untagged"); break' "$2"; }
    # With N1, subscriber 1 and the next one on the same PON port share
    # their tags there.
    subs=(1)
    [[ -z "${N1:-}" ]] || subs+=($((1 + PONS)))
    for s in "${subs[@]}"; do
      dsn="$(printf 'SIMS%08x' "$s")"
      if [[ -n "${N1:-}" ]]; then mac="$(printf '020000000%03x' "$s")" ctag=100; else mac=020000000101 ctag=$((100 + s)); fi
      frame="$(discover "$mac" "$ctag")"
      until [[ -n "$(dhcp_offer "$dsn" "$mac")" ]]; do
        ((SECONDS < deadline)) || fail "no DHCPOFFER back at $dsn; uplink: $(docker exec pai-olt-1 cat /tmp/uplink.json 2>&1)"
        curl -s -X POST -d "{\"frame\":\"$frame\"}" "$sim/api/packets/sn/$dsn" >/dev/null
        sleep 3
      done
      read -r gem tags < <(dhcp_offer "$dsn" "$mac")
      echo "[$((SECONDS - t0))s] DHCP relay: DISCOVER from $dsn (C-tag $ctag) out of the NNI to the server" \
        "($(docker exec pai-olt-1 cat /tmp/uplink.json)), OFFER back on GEM $gem, tags $tags"
    done
    # IGMP proxy: an IGMPv2 join for 239.1.1.1 from the last subscriber is
    # lifted by its UNI's IGMP trap; igmpproxy reports the group out of the
    # OLT's NNI (UplinkPacketOut) to the router, whose general query comes
    # in on the NNI, is lifted by the NNI's IGMP trap and answered with
    # another report.
    onos igmp
    join="$(python3 -c '
import struct, sys
mac, ctag = bytes.fromhex(sys.argv[1]), int(sys.argv[2])
group = bytes([239, 1, 1, 1])
igmp = bytearray(struct.pack("!BBH4s", 0x16, 0, 0, group))
c = sum(struct.unpack("!4H", igmp))
igmp[2:4] = struct.pack("!H", ~((c & 0xFFFF) + (c >> 16)) & 0xFFFF)
ip = bytearray(struct.pack("!BBHHHBBH4s4s", 0x46, 0xC0, 32, 0, 0, 1, 2, 0, bytes([10, 250, 1, 1]), group) + b"\x94\x04\x00\x00")
c = sum(struct.unpack("!12H", ip))
ip[10:12] = struct.pack("!H", ~((c & 0xFFFF) + (c >> 16)) & 0xFFFF)
eth = bytes([1, 0, 0x5E, 1, 1, 1]) + mac + b"\x81\x00" + struct.pack("!H", ctag) + b"\x08\x00"
print((eth + ip + igmp + bytes(14)).hex())' "$mac" "$ctag")"
    igmp_state() { docker exec pai-olt-1 cat /tmp/uplink.json | python3 -c '
import json, sys
s = json.load(sys.stdin)
print(s["groups"].get("239.1.1.1", 0), s["sent"].get("igmp_query", 0), s.get("reports_after_query", 0), s["last_tags"])'; }
    until read -r reports queries answers igmp_tags < <(igmp_state) && ((answers > 0)); do
      ((SECONDS < deadline)) || fail "IGMP at the router (reports, queries, answers, tags): $(igmp_state)"
      ((reports > 0)) || curl -s -X POST -d "{\"frame\":\"$join\"}" "$sim/api/packets/sn/$dsn" >/dev/null
      sleep 3
    done
    echo "[$((SECONDS - t0))s] IGMP proxy: join from $dsn reported out of the NNI (tags $igmp_tags)," \
      "$reports reports for 239.1.1.1, the router's query answered $answers times" \
      "($(docker exec pai-olt-1 cat /tmp/uplink.json))"
    # Multicast: with the join the mcast app gives the first OLT a group
    # whose member is that subscriber's PON with its multicast GEM port, and
    # a flow for the multicast VLAN to it.
    mcast_groups() { v device groups -o json "${olt_ids[0]}" | python3 -c '
import json, sys
print(sum(1 for g in json.load(sys.stdin) or [] if g.get("buckets")))'; }
    until (($(mcast_groups) > 0)); do
      ((SECONDS < deadline)) || fail "no multicast group with members on ${olt_ids[0]}: $(v device groups "${olt_ids[0]}")"
      sleep 3
    done
    echo "[$((SECONDS - t0))s] multicast: $(mcast_groups) group(s) with members on pai-olt-1"
    if [[ -n "${N1:-}" ]]; then
      # The switch replicates the router's stream to the PON port: the agent
      # gives the multicast flow's VLAN and group an L2MC group with that
      # port. libsaivs forwards nothing between ports, so a frame for
      # 239.1.1.1 on the multicast VLAN is put on that link in its place; it
      # goes onto the PON once, on GEM 4069 without the VLAN, to every ONU
      # with that GEM port: the joined one and not one on another PON.
      pon=$(((16#${dsn:4} - 1) % PONS))
      until docker logs pai-olt-1 2>&1 | grep -q "switch multicast: VLAN 4000 239.1.1.1 to PON $pon;"; do
        ((SECONDS < deadline)) || fail "no L2MC group for 239.1.1.1 to PON $pon: $(docker logs pai-olt-1 2>&1 | grep 'switch multicast' | tail -1)"
        sleep 2
      done
      echo "[$((SECONDS - t0))s] switch multicast: VLAN 4000 239.1.1.1 replicated to PON $pon (SAI L2MC)"
      stream="$(python3 -c '
import struct
udp = struct.pack("!HHHH", 5000, 5000, 8 + 32, 0) + bytes(32)
ip = bytearray(struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(udp), 0, 0, 8, 17, 0, bytes([10, 250, 0, 9]), bytes([239, 1, 1, 1])))
c = sum(struct.unpack("!10H", ip))
ip[10:12] = struct.pack("!H", ~((c & 0xFFFF) + (c >> 16)) & 0xFFFF)
print((bytes([1, 0, 0x5E, 1, 1, 1, 2, 0xFA, 0, 0, 0, 9]) + struct.pack("!HH", 0x8100, 4000) + b"\x08\x00" + bytes(ip) + udp).hex())')"
      mcast_rx() { curl -s "$sim/api/packets/sn/$1" | python3 -c '
import json, sys
print(sum(1 for r in json.load(sys.stdin).get("last") or [] if r["gem"] == 4069 and r["frame"].startswith("01005e010101") and r["frame"][24:28] == "0800"))'; }
      other="$(printf 'SIMS%08x' $((pon == 0 ? 2 : 1)))"
      until (($(mcast_rx "$dsn") > 0)); do
        ((SECONDS < deadline)) || fail "no multicast frame at $dsn on GEM 4069"
        docker exec pai-olt-1 python3 -c '
import socket, sys
s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW)
s.bind((sys.argv[1], 0))
s.send(bytes.fromhex(sys.argv[2]))' "swpon$pon" "$stream"
        sleep 2
      done
      ((PONS == 1 || $(mcast_rx "$other") == 0)) || fail "multicast frame for PON $pon at $other"
      echo "[$((SECONDS - t0))s] multicast: a frame for 239.1.1.1 on VLAN 4000 into PON $pon reached $dsn" \
        "on GEM 4069 untagged, not $other"
    fi
  fi
  onos subscribers remove
  # Left per OLT: the NNI traps and each UNI's default EAPOL trap.
  until read -r added other < <(olt_flows) && ((other == 0 && added == OLTS * (nni + ONUS))); do
    ((SECONDS < deadline)) || fail "after removal olt app flows (added, pending): $(olt_flows)"
    sleep 3
  done
  echo "[$((SECONDS - t0))s] subscribers removed; olt app flows $(olt_flows) (NNI traps and default EAPOL)"
fi
if [[ -n "${LOS:-}" ]]; then
  # A fault seen in VOLTHA: the simulator powers an ONU off, vpai raises
  # dying gasp and LOS, the agent sends them as alarm indications with the
  # ONU down, and the openolt adapter publishes them on voltha.events while
  # VOLTHA shows the ONU unreachable. Powered on, the ONU activates again,
  # LOS clears and VOLTHA has it back where it was.
  sim="${ONUSIM_REST:-http://127.0.0.1:7200}" lsn=SIMS00000002
  onu_of() { v device list -o json | python3 -c '
import json, sys
for d in json.load(sys.stdin):
    if d.get("serialNumber") == sys.argv[1]:
        print(d.get("operStatus", ""), d.get("connectStatus", ""), d.get("reason", "") or "-")' "$1"; }
  # How often each event in "$@" is on voltha.events.
  events() { docker exec pai-redpanda rpk topic consume voltha.events -o :end -f '%v\n' 2>/dev/null |
    python3 -c '
import sys
data = sys.stdin.buffer.read()
print(" ".join(str(data.count(e.encode())) for e in sys.argv[1:]))' "$@"; }
  alarms=(ONU_DYING_GASP_RAISE_EVENT ONU_LOSS_OF_SIGNAL_RAISE_EVENT ONU_DYING_GASP_CLEAR_EVENT ONU_LOSS_OF_SIGNAL_CLEAR_EVENT)
  read -r gasp0 los0 gasp_clear0 los_clear0 < <(events "${alarms[@]}")
  gasp=0 los=0 gasp_clear=0 los_clear=0 now=""
  curl -sf -X POST "$sim/api/onus/$lsn/power-off" >/dev/null || fail "cannot power off $lsn"
  until read -r gasp los _ < <(events "${alarms[@]}") && ((gasp > gasp0 && los > los0)) &&
    [[ "$(onu_of "$lsn")" == *UNREACHABLE* ]]; do
    ((SECONDS < deadline)) || fail "after power-off $lsn is $(onu_of "$lsn"), events (dying gasp, LOS raised): $gasp $los"
    sleep 2
  done
  echo "[$((SECONDS - t0))s] LOS: $lsn powered off; voltha.events has ONU_DYING_GASP and ONU_LOSS_OF_SIGNAL raised," \
    "VOLTHA has the ONU $(onu_of "$lsn")"
  curl -sf -X POST "$sim/api/onus/$lsn/power-on" >/dev/null || fail "cannot power on $lsn"
  until read -r _ _ gasp_clear los_clear < <(events "${alarms[@]}") &&
    ((gasp_clear > gasp_clear0 && los_clear > los_clear0)) && now="$(onu_of "$lsn")" && [[ "$now" =~ ^$ONU_DONE$ ]]; do
    ((SECONDS < deadline)) || fail "after power-on $lsn is $(onu_of "$lsn"), events (dying gasp, LOS cleared): $gasp_clear $los_clear"
    sleep 3
  done
  echo "[$((SECONDS - t0))s] LOS: $lsn powered on; both cleared, VOLTHA has the ONU $now again"
fi
[[ -z "${KEEP_DEVICES:-}" ]] || exit 0

# Disable and delete through VOLTHA; the agent removes the ONUs on the chip.
for id in "${olt_ids[@]}"; do
  v device disable "$id" >/dev/null
done
sleep 5
for id in "${olt_ids[@]}"; do
  # With active ONUs the core waits on the logical device's event queue,
  # which nothing drains without an SDN controller, before it finishes.
  v -t 120s device delete "$id" >/dev/null
done
until [[ "$(v device list -q | wc -l)" == 0 ]]; do
  ((SECONDS < deadline)) || fail "devices left after delete"
  sleep 2
done
echo "voltha e2e passed: $OLTS OLTs, $expect_onus ONUs, $((SECONDS - t0)) s"
