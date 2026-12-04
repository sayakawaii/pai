#!/usr/bin/env python3
"""ONOS side of the VOLTHA e2e (check.sh with ONOS set).

  onos.py setup <olts> <onus>       wait for ONOS, keep only the access apps,
                                    push the sadis entries for the e2e fleet
  onos.py subscribers add|remove    provision / remove every UNI of every OLT
  onos.py flows                     per device: "<id> <olt app flows added>
                                    <olt app flows not added>"
  onos.py devices                   per device: "<id> <available> <UNIs enabled>"
  onos.py igmp                      configure igmpproxy (with UPLINK)

Subscriber s of OLT o (both from 1) uses S-tag 10 + o, C-tag 100 + s, tech
profile 64 and the "Default" bandwidth profile. With N1 set the C-tag is
100 for all of them and each has MAC 02:00:00:<o - 1>:<s>.
"""
import base64
import json
import os
import sys
import time
import urllib.error
import urllib.request

ONOS = os.environ.get("ONOS_REST", "http://127.0.0.1:8181")
AUTH = "Basic " + base64.b64encode(b"onos:rocks").decode()
VENDORS = ["SIMS", "SIMT"]  # tests/e2e/run.sh gen_fleet
OLT_APP = "org.opencord.olt"
# aaa installs no flows; it answers EAPOL on the UNIs' default EAPOL traps.
KEEP = {"org.onosproject.drivers", "org.onosproject.openflow-base", "org.onosproject.optical-model",
        "org.opencord.sadis", "org.opencord.aaa", OLT_APP}
# With UPLINK the OLTs have a DHCP server behind their NNI; dhcpl2relay
# relays to it through the OLT's own uplink (UplinkPacketOut) and back, and
# finds the client of a reply through the hosts hostprovider learns from
# packet-ins.
DHCP_RELAY = "org.opencord.dhcpl2relay"
HOST_PROVIDER = "org.onosproject.hostprovider"
# igmpproxy proxies the subscribers' joins out of the OLT's uplink and
# answers the router's queries; its routes are kept by the mcast service,
# from which the mcast app makes the OLTs' multicast groups and flows.
IGMP_PROXY = "org.opencord.igmpproxy"
MCAST = "org.opencord.mcast"
if os.environ.get("UPLINK"):
    KEEP.update({DHCP_RELAY, HOST_PROVIDER, IGMP_PROXY, "org.onosproject.mcast", MCAST})
NNI_PORT = 16777216  # OpenOLT NNI 0 as numbered by VOLTHA
# N:1: every subscriber of an OLT shares C-tag 100 under the OLT's S-tag.
N1 = bool(os.environ.get("N1"))


def call(method, path, body=None, ok=(200, 204)):
    headers = {"Authorization": AUTH}
    data = None
    if body is not None:
        data = json.dumps(body).encode()
        headers["Content-Type"] = "application/json"  # ONOS answers 415 to it on a GET
    req = urllib.request.Request(ONOS + path, data=data, method=method, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            raw = r.read()
            return json.loads(raw) if raw else None
    except urllib.error.HTTPError as e:
        if e.code in ok:
            return None
        raise RuntimeError(f"{method} {path}: HTTP {e.code} {e.read()[:200]!r}") from None


def setup(olts, onus):
    deadline = time.time() + 600
    while True:
        try:
            apps = call("GET", "/onos/v1/applications")["applications"]
            if any(a["name"] == OLT_APP and a["state"] == "ACTIVE" for a in apps):
                break
        except (OSError, RuntimeError):
            pass
        if time.time() > deadline:
            sys.exit("ONOS did not come up")
        time.sleep(5)
    # The image starts every access app; the rest would trap DHCP, IGMP,
    # LLDP, ARP... with flows VOLTHA cannot place without an input port.
    for a in apps:
        if a["state"] == "ACTIVE" and a["name"] not in KEEP:
            call("DELETE", f"/onos/v1/applications/{a['name']}/active", ok=(200, 204, 404))
    for name in KEEP - {a["name"] for a in apps if a["state"] == "ACTIVE"}:
        call("POST", f"/onos/v1/applications/{name}/active")
    # VOLTHA's meter stats count no flows, so the olt app would remove a
    # bandwidth profile's meter while subscriber flows still use it.
    call("POST", "/onos/v1/configuration/org.opencord.olt.impl.OltMeterService", {"deleteMeters": "false"})
    if HOST_PROVIDER in KEEP:
        # Learn hosts without intercept flows (ARP, NDP) on the OLTs.
        call("POST", "/onos/v1/configuration/org.onosproject.provider.host.impl.HostLocationProvider",
             {"requestInterceptsEnabled": "false", "requestArp": "false"}, ok=(200, 204, 207))
    # DHCP and IGMP are trapped on the subscriber's UNI (sadis below) and,
    # for the server's and the multicast router's side, on the NNI.
    call("POST", "/onos/v1/configuration/org.opencord.olt.impl.OltFlowService",
         {"enableDhcpOnNni": "true", "enableIgmpOnNni": "true"})
    entries = []
    for o in range(olts):
        entries.append({"id": f"pai-olt-{o + 1}", "uplinkPort": NNI_PORT, "ipAddress": "0.0.0.0",
                        "nasId": f"pai-olt-{o + 1}"})
        for s in range(1, onus + 1):
            port = f"{VENDORS[o]}{s:08x}-1"
            tags = {"ponSTag": 10 + o + 1, "ponCTag": 100 + s, "technologyProfileId": 64,
                    "upstreamBandwidthProfile": "Default", "downstreamBandwidthProfile": "Default",
                    "isDhcpRequired": True, "isIgmpRequired": True}
            if N1:
                # The subscriber's MAC tells its downstream flows apart.
                tags.update(ponCTag=100, configuredMacAddress=f"02:00:00:{o:02x}:{s >> 8 & 255:02x}:{s & 255:02x}")
            entries.append({"id": port, "nasPortId": port, "circuitId": port, "remoteId": port[:-2],
                            "uniTagList": [tags]})
    nocache = {"cache": {"enabled": False}}
    apps = {"org.opencord.sadis": {
        "sadis": {"integration": nocache, "entries": entries},
        "bandwidthprofile": {"integration": nocache, "entries": [
            {"id": "Default", "cir": 50000, "cbs": 10000, "eir": 100000, "ebs": 10000, "air": 0}]}}}
    if DHCP_RELAY in KEEP:
        apps[DHCP_RELAY] = {"dhcpl2relay": {"useOltUplinkForServerPktInOut": True}}
    call("POST", "/onos/v1/network/configuration", {"apps": apps})
    active = [a["name"] for a in call("GET", "/onos/v1/applications")["applications"] if a["state"] == "ACTIVE"]
    print("ONOS apps:", " ".join(sorted(active)))


def devices():
    return [d for d in call("GET", "/onos/v1/devices")["devices"]]


def unis(dev):
    ports = call("GET", f"/onos/v1/devices/{dev}/ports")["ports"]
    return [p for p in ports if p["port"] != str(NNI_PORT) and not p["annotations"].get("portName", "").startswith("nni")]


def main():
    cmd = sys.argv[1]
    if cmd == "setup":
        setup(int(sys.argv[2]), int(sys.argv[3]))
    elif cmd == "igmp":
        # Reports go out of each OLT's uplink (sadis), not one global
        # connect point; the first OLT's NNI stands for the multicast source.
        # The openolt adapter finds the GEM port of a packet-out to a UNI by
        # the VID and PCP of the subscriber's packet-ins, so queries to the
        # UNI keep the joins' PCP 0.
        dev = devices()[0]["id"]
        call("POST", "/onos/v1/network/configuration", {"apps": {IGMP_PROXY: {"igmpproxy": {
            "globalConnectPointMode": "false", "sourceDeviceAndPort": f"{dev}/{NNI_PORT}",
            "FastLeave": "true", "IgmpUniCos": "0"}}}})
    elif cmd == "devices":
        for d in devices():
            print(d["id"], str(d["available"]).lower(), sum(1 for p in unis(d["id"]) if p["isEnabled"]))
    elif cmd == "subscribers":
        method = {"add": "POST", "remove": "DELETE"}[sys.argv[2]]
        # Each subscriber is several flows, each several OMCI round trips per
        # ONU; hundreds at once outlast VOLTHA's and ONOS's flow deadlines.
        pace = float(os.environ.get("ONOS_SUBSCRIBER_PACE", "0.25"))
        for d in devices():
            for p in unis(d["id"]):
                call(method, f"/onos/olt/oltapp/{d['id']}/{p['port']}")
                time.sleep(pace)
    elif cmd == "flows":
        for d in devices():
            flows = [f for f in call("GET", f"/onos/v1/flows/{d['id']}")["flows"] if f["appId"] == OLT_APP]
            added = sum(1 for f in flows if f["state"] == "ADDED")
            print(d["id"], added, len(flows) - added)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
