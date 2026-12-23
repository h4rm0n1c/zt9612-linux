#!/usr/bin/env python3
"""USB ID consistency check: the driver's `usb_device_id` table must match the docs.

Run in CI by `.github/workflows/docs.yml`.

Why: the driver's table (`zt_id_table` + `MODULE_DEVICE_TABLE`) decides
whether the kernel binds the device, while `supported-device-IDs` and the
README tell users whether their adapter is supported. If the two drift, the
docs promise support the kernel does not give, or the other way round, and
both are hard to diagnose in the field. Other out-of-tree drivers (e.g.
aircrack-ng/rtl8812au) run similar checks in CI.

Checks:
  1. `driver/zt9612.c` has a parseable VID/PID and at least one
     `USB_DEVICE(...)`;
  2. no duplicate vid:pid in the table (usually a copied-wrong ID);
  3. `MODULE_DEVICE_TABLE(usb, ...)` is present (without it `modinfo` has
     no alias and udev does not bind automatically);
  4. every ID, as lower-case `vvvv:pppp`, appears in `supported-device-IDs`
     and `README.md`.

Usage:
    python ci/device_id_check.py           # exit 1 on problems
    python ci/device_id_check.py -v        # print the parsed IDs
    python ci/device_id_check.py --root DIR

Read-only. Exit status: 0 = consistent; 1 = drift or a missing file.
"""
from __future__ import annotations

import argparse
import os
import re
import sys

DRIVER = os.path.join("driver", "zt9612.c")
DOC_IDS = "supported-device-IDs"
DOC_README = "README.md"

DEFINE_RE = re.compile(r"^\s*#define\s+([A-Za-z_][A-Za-z0-9_]*)\s+(0[xX][0-9a-fA-F]+)\s*$", re.M)
USB_DEVICE_RE = re.compile(r"USB_DEVICE(?:_AND_INTERFACE_INFO)?\s*\(\s*([^,]+?)\s*,\s*([^,)]+?)\s*[,)]")
MODULE_TABLE_RE = re.compile(r"MODULE_DEVICE_TABLE\s*\(\s*usb\s*,")


def find_root(start: str) -> str:
    if os.path.isfile(os.path.join(start, "dkms.conf")) or os.path.isdir(os.path.join(start, "driver")):
        return start
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def resolve(token: str, macros: dict[str, int]) -> int | None:
    token = token.strip()
    if token in macros:
        return macros[token]
    if re.fullmatch(r"0[xX][0-9a-fA-F]+", token):
        return int(token, 16)
    return None


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser(description="USB ID consistency check")
    parser.add_argument("-v", "--verbose", action="store_true", help="print the parsed IDs")
    parser.add_argument("--root", default=os.getcwd(), help="repository root (default: current directory)")
    args = parser.parse_args()

    root = find_root(args.root)
    problems: list[str] = []

    driver_path = os.path.join(root, DRIVER)
    if not os.path.isfile(driver_path):
        print(f"[ID] {DRIVER} not found, nothing to check", file=sys.stderr)
        return 1
    with open(driver_path, encoding="utf-8", errors="replace") as fh:
        src = fh.read()

    macros: dict[str, int] = {}
    for match in DEFINE_RE.finditer(src):
        macros[match.group(1)] = int(match.group(2), 16)

    ids: list[tuple[int, int]] = []
    for match in USB_DEVICE_RE.finditer(src):
        vid = resolve(match.group(1), macros)
        pid = resolve(match.group(2), macros)
        if vid is None or pid is None:
            problems.append(f"[ID] {DRIVER}: cannot parse USB_DEVICE({match.group(1).strip()}, {match.group(2).strip()})")
            continue
        ids.append((vid, pid))

    if not ids:
        problems.append(f"[ID] {DRIVER}: no USB_DEVICE entry found")

    if len(set(ids)) != len(ids):
        problems.append(f"[ID] {DRIVER}: duplicate USB_DEVICE entries ({len(ids)} entries, {len(set(ids))} unique)")

    if not MODULE_TABLE_RE.search(src):
        problems.append(f"[ID] {DRIVER}: no MODULE_DEVICE_TABLE(usb, ...): modinfo has no alias, udev will not bind automatically")

    wanted = {f"{vid:04x}:{pid:04x}" for vid, pid in ids}
    for doc in (DOC_IDS, DOC_README):
        path = os.path.join(root, doc)
        if not os.path.isfile(path):
            problems.append(f"[ID] {doc} not found")
            continue
        with open(path, encoding="utf-8", errors="replace") as fh:
            text = fh.read().lower()
        for one in sorted(wanted):
            if one not in text:
                problems.append(f"[ID] {doc} does not mention {one} (it is in the driver ID table; docs and table have drifted)")

    if args.verbose:
        print(f"driver ID table ({len(ids)} entries): " + ", ".join(f"{v:04x}:{p:04x}" for v, p in ids))

    if problems:
        print(f"{len(problems)} USB ID problem(s).", file=sys.stderr)
        for item in problems:
            print(f"  {item}", file=sys.stderr)
        return 1

    print(f"OK: USB ID table matches {DOC_IDS} / {DOC_README} ({', '.join(sorted(wanted))})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
