#!/usr/bin/env python3
"""Bring up one ONU through libpai_c with ctypes.

  PAI_DRIVER_PATH=<dir with libpai_drv_vpai.so> python3 pai_bringup.py

The library is found via PAI_C_LIBRARY or the linker search path. The
structures below mirror pai/drv/pai_drv.h and pai/pai.h (LP64).

SPDX-License-Identifier: Apache-2.0
"""
import ctypes
import ctypes.util
import os
import sys

SUCCESS, TIMEOUT = 0, -17
OBJECT_TYPE_PON_PORT, OBJECT_TYPE_ONU = 2, 3
PON_PORT_ATTR_INDEX, PON_PORT_ATTR_TECH, PON_PORT_ATTR_ADMIN_STATE = 0, 1, 2
PON_TECH_XGSPON = 2
ONU_ATTR_SERIAL_NUMBER, ONU_ATTR_ONU_ID, ONU_ATTR_ADMIN_STATE, ONU_ATTR_STATE = 1, 2, 4, 5
NOTIFICATION_ONU_DISCOVERED, NOTIFICATION_ONU_STATE_CHANGE = 0, 1
ONU_STATE_O5 = 5


class Value(ctypes.Union):
    _fields_ = [("booldata", ctypes.c_bool), ("u16", ctypes.c_uint16), ("u32", ctypes.c_uint32),
                ("u64", ctypes.c_uint64), ("sn", ctypes.c_uint8 * 8), ("chardata", ctypes.c_char * 64)]


class Attribute(ctypes.Structure):
    _fields_ = [("id", ctypes.c_uint32), ("value", Value)]


class Notification(ctypes.Structure):
    _fields_ = [("type", ctypes.c_uint32), ("pon_port", ctypes.c_uint64), ("object", ctypes.c_uint64),
                ("data", ctypes.c_uint8 * 64)]


class Kv(ctypes.Structure):
    _fields_ = [("key", ctypes.c_char_p), ("value", ctypes.c_char_p)]


assert ctypes.sizeof(Attribute) == 72 and ctypes.sizeof(Notification) == 88

lib = ctypes.CDLL(os.environ.get("PAI_C_LIBRARY") or ctypes.util.find_library("pai_c") or "libpai_c.so")
lib.pai_last_error.restype = ctypes.c_char_p
lib.pai_olt.restype = ctypes.c_uint64
lib.pai_olt.argtypes = [ctypes.c_void_p]
lib.pai_open.argtypes = [ctypes.c_char_p, ctypes.c_uint32, ctypes.POINTER(Kv), ctypes.POINTER(ctypes.c_void_p)]
lib.pai_close.argtypes = [ctypes.c_void_p]
lib.pai_create.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint64, ctypes.c_uint32,
                           ctypes.POINTER(Attribute), ctypes.POINTER(ctypes.c_uint64)]
lib.pai_get.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint32, ctypes.POINTER(Attribute)]
lib.pai_next_event.argtypes = [ctypes.c_void_p, ctypes.c_int32, ctypes.POINTER(Notification),
                               ctypes.POINTER(ctypes.c_uint8), ctypes.POINTER(ctypes.c_uint32)]


def check(rc):
    if rc != SUCCESS:
        sys.exit(f"pai: {rc}: {lib.pai_last_error().decode()}")


def attrs(*pairs):
    out = (Attribute * len(pairs))()
    for a, (attr_id, field, value) in zip(out, pairs):
        a.id = attr_id
        setattr(a.value, field, value)
    return out


def next_event(h, wanted, timeout_ms=10000):
    ev, buf, length = Notification(), (ctypes.c_uint8 * 64)(), ctypes.c_uint32()
    for _ in range(timeout_ms // 100):
        length.value = len(buf)
        rc = lib.pai_next_event(h, 100, ctypes.byref(ev), buf, ctypes.byref(length))
        if rc == TIMEOUT:
            continue
        check(rc)
        if ev.type == wanted:
            return ev
    sys.exit("pai: timed out waiting for an event")


def main():
    config = [("transport", "loopback"), ("loopback.onus", "1"), ("loopback.sn_interval_ms", "50")]
    kv = (Kv * len(config))(*[Kv(k.encode(), v.encode()) for k, v in config])
    h = ctypes.c_void_p()
    check(lib.pai_open(b"vpai", len(config), kv, ctypes.byref(h)))
    try:
        pon = ctypes.c_uint64()
        a = attrs((PON_PORT_ATTR_INDEX, "u32", 0), (PON_PORT_ATTR_TECH, "u32", PON_TECH_XGSPON),
                  (PON_PORT_ATTR_ADMIN_STATE, "booldata", True))
        check(lib.pai_create(h, OBJECT_TYPE_PON_PORT, lib.pai_olt(h), len(a), a, ctypes.byref(pon)))

        ev = next_event(h, NOTIFICATION_ONU_DISCOVERED)
        sn = bytes(ev.data[:8])
        print(f"discovered {sn[:4].decode()}{sn[4:].hex().upper()}")

        onu = ctypes.c_uint64()
        a = attrs((ONU_ATTR_SERIAL_NUMBER, "sn", (ctypes.c_uint8 * 8)(*sn)), (ONU_ATTR_ONU_ID, "u16", 1),
                  (ONU_ATTR_ADMIN_STATE, "booldata", True))
        check(lib.pai_create(h, OBJECT_TYPE_ONU, pon.value, len(a), a, ctypes.byref(onu)))
        while True:
            ev = next_event(h, NOTIFICATION_ONU_STATE_CHANGE)
            to = int.from_bytes(bytes(ev.data[4:8]), "little")
            if ev.object == onu.value and to == ONU_STATE_O5:
                break

        a = attrs((ONU_ATTR_STATE, "u32", 0))
        check(lib.pai_get(h, onu.value, 1, a))
        print(f"onu {onu.value:#x} state O{a[0].value.u32}")
    finally:
        lib.pai_close(h)


if __name__ == "__main__":
    main()
