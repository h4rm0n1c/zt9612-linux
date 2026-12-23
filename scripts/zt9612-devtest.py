#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""ZT9612U IPC round-trip self-test over /dev/zt9612-N.

Needs a driver built with `make DEBUG=1` (only that build creates
/dev/zt9612-N, one per adapter), loaded (sudo modprobe zt9612). Python standard library only,
no pyusb.

Usage:
    sudo python3 scripts/zt9612-devtest.py              # two round-trip tests
    sudo python3 scripts/zt9612-devtest.py --seconds 20 # then keep probing (is the heartbeat running?)
"""
import argparse
import os
import select
import struct
import sys
import time

import glob

# Host-to-device MM messages used by the driver (common ones only)
MM_REQ = {
    0x0000: "MM_RESET_REQ",
    0x0002: "MM_START_REQ",
    0x0004: "MM_VERSION_REQ",
    0x0006: "MM_ADD_IF_REQ",
    0x0010: "MM_SET_CHANNEL_REQ",
    0x0020: "MM_SET_SLOTTIME_REQ",
    0x0022: "MM_SET_IDLE_REQ",
}
# Device-to-host confirmations
MM_CFM = {mid + 1: name.replace("_REQ", "_CFM") for mid, name in MM_REQ.items()}
MM_CFM[0x0101] = "vendor(0x0101) MAC"
MM_CFM[0x0200] = "boot notify"


def name(mid):
    return MM_REQ.get(mid) or MM_CFM.get(mid) or "?"


def frame(mid, params=b"", dest=0, src=100, typ=0x0100):
    """Build one WLAN frame: magic + hlen + type + lmac_msg."""
    msg = struct.pack("<HHHH", mid, dest, src, len(params)) + params
    return b"WLAN" + struct.pack("<HH", len(msg), typ) + msg


def read_frame(fd, timeout):
    r, _, _ = select.select([fd], [], [], timeout)
    if not r:
        return None
    return os.read(fd, 2048)


def roundtrip(fd, mid, params, want, timeout=3.0):
    """Send one message, wait for its CFM; return (ok, description)."""
    os.write(fd, frame(mid, params))
    end = time.time() + timeout
    while time.time() < end:
        f = read_frame(fd, 0.5)
        if not f or len(f) < 16 or f[:4] != b"WLAN":
            continue
        rmid = struct.unpack_from("<H", f, 8)[0]
        plen = struct.unpack_from("<H", f, 14)[0]
        payload = f[16:16 + plen]
        if rmid == want:
            return True, "-> %s (%#06x)\n   <- %s (%#06x) len=%d %s" % (
                name(mid), mid, name(rmid), rmid, plen, payload[:24].hex())
        # print other messages (events such as 0x0300) as they pass, to help debugging
        print("   ... also received %#06x len=%d" % (rmid, plen))
    return False, "-> %s (%#06x)\n   <- no response (timeout %.1fs)" % (name(mid), mid, timeout)


def main():
    ap = argparse.ArgumentParser(description="/dev/zt9612-N IPC round-trip self-test")
    ap.add_argument("--dev", help="debug device (default: the only /dev/zt9612-*)")
    ap.add_argument("--seconds", type=int, default=0,
                    help="after the round trips, probe every 5 s for this many seconds (heartbeat / stability check)")
    args = ap.parse_args()

    if args.dev:
        DEV = args.dev
    else:
        devs = sorted(glob.glob("/dev/zt9612-*"))
        if len(devs) > 1:
            print("several adapters (%s): pick one with --dev" % " ".join(devs))
            return 1
        DEV = devs[0] if devs else "/dev/zt9612-0"
    if not os.path.exists(DEV):
        print("%s not found: is a make DEBUG=1 driver loaded? (sudo modprobe zt9612; sudo dmesg | tail -30)" % DEV)
        return 1

    fd = os.open(DEV, os.O_RDWR)
    print("opened %s" % DEV)

    tests = [
        (0x0004, b"", 0x0005, "firmware version"),
        (0x0100, b"\x00", 0x0101, "vendor: read MAC"),
    ]
    ok = 0
    for mid, params, want, label in tests:
        print("\n[%s]" % label)
        good, detail = roundtrip(fd, mid, params, want)
        print("   " + detail)
        ok += 1 if good else 0

    print("\nround trips OK: %d/%d" % (ok, len(tests)))

    if args.seconds > 0:
        print("\nprobing for %d s (one MM_VERSION_REQ every 5 s; a reply means the watchdog has not reset the firmware) ..." % args.seconds)
        end = time.time() + args.seconds
        n = alive = 0
        while time.time() < end:
            time.sleep(5)
            n += 1
            good, _ = roundtrip(fd, 0x0004, b"", 0x0005, timeout=2.0)
            alive += 1 if good else 0
            print("   [%2d] %s" % (n, "OK" if good else "no response (problem)"))
        print("stability: %d/%d probes answered" % (alive, n))

    os.close(fd)
    return 0 if ok == len(tests) else 1


if __name__ == "__main__":
    sys.exit(main())
