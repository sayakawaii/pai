#!/usr/bin/env bash
# Provisions every PAI OLT in VOLTHA and waits until VOLTHA reports the OLTs
# active with their ports and every ONU through the openonu adapter's
# initial MIB download. Run by tests/e2e/run.sh with CLIENT=voltha.
#   check.sh <olt count> <ONUs per OLT> <PONs per OLT> <timeout s>
# ONU_DONE overrides the "<oper status> <connect status> <reason>" an ONU
# must reach, e.g. "ACTIVATING REACHABLE discovery-mibsync-complete" to stop
# after the MIB upload.
set -euo pipefail

OLTS="$1" ONUS="$2" PONS="$3" TIMEOUT="$4"
VOLTCTL="${VOLTCTL:-voltctl}"
ONU_DONE="${ONU_DONE:-ACTIVE REACHABLE initial-mib-downloaded}"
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
  onus_ok="$(grep -c "^brcm_openomci_onu $ONU_DONE\$" <<<"$s" || true)"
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
