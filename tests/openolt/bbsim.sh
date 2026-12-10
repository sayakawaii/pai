#!/usr/bin/env bash
# The conformance core, flow and host-path tiers through the OpenOLT driver
# against BBSim (VOLTHA's OLT simulator) in Docker. Run from the repository
# root after building the dev preset.
#
# BBSIM_IMAGE  BBSim image (default voltha/bbsim:1.16.2)
# BBSIM_PORT   its OpenOLT gRPC port (default 50060)
# B            build directory (default build/dev)
set -euo pipefail
image=${BBSIM_IMAGE:-voltha/bbsim:1.16.2}
port=${BBSIM_PORT:-50060}
B=${B:-build/dev}
name=pai-bbsim-$$
cfg=$(mktemp -d)
trap 'docker rm -f "$name" >/dev/null 2>&1 || :; rm -rf "$cfg"' EXIT

# BBSim sizes its ID ranges from ONUs x UNIs; the tests need wider ones.
cat >"$cfg/pon.yaml" <<'EOF'
num_pon_ports: 2
ranges:
  - pon_id_range: {start: 0, end: 1}
    tech: "XGS-PON"
    onu_id_range: {start: 1, end: 127}
    alloc_id_range: {start: 1024, end: 16383}
    gemport_id_range: {start: 1024, end: 65534}
EOF
chmod -R a+rX "$cfg"
docker run -d --name "$name" --network host -v "$cfg:/cfg:ro" "$image" /app/bbsim \
  -pon 2 -onu 2 -uni 1 -logLevel warn -oltRebootDelay 1 -openolt_address ":$port" \
  -api_address :0 -rest_api_address :0 -dmi_server_address :0 -pon_port_config_file /cfg/pon.yaml >/dev/null
for _ in $(seq 60); do
  (exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null && break
  sleep 1
done

# Not covered over OpenOLT (as against pai-openolt-agent): password
# authentication, the PON port's SN/PLOAM counters, the trap COPY action.
# Not implemented by BBSim: DisableOnuSerialNumber, and GetOnuStatistics and
# GetGemPortStatistics return empty messages.
skip=Core.Password*:Core.DiscoversActivatesAndProvisions:HostPath.CreateValidateAndReadBack
skip+=:Core.DisabledOnuStopsInO7UntilEnabled:Core.CountsUpstreamBits:HostPath.SendsFramesDownstream
docker run --rm --network host -u "$(id -u):$(id -g)" -v "$PWD:/src" -w /src pai-dev \
  env PAI_CONFORMANCE_DRIVER="/src/$B/drivers/openolt/libpai_drv_openolt.so" \
  PAI_CONFORMANCE_CONFIG="address=127.0.0.1:$port" PAI_CONFORMANCE_FIXTURE=none \
  "$B/tests/pai-conformance" --gtest_filter="Core.*:Flows.*:HostPath.*-$skip" || {
  docker logs "$name" 2>&1 | tail -50
  exit 1
}
