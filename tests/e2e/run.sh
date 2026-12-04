#!/usr/bin/env bash
# End-to-end: vpai over Kafka against gopon's ont-simulator.
#
# Starts redpanda + ont-simulator from a gopon checkout with a generated ONU
# fleet, then runs `paictl bringup` inside the pai-dev image on the compose
# network. glob (gopon's OLT) must not run at the same time: vpai takes its
# place on the PLOAM/OMCI/DBA topics.
#
#   GOPON_DIR     gopon checkout              (default: ../gopon next to this repo)
#   ONUS, PONS    fleet size per OLT          (default: 1024 over 16 PONs)
#   OLTS          1, or 2 to add gopon's ont-simulator-2 (olt-2) and drive
#                 both chips from one paictl process
#   BUILD_DIR     pai build tree, repo-relative (default: build/dev)
#   OMCI_FORMAT   vpai omci.format: g988 or json (default: g988)
#   KEEP_STACK    leave containers running when set
#   PAICTL_TESTS  bring-up checks (default: all of them)
#   CLIENT        paictl (default), or openolt: run pai-openolt-agent on vpai
#                 and drive it over gRPC with pai-openolt-e2e as VOLTHA's
#                 openolt adapter would (OLTS=1 only), or voltha: run
#                 VOLTHA (rw-core, openolt and openonu adapters) against one
#                 pai-openolt-agent per OLT and check it with voltctl
#   VOLTCTL       voltctl binary for CLIENT=voltha (default: voltctl)
#   ONU_DONE      ONU state CLIENT=voltha waits for (see voltha/check.sh)
#   ONOS          with CLIENT=voltha: also run ONOS and ofagent, provision a
#                 subscriber on every UNI and remove them again
#   KEEP_DEVICES  with CLIENT=voltha: stop before disabling and deleting the
#                 OLTs in VOLTHA
#   UPLINK        with CLIENT=voltha ONOS=1: give each OLT a switch (SONiC's
#                 virtual SAI switch, pai-saivs image) with a DHCP server and
#                 a multicast router behind its NNI, relay DHCP through
#                 ONOS's dhcpl2relay and proxy IGMP through its igmpproxy
#   N1            with UPLINK: N:1 VLANs (one S-tag and C-tag for every
#                 subscriber of an OLT); subscriber frames are lifted in the
#                 switch, which tells GEM ports apart by their internal tag
#   VOLTHA_OPENONU_IMAGE, OPENONU_MIB_AUDIT_INTERVAL
#                 openonu adapter image and its MIB audit interval (default
#                 0s: off, see docs/openolt.md)
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
GOPON_DIR="${GOPON_DIR:-$REPO/../gopon}"
ONUS="${ONUS:-1024}"
PONS="${PONS:-16}"
OLTS="${OLTS:-1}"
BUILD_DIR="${BUILD_DIR:-build/dev}"
IMAGE="${PAI_DEV_IMAGE:-pai-dev}"
TIMEOUT="${TIMEOUT:-600}"
PAICTL_TESTS="${PAICTL_TESTS:---mib-upload --fault-test --protection-test --warm-restart-test}"

command -v docker >/dev/null || { echo "docker not available, skipping"; exit 77; }
[[ -f "$GOPON_DIR/docker-compose.yml" ]] || { echo "gopon not found at $GOPON_DIR, skipping"; exit 77; }
[[ -x "$REPO/$BUILD_DIR/tools/paictl/paictl" ]] || { echo "build $BUILD_DIR first"; exit 1; }
[[ "$OLTS" == 1 || "$OLTS" == 2 ]] || { echo "OLTS must be 1 or 2"; exit 1; }
CLIENT="${CLIENT:-paictl}"
if [[ "$CLIENT" == openolt ]]; then
  [[ "$OLTS" == 1 ]] || { echo "CLIENT=openolt runs one OLT"; exit 1; }
  [[ -x "$REPO/$BUILD_DIR/adapters/openolt/pai-openolt-agent" ]] || { echo "build $BUILD_DIR with gRPC first"; exit 1; }
fi
if [[ "$CLIENT" == voltha ]]; then
  [[ -x "$REPO/$BUILD_DIR/adapters/openolt/pai-openolt-agent" ]] || { echo "build $BUILD_DIR with gRPC first"; exit 1; }
  command -v "${VOLTCTL:-voltctl}" >/dev/null || { echo "voltctl not found (set VOLTCTL)"; exit 1; }
fi
AGENT_IMAGE="$IMAGE"
if [[ -n "${UPLINK:-}" ]]; then
  [[ "$CLIENT" == voltha && -n "${ONOS:-}" ]] || { echo "UPLINK needs CLIENT=voltha ONOS=1"; exit 1; }
  AGENT_IMAGE="${PAI_SAIVS_IMAGE:-pai-saivs}"
  [[ -z "${N1:-}" ]] || ((PONS <= 24)) || { echo "N1 takes at most 24 PON ports (switch ports)"; exit 1; }
fi
if [[ -n "${N1:-}" && -z "${UPLINK:-}" ]]; then
  echo "N1 needs UPLINK"; exit 1
  docker image inspect "$AGENT_IMAGE" >/dev/null 2>&1 ||
    { echo "build $AGENT_IMAGE first: docker build -t pai-saivs -f docker/Dockerfile.saivs docker"; exit 1; }
fi

WORK="$(mktemp -d)"

# Same format as gopon's scripts/gen-onts.sh; one vendor ID per OLT keeps
# serial numbers unique across chips.
# VOLTHA's openonu adapter Sets the T-CONTs and priority queues an ONU
# creates itself instead of creating them.
gen_fleet() {
  local extra=""
  [[ "${CLIENT:-paictl}" == voltha ]] && extra=", onu_created_qos: true, optical_avc: false"
  echo "onus:"
  for ((i = 1; i <= ONUS; i++)); do
    printf -- "  - { serial_number: %s%08x, pon: %d, vendor: %s, auto_activate: true%s }\n" \
      "$1" "$i" $(((i - 1) % PONS)) "$1" "$extra"
  done
}

SIMS=(ont-simulator)
OLT_IDS=olt-1
gen_fleet SIMS >"$WORK/onts-1.yaml"
{
  echo "services:"
  echo "  ont-simulator:"
  echo "    volumes:"
  echo "      - $WORK/onts-1.yaml:/etc/onts.yaml:ro"
} >"$WORK/override.yml"
if [[ "$OLTS" == 2 ]]; then
  SIMS+=(ont-simulator-2)
  OLT_IDS=olt-1,olt-2
  gen_fleet SIMT >"$WORK/onts-2.yaml"
  # Reuse the ont-simulator image instead of building a second one.
  {
    echo "  ont-simulator-2:"
    echo "    image: gopon-ont-simulator:latest"
    echo "    volumes:"
    echo "      - $WORK/onts-2.yaml:/etc/onts.yaml:ro"
  } >>"$WORK/override.yml"
fi

compose() {
  docker compose --project-directory "$GOPON_DIR" -f "$GOPON_DIR/docker-compose.yml" -f "$WORK/override.yml" \
    --profile multi-olt "$@"
}

vcompose() {
  local profile=()
  [[ "$OLTS" == 2 ]] && profile=(--profile multi-olt)
  if [[ -n "${ONOS:-}" ]]; then profile+=(--profile onos); else profile+=(--profile no-controller); fi
  PAI_REPO="$REPO" PONS="$PONS" BUILD_DIR="$BUILD_DIR" GOPON_NETWORK="${NETWORK:-gopon_default}" \
    PAI_AGENT_IMAGE="$AGENT_IMAGE" UPLINK="${UPLINK:-}" N1="${N1:-}" \
    docker compose -f "$REPO/tests/e2e/voltha/docker-compose.yml" "${profile[@]}" "$@"
}

cleanup() {
  if [[ "$CLIENT" == voltha && -z "${KEEP_STACK:-}" ]]; then
    vcompose --profile multi-olt --profile onos --profile no-controller down >/dev/null 2>&1 || true
  fi
  [[ -n "${KEEP_STACK:-}" ]] || compose stop "${SIMS[@]}" >/dev/null 2>&1 || true
  rm -rf "$WORK"
}
trap cleanup EXIT

for olt in glob:gopon-glob glob2:gopon-glob2; do
  if docker ps --format '{{.Names}}' | grep -qx "${olt#*:}"; then
    echo "stopping ${olt#*:} for the duration of the test"
    compose stop "${olt%%:*}" >/dev/null
  fi
done

compose up -d --no-build --wait redpanda
# The simulators' consumer groups resume from their committed offsets; skip
# whatever earlier runs left behind, or the simulators replay it (cold stops
# deactivate every ONU) and stall discovery.
compose stop "${SIMS[@]}" >/dev/null 2>&1 || true
for id in ${OLT_IDS//,/ }; do
  # A simulator killed on stop stays a group member until its session times
  # out; a new one joining before that sits in a rebalance and stops
  # consuming in the middle of the bring-up.
  for ((i = 0; i < 90; i++)); do
    state="$(docker exec gopon-redpanda rpk group describe "ont-sim-$id" 2>/dev/null | awk '$1 == "STATE" {print $2}')"
    [[ -z "$state" || "$state" == Empty || "$state" == Dead ]] && break
    ((i == 0)) && echo "waiting for consumer group ont-sim-$id to drain ($state)"
    sleep 1
  done
  docker exec gopon-redpanda rpk group seek "ont-sim-$id" --to end >/dev/null 2>&1 || true
done
compose up -d --no-build --force-recreate "${SIMS[@]}"
sleep 3  # join the consumer groups before bring-up
NETWORK="$(docker inspect gopon-redpanda --format '{{range $k, $v := .NetworkSettings.Networks}}{{$k}}{{end}}')"

if [[ "$CLIENT" == voltha ]]; then
  echo "running VOLTHA with pai-openolt-agent on $OLT_IDS: $ONUS ONUs over $PONS PONs each, network $NETWORK"
  # Fresh etcd: VOLTHA keeps devices and adapter registrations there.
  vcompose --profile multi-olt --profile onos --profile no-controller down >/dev/null 2>&1 || true
  vcompose up -d >/dev/null
  VOLTCTL="${VOLTCTL:-voltctl}" "$REPO/tests/e2e/voltha/check.sh" "$OLTS" "$ONUS" "$PONS" "$TIMEOUT"
  exit
fi

if [[ "$CLIENT" == openolt ]]; then
  echo "running pai-openolt-agent on olt-1 and the OpenOLT client: $ONUS ONUs over $PONS PONs, network $NETWORK"
  docker run --rm --network "$NETWORK" -v "$REPO:/src" -w /src -e PAI_DRIVER_PATH="/src/$BUILD_DIR/drivers/vpai" \
    "$IMAGE" sh -c "
      $BUILD_DIR/adapters/openolt/pai-openolt-agent --listen 127.0.0.1:9191 --pon-ports $PONS \
        --config transport=kafka,brokers=redpanda:9092,olt_id=olt-1,max_pon_ports=32,omci.format=g988 &
      agent=\$!
      $BUILD_DIR/adapters/openolt/pai-openolt-e2e --agent 127.0.0.1:9191 --onus $ONUS --pons $PONS --timeout $TIMEOUT
      rc=\$?
      kill -INT \$agent; wait \$agent
      exit \$rc"
  exit
fi

echo "running paictl bringup on $OLT_IDS: $ONUS ONUs over $PONS PONs each, network $NETWORK"
docker run --rm --network "$NETWORK" -v "$REPO:/src" -w /src "$IMAGE" \
  "$BUILD_DIR/tools/paictl/paictl" bringup \
    --driver "$BUILD_DIR/drivers/vpai/libpai_drv_vpai.so" \
    -c transport=kafka -c brokers=redpanda:9092 -c max_pon_ports=32 -c omci.format="${OMCI_FORMAT:-g988}" \
    --olt-ids "$OLT_IDS" \
    --pons "$PONS" --onus "$ONUS" --timeout "$TIMEOUT" \
    $PAICTL_TESTS
