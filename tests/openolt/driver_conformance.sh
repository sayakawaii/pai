#!/bin/sh
# The conformance core tier through the OpenOLT driver: pai_conformance loads
# libpai_drv_openolt, which talks gRPC to pai-openolt-agent on vpai loopback.
# Usage: driver_conformance.sh AGENT VPAI_DIR OPENOLT_DRIVER CONFORMANCE
set -eu
agent=$1 vpai_dir=$2 driver=$3 conformance=$4
port=$((20000 + $$ % 20000))
log=$(mktemp)
trap 'kill $pid 2>/dev/null || :; rm -f "$log"' EXIT

PAI_DRIVER_PATH=$vpai_dir "$agent" --listen 127.0.0.1:$port --pon-ports 2 \
  --config transport=loopback,loopback.onus=4,loopback.pons=2,loopback.sn_interval_ms=50,beacon_ms=200,dba_cycle_ms=100,discovery_holdoff_ms=500,step_timeout_ms=300,omci.format=g988 \
  >"$log" 2>&1 &
pid=$!

# Not covered over OpenOLT: password authentication (the protocol has none) and
# the PON port's SN/PLOAM counters (no statistic carries them).
PAI_CONFORMANCE_DRIVER=$driver PAI_CONFORMANCE_CONFIG=address=127.0.0.1:$port PAI_CONFORMANCE_FIXTURE=none \
  "$conformance" --gtest_filter='Core.*:Flows.*:HostPath.*-Core.Password*:Core.DiscoversActivatesAndProvisions:HostPath.CreateValidateAndReadBack' || {
  cat "$log"
  exit 1
}
