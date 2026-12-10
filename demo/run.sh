#!/usr/bin/env bash
# PAI end-to-end demo in one command: simulated ONUs (pai-onusim) under the
# virtual OLT driver (vpai), and unmodified software above the PAI API.
# docs/demo.md tells the story act by act.
#
#   demo/run.sh [--step] [--voltha]
#
#   --step     wait for Enter before each act
#   --voltha   add the VOLTHA and ONOS act (pulls the VOLTHA images)
#   ONUS, PONS fleet of acts 1 to 3 (default 64 ONUs over 4 PONs)
#   BUILD_DIR  pai build tree, repo-relative (default build/dev); built in
#              the pai-dev image when missing
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-build/dev}"
IMAGE="${PAI_DEV_IMAGE:-pai-dev}"
export ONUS="${ONUS:-64}" PONS="${PONS:-4}" BUILD_DIR
STEP="" VOLTHA=""
for arg in "$@"; do
  case "$arg" in
    --step) STEP=1 ;;
    --voltha) VOLTHA=1 ;;
    -h | --help) sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown option $arg" >&2; exit 2 ;;
  esac
done

cd "$REPO"
logs="$BUILD_DIR/demo"
narrate() { python3 "$REPO/demo/narrate.py" "$@"; }

act() {
  printf '\n\033[1m== %s\033[0m\n' "$1"
  shift
  printf '   %s\n' "$@"
  if [[ -n "$STEP" ]]; then read -rp "   [Enter] " _; fi
}

# Runs an act's command with its output in $logs/<name>.log; the log is
# shown when the act fails.
run() {
  local name="$1"
  shift
  if ! "$@" >"$logs/$name.log" 2>&1; then
    tail -40 "$logs/$name.log" >&2
    echo "act failed, full log: $logs/$name.log" >&2
    exit 1
  fi
}

command -v docker >/dev/null || { echo "the demo needs docker" >&2; exit 1; }
docker image inspect "$IMAGE" >/dev/null 2>&1 ||
  docker build -t "$IMAGE" -f docker/Dockerfile.dev docker
if [[ ! -x "$BUILD_DIR/tools/onusim/pai-onusim" ]]; then
  echo "building PAI in $IMAGE (first run only)"
  docker run --rm -u "$(id -u):$(id -g)" -v "$REPO:/src" -w /src "$IMAGE" \
    sh -c 'cmake --preset dev >/dev/null && cmake --build --preset dev' >/dev/null
fi
mkdir -p "$logs"

act "1. A PAI application brings up $ONUS ONUs and rides out faults" \
  "paictl, written against the PAI API only, drives vpai over Kafka. pai-onusim" \
  "plays the ONUs: G.9807.1 activation, OMCI (G.988 MIB upload), keepalive." \
  "Then: LOS and dying gasp on single ONUs, a feeder cut under Type-B" \
  "protection, and a warm restart of the driver with every ONU kept."
run paictl tests/e2e/run.sh
narrate paictl "$logs/paictl.log"

act "2. VOLTHA's southbound, the OpenOLT API, on any PAI driver" \
  "pai-openolt-agent serves openolt.proto over PAI; a client makes the calls" \
  "VOLTHA's openolt adapter makes: activation, OMCI, tech profile, flows," \
  "statistics, ONU removal."
run openolt env CLIENT=openolt tests/e2e/run.sh
narrate openolt "$logs/openolt.log"

act "3. The conformance suite judges the driver on a test bed" \
  "pai-conformance runs against vpai with the simulator as the lab: a fixture" \
  "script cuts fibres and powers ONUs off through its HTTP API, as a lab script" \
  "would drive outlets and optical switches (docs/certification.md)."
report="$BUILD_DIR/demo/conformance.json"
run conformance env CLIENT=conformance REPORT="$report" ONUS=8 PONS=2 tests/e2e/run.sh
narrate conformance "$report"

act "4. The claim a vendor would publish" \
  "pai-conformance-report checks the report and renders it for docs/claims."
python3 tools/conformance/pai-conformance-report "$report" -o "$logs/claim.md"
echo "   $logs/claim.md"

if [[ -n "$VOLTHA" ]]; then
  act "5. VOLTHA and ONOS manage two PAI OLTs" \
    "Unmodified VOLTHA (rw-core, openolt and openonu adapters) and ONOS with the" \
    "access apps provision a subscriber on every UNI of 2 x 16 ONUs; then an ONU" \
    "loses power and VOLTHA reports dying gasp and LOS, cleared once it is back."
  command -v voltctl >/dev/null || { echo "act 5 needs voltctl on PATH" >&2; exit 1; }
  run voltha env CLIENT=voltha ONOS=1 LOS=1 OLTS=2 ONUS=16 PONS=2 TIMEOUT=900 tests/e2e/run.sh
  narrate voltha "$logs/voltha.log"
fi

printf '\n\033[1mDone.\033[0m Logs in %s\n' "$logs"
