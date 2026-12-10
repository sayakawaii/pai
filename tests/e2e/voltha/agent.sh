#!/bin/sh
# Runs pai-openolt-agent for one OLT of the VOLTHA e2e (docker-compose.yml).
#   agent.sh <olt number>
# With UPLINK set (pai-saivs image, CAP_NET_ADMIN): the OLT's switch is
# SONiC's virtual SAI switch, NNI 0 its port on lane 29, wired through a veth
# to a DHCP server and multicast router (uplink.py) whose counters land in
# /tmp/uplink.json.
# With N1 set as well: PON port i is the switch's port on lane 33 + 4i, wired
# through a veth to vpai's port towards the switch, and subscriber frames
# are lifted in the switch (--subscriber-traps switch) and multicast is
# replicated there (--switch-multicast).
set -e
n="$1"
config="transport=kafka,brokers=redpanda:9092,olt_id=olt-$n,max_pon_ports=32,omci.format=g988"
set -- "${BUILD_DIR:-build/dev}/adapters/openolt/pai-openolt-agent" --listen 0.0.0.0:9191 \
  --pon-ports "${PONS:-16}" --serial-number "pai-olt-$n"
veth() {
  ip link add "$1" type veth peer name "$2"
  for dev in "$1" "$2"; do
    sysctl -qw "net.ipv6.conf.$dev.disable_ipv6=1" 2>/dev/null || true
    ip link set "$dev" up
  done
}
if [ -n "${UPLINK:-}" ]; then
  # Lane map interface names are letters and digits only.
  veth swnni0 uplink0
  echo "swnni0:29,30,31,32" >/tmp/lanemap.ini
  python3 "$(dirname "$0")/uplink.py" uplink0 /tmp/uplink.json >/tmp/uplink.log 2>&1 &
  set -- "$@" --sai-library "${PAI_SAI_LIBRARY:-libsaivs.so.0}" --sai-nni 0=29 \
    --sai-profile SAI_VS_SWITCH_TYPE=SAI_VS_SWITCH_TYPE_BCM56850,SAI_VS_HOSTIF_USE_TAP_DEVICE=true,SAI_VS_INTERFACE_LANE_MAP_FILE=/tmp/lanemap.ini
  if [ -n "${N1:-}" ]; then
    i=0
    while [ "$i" -lt "${PONS:-16}" ]; do
      lane=$((33 + 4 * i))
      veth "swpon$i" "vpon$i"
      echo "swpon$i:$lane,$((lane + 1)),$((lane + 2)),$((lane + 3))" >>/tmp/lanemap.ini
      config="$config,switch.netdev.$i=vpon$i"
      set -- "$@" --sai-pon "$i=$lane"
      i=$((i + 1))
    done
    set -- "$@" --subscriber-traps switch --switch-multicast
  fi
fi
exec "$@" --config "$config"
