#!/usr/bin/env bash
# End-to-end: vpai over Kafka against pai-onusim.
#
# Starts Redpanda and one pai-onusim per OLT (tests/e2e/sim), then runs
# `paictl bringup` inside the pai-dev image on the compose network.
#
#   ONUS, PONS    fleet size per OLT          (default: 1024 over 16 PONs)
#   OLTS          1, or 2 to add a second simulator (olt-2) and drive both
#                 chips from one paictl process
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
#   LOS           with CLIENT=voltha: power an ONU off in the simulator and
#                 check VOLTHA's dying gasp and LOS events and the ONU
#                 unreachable, then power it on and check both cleared
#   KEEP_DEVICES  with CLIENT=voltha: stop before disabling and deleting the
#                 OLTs in VOLTHA
#   UPLINK        with CLIENT=voltha ONOS=1: give each OLT a switch (SONiC's
#                 virtual SAI switch, pai-saivs image) with a DHCP server and
#                 a multicast router behind its NNI, relay DHCP through
#                 ONOS's dhcpl2relay and proxy IGMP through its igmpproxy
#                 Or conformance: run pai-conformance on vpai over Kafka, with
#                 libpai_fixture_command.so driving the simulator as a lab
#                 test bed (tests/fixture/onusim-bed); fleet default 8 ONUs
#                 on 2 PONs; REPORT names the JSON report (default
#                 BUILD_DIR/conformance-onusim.json)
#   N1            with UPLINK: N:1 VLANs (one S-tag and C-tag for every
#                 subscriber of an OLT); subscriber frames are lifted in the
#                 switch, which tells GEM ports apart by their internal tag
#   VOLTHA_OPENONU_IMAGE, OPENONU_MIB_AUDIT_INTERVAL
#                 openonu adapter image and its MIB audit interval (default
#                 0s: off, see docs/openolt.md)
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CLIENT="${CLIENT:-paictl}"
if [[ "$CLIENT" == conformance ]]; then ONUS="${ONUS:-8}" PONS="${PONS:-2}"; fi
ONUS="${ONUS:-1024}"
PONS="${PONS:-16}"
OLTS="${OLTS:-1}"
BUILD_DIR="${BUILD_DIR:-build/dev}"
IMAGE="${PAI_DEV_IMAGE:-pai-dev}"
TIMEOUT="${TIMEOUT:-600}"
PAICTL_TESTS="${PAICTL_TESTS:---mib-upload --fault-test --protection-test --warm-restart-test}"

command -v docker >/dev/null || { echo "docker not available, skipping"; exit 77; }
[[ -x "$REPO/$BUILD_DIR/tools/paictl/paictl" && -x "$REPO/$BUILD_DIR/tools/onusim/pai-onusim" ]] ||
  { echo "build $BUILD_DIR first"; exit 1; }
[[ "$OLTS" == 1 || "$OLTS" == 2 ]] || { echo "OLTS must be 1 or 2"; exit 1; }
if [[ "$CLIENT" == openolt || "$CLIENT" == conformance ]]; then
  [[ "$OLTS" == 1 ]] || { echo "CLIENT=$CLIENT runs one OLT"; exit 1; }
fi
if [[ "$CLIENT" == openolt ]]; then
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
  docker image inspect "$AGENT_IMAGE" >/dev/null 2>&1 ||
    { echo "build $AGENT_IMAGE first: docker build -t pai-saivs -f docker/Dockerfile.saivs docker"; exit 1; }
fi
if [[ -n "${N1:-}" && -z "${UPLINK:-}" ]]; then
  echo "N1 needs UPLINK"; exit 1
fi

# Serial numbers SIMS00000001... on olt-1 and SIMT... on olt-2, spread over
# the PONs in turn. VOLTHA's openonu adapter Sets the T-CONTs and priority
# queues an ONU creates itself instead of creating them.
ONUSIM_ARGS=""
[[ "$CLIENT" == voltha ]] && ONUSIM_ARGS="--onu-created-qos"
OLT_IDS=olt-1
[[ "$OLTS" == 2 ]] && OLT_IDS=olt-1,olt-2
NETWORK="${PAI_NETWORK:-pai-e2e}"

scompose() {
  local profile=()
  [[ "$OLTS" == 2 ]] && profile=(--profile multi-olt)
  PAI_REPO="$REPO" BUILD_DIR="$BUILD_DIR" PAI_DEV_IMAGE="$IMAGE" ONUS="$ONUS" PONS="$PONS" \
    ONUSIM_ARGS="$ONUSIM_ARGS" PAI_NETWORK="$NETWORK" \
    docker compose -f "$REPO/tests/e2e/sim/docker-compose.yml" "${profile[@]}" "$@"
}

vcompose() {
  local profile=()
  [[ "$OLTS" == 2 ]] && profile=(--profile multi-olt)
  if [[ -n "${ONOS:-}" ]]; then profile+=(--profile onos); else profile+=(--profile no-controller); fi
  PAI_REPO="$REPO" PONS="$PONS" BUILD_DIR="$BUILD_DIR" PAI_NETWORK="$NETWORK" \
    PAI_AGENT_IMAGE="$AGENT_IMAGE" UPLINK="${UPLINK:-}" N1="${N1:-}" \
    docker compose -f "$REPO/tests/e2e/voltha/docker-compose.yml" "${profile[@]}" "$@"
}

cleanup() {
  local rc=$?
  if ((rc != 0)); then
    echo "--- container logs (exit $rc) ---" >&2
    [[ "$CLIENT" != voltha ]] ||
      vcompose --profile multi-olt --profile onos --profile no-controller logs --no-color --tail 60 >&2 || true
    scompose --profile multi-olt logs --no-color --tail 30 onusim-1 onusim-2 >&2 || true
    for port in 7200 7201; do
      curl -sf "http://127.0.0.1:$port/api/onus" >&2 && echo >&2 || true
    done
  fi
  if [[ -z "${KEEP_STACK:-}" ]]; then
    [[ "$CLIENT" != voltha ]] ||
      vcompose --profile multi-olt --profile onos --profile no-controller down >/dev/null 2>&1 || true
    scompose --profile multi-olt down >/dev/null 2>&1 || true
  fi
}
trap cleanup EXIT

# A fresh broker each run: nothing from earlier runs to replay.
scompose --profile multi-olt down >/dev/null 2>&1 || true
scompose up -d --wait redpanda >/dev/null 2>&1
docker exec pai-redpanda rpk topic create ploam.downstream ploam.upstream omci.downstream omci.upstream \
  dba.sr dba.grants commands pkt.upstream pkt.downstream >/dev/null
# The VOLTHA adapters exit at start when their event topic is missing; a
# metadata lookup does not auto-create it.
[[ "$CLIENT" != voltha ]] || docker exec pai-redpanda rpk topic create voltha.events >/dev/null
scompose up -d >/dev/null 2>&1
for ((i = 0; i < 30; i++)); do
  curl -sf http://127.0.0.1:7200/api/onus >/dev/null && break
  sleep 1
done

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

if [[ "$CLIENT" == conformance ]]; then
  report="${REPORT:-$BUILD_DIR/conformance-onusim.json}"
  echo "running pai-conformance on vpai over Kafka, olt-1 with $ONUS ONUs over $PONS PONs, network $NETWORK"
  docker run --rm --network "$NETWORK" -u "$(id -u):$(id -g)" -v "$REPO:/src" -w /src \
    -e PAI_DRIVER_PATH="/src/$BUILD_DIR/drivers/vpai" \
    -e PAI_CONFORMANCE_CONFIG="transport=kafka,brokers=redpanda:9092,olt_id=olt-1,max_pon_ports=32,omci.format=g988,trace=1" \
    -e PAI_CONFORMANCE_FIXTURE="/src/$BUILD_DIR/fixtures/command/libpai_fixture_command.so" \
    -e PAI_CONFORMANCE_FIXTURE_CONFIG=script=/src/tests/fixture/onusim-bed \
    -e ONUSIM_REST=http://pai-onusim-1:7200 \
    -e PAI_CONFORMANCE_TESTBED="${TESTBED:-/src/tests/fixture/onusim-bed.json}" \
    -e PAI_CONFORMANCE_REPORT="/src/$report" \
    "$IMAGE" "$BUILD_DIR/tests/pai-conformance" ${GTEST_FILTER:+--gtest_filter=$GTEST_FILTER}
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
