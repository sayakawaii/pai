#!/usr/bin/env bash
# End-to-end: vpai over Kafka against gopon's ont-simulator.
#
# Starts redpanda + ont-simulator from a gopon checkout with a generated ONU
# fleet, then runs `paictl bringup` inside the pai-dev image on the compose
# network. glob (gopon's OLT) must not run at the same time: vpai takes its
# place on the PLOAM/OMCI/DBA topics.
#
#   GOPON_DIR   gopon checkout              (default: ../gopon next to this repo)
#   ONUS, PONS  fleet size                  (default: 1024 over 16 PONs)
#   BUILD_DIR   pai build tree, repo-relative (default: build/dev)
#   KEEP_STACK  leave containers running when set
#   PAICTL_TESTS  bring-up checks (default: all of them)
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
GOPON_DIR="${GOPON_DIR:-$REPO/../gopon}"
ONUS="${ONUS:-1024}"
PONS="${PONS:-16}"
BUILD_DIR="${BUILD_DIR:-build/dev}"
IMAGE="${PAI_DEV_IMAGE:-pai-dev}"
TIMEOUT="${TIMEOUT:-600}"
PAICTL_TESTS="${PAICTL_TESTS:---mib-upload --fault-test --protection-test --warm-restart-test}"

command -v docker >/dev/null || { echo "docker not available, skipping"; exit 77; }
[[ -f "$GOPON_DIR/docker-compose.yml" ]] || { echo "gopon not found at $GOPON_DIR, skipping"; exit 77; }
[[ -x "$REPO/$BUILD_DIR/tools/paictl/paictl" ]] || { echo "build $BUILD_DIR first"; exit 1; }

WORK="$(mktemp -d)"
FLEET="$WORK/onts.yaml"
# Same format as gopon's scripts/gen-onts.sh.
{
  echo "onus:"
  for ((i = 1; i <= ONUS; i++)); do
    printf -- "  - { serial_number: SIMS%08x, pon: %d, vendor: SIMS, auto_activate: true }\n" "$i" $(((i - 1) % PONS))
  done
} >"$FLEET"

cat >"$WORK/override.yml" <<EOF
services:
  ont-simulator:
    volumes:
      - $FLEET:/etc/onts.yaml:ro
EOF

compose() { docker compose --project-directory "$GOPON_DIR" -f "$GOPON_DIR/docker-compose.yml" -f "$WORK/override.yml" "$@"; }

# The simulator's consumer group resumes from its committed offset, so it must
# drain what paictl sent last (cold stop deactivates every ONU) before it
# stops, or the next run's simulator replays it.
cleanup() {
  if [[ -z "${KEEP_STACK:-}" ]]; then sleep 2; compose stop ont-simulator >/dev/null 2>&1 || true; fi
  rm -rf "$WORK"
}
trap cleanup EXIT

if docker ps --format '{{.Names}}' | grep -qx gopon-glob; then
  echo "stopping gopon-glob for the duration of the test"
  compose stop glob >/dev/null
fi

compose up -d --no-build --wait redpanda
compose up -d --no-build --force-recreate ont-simulator
sleep 3  # join the consumer group and consume any backlog before bring-up
NETWORK="$(docker inspect gopon-redpanda --format '{{range $k, $v := .NetworkSettings.Networks}}{{$k}}{{end}}')"

echo "running paictl bringup: $ONUS ONUs over $PONS PONs on network $NETWORK"
docker run --rm --network "$NETWORK" -v "$REPO:/src" -w /src "$IMAGE" \
  "$BUILD_DIR/tools/paictl/paictl" bringup \
    --driver "$BUILD_DIR/drivers/vpai/libpai_drv_vpai.so" \
    -c transport=kafka -c brokers=redpanda:9092 -c olt_id=olt-1 -c max_pon_ports=32 \
    --pons "$PONS" --onus "$ONUS" --timeout "$TIMEOUT" \
    $PAICTL_TESTS
