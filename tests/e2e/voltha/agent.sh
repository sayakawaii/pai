#!/bin/sh
# Runs pai-openolt-agent for one OLT of the VOLTHA e2e (docker-compose.yml).
#   agent.sh <olt number>
# With UPLINK set (pai-saivs image, CAP_NET_ADMIN): the OLT's switch is
# SONiC's virtual SAI switch, NNI 0 its port on lane 29, wired through a veth
# to a DHCP server (uplink.py) whose counters land in /tmp/uplink.json.
set -e
n="$1"
set -- "${BUILD_DIR:-build/dev}/adapters/openolt/pai-openolt-agent" --listen 0.0.0.0:9191 \
  --pon-ports "${PONS:-16}" --serial-number "pai-olt-$n" \
  --config "transport=kafka,brokers=redpanda:9092,olt_id=olt-$n,max_pon_ports=32,omci.format=g988"
if [ -n "${UPLINK:-}" ]; then
  # Lane map interface names are letters and digits only.
  ip link add swnni0 type veth peer name uplink0
  ip link set swnni0 up
  ip link set uplink0 up
  echo "swnni0:29,30,31,32" >/tmp/lanemap.ini
  python3 "$(dirname "$0")/uplink.py" uplink0 /tmp/uplink.json >/tmp/uplink.log 2>&1 &
  set -- "$@" --sai-library "${PAI_SAI_LIBRARY:-libsaivs.so.0}" --sai-nni 0=29 \
    --sai-profile SAI_VS_SWITCH_TYPE=SAI_VS_SWITCH_TYPE_BCM56850,SAI_VS_HOSTIF_USE_TAP_DEVICE=true,SAI_VS_INTERFACE_LANE_MAP_FILE=/tmp/lanemap.ini
fi
exec "$@"
