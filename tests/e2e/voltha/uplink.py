#!/usr/bin/env python3
"""The network behind an OLT's NNI in the VOLTHA e2e: a DHCP server on the
far end of the NNI's wire (tests/e2e/voltha/agent.sh).

  uplink.py <interface> <state file>

Answers DHCPDISCOVER with DHCPOFFER and DHCPREQUEST with DHCPACK, with the
VLAN tags the request came with and its relay agent information (option 82)
echoed, as a server behind an L2 relay does. Every message it sees or sends
is counted in the state file (JSON) for check.sh.
"""
import json
import os
import socket
import struct
import sys

ETH_P_ALL = 0x0003
SOL_PACKET = 263
PACKET_AUXDATA = 8
TP_STATUS_VLAN_VALID = 1 << 4
TP_STATUS_VLAN_TPID_VALID = 1 << 6
SERVER_IP = bytes([10, 250, 0, 1])
MAGIC = b"\x63\x82\x53\x63"
NAMES = {1: "discover", 2: "offer", 3: "request", 5: "ack"}


def checksum(b):
    if len(b) % 2:
        b += b"\0"
    s = sum(struct.unpack(f"!{len(b) // 2}H", b))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return ~s & 0xFFFF


def receive(sock):
    data, anc, _, addr = sock.recvmsg(65535, socket.CMSG_SPACE(20))
    if addr[2] == socket.PACKET_OUTGOING:
        return None
    for level, kind, value in anc:
        if level == SOL_PACKET and kind == PACKET_AUXDATA and len(value) >= 20:
            status, _, _, _, _, tci, tpid = struct.unpack("IIIHHHH", value[:20])
            if status & TP_STATUS_VLAN_VALID:
                tpid = tpid if status & TP_STATUS_VLAN_TPID_VALID else 0x8100
                data = data[:12] + struct.pack("!HH", tpid, tci) + data[12:]
    return data


def options(raw):
    out, i = {}, 0
    while i < len(raw) and raw[i] != 255:
        if raw[i] == 0:
            i += 1
            continue
        out[raw[i]] = raw[i + 2:i + 2 + raw[i + 1]]
        i += 2 + raw[i + 1]
    return out


def answer(frame, leases):
    """The reply to a DHCP request frame, or None."""
    i = 12
    while frame[i:i + 2] in (b"\x81\x00", b"\x88\xa8", b"\x91\x00"):
        i += 4
    tags = frame[12:i]
    if frame[i:i + 2] != b"\x08\x00":
        return None, None
    ip = i + 2
    ihl = (frame[ip] & 0x0F) * 4
    if frame[ip + 9] != 17:
        return None, None
    udp = ip + ihl
    if struct.unpack("!H", frame[udp + 2:udp + 4])[0] != 67:
        return None, None
    bootp = frame[udp + 8:]
    if len(bootp) < 240 or bootp[0] != 1 or bootp[236:240] != MAGIC:
        return None, None
    opts = options(bootp[240:])
    kind = opts.get(53, b"\0")[0]
    if kind not in (1, 3):
        return NAMES.get(kind), None
    chaddr = bootp[28:34]
    yiaddr = leases.setdefault(chaddr, bytes([10, 250, 1, len(leases) + 1]))
    reply_opts = bytes([53, 1, 2 if kind == 1 else 5]) + bytes([54, 4]) + SERVER_IP
    reply_opts += bytes([51, 4]) + struct.pack("!I", 3600) + bytes([1, 4, 255, 255, 0, 0])
    if 82 in opts:
        reply_opts += bytes([82, len(opts[82])]) + opts[82]
    reply_opts += b"\xff"
    reply = bytearray(bootp[:240])
    reply[0] = 2
    reply[16:20] = yiaddr
    reply[20:24] = SERVER_IP
    reply = bytes(reply) + reply_opts
    reply += b"\0" * max(0, 300 - len(reply))
    udp_hdr = struct.pack("!HHHH", 67, 68, 8 + len(reply), 0)
    ip_hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(udp_hdr) + len(reply), 0, 0, 64, 17, 0, SERVER_IP,
                         b"\xff\xff\xff\xff")
    ip_hdr = ip_hdr[:10] + struct.pack("!H", checksum(ip_hdr)) + ip_hdr[12:]
    eth = chaddr + bytes([0x02, 0xFA, 0, 0, 0, 1]) + tags + b"\x08\x00"
    return NAMES[kind], eth + ip_hdr + udp_hdr + reply


def main():
    ifname, state_file = sys.argv[1], sys.argv[2]
    sock = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(ETH_P_ALL))
    sock.setsockopt(SOL_PACKET, PACKET_AUXDATA, 1)
    sock.bind((ifname, 0))
    state = {"received": {}, "sent": {}, "last_tags": ""}
    leases = {}
    while True:
        frame = receive(sock)
        if not frame:
            continue
        got, reply = answer(frame, leases)
        if not got:
            continue
        state["received"][got] = state["received"].get(got, 0) + 1
        i = 12
        while frame[i:i + 2] in (b"\x81\x00", b"\x88\xa8", b"\x91\x00"):
            i += 4
        state["last_tags"] = frame[12:i].hex()
        if reply:
            sock.send(reply)
            sent = {"discover": "offer", "request": "ack"}[got]
            state["sent"][sent] = state["sent"].get(sent, 0) + 1
        with open(state_file + ".tmp", "w") as f:
            json.dump(state, f)
        os.replace(state_file + ".tmp", state_file)


if __name__ == "__main__":
    main()
