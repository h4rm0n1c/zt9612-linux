#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
zt9612-fwcutter: install the ZT9612U firmware from the adapter's own driver disc.

The adapter first enumerates as a USB CD-ROM (350b:f179). That disc carries
auto_load.exe, which embeds Microsoft CAB archives; the first one holds
zt9612_fw.bin and rwnx_settings.ini. This tool reads the disc (or an image,
the .exe, or a .cab), cuts the CAB out, extracts both files with cabextract
(or 7z), checks the firmware container, builds zt9612_settings.bin from the
.ini exactly as the vendor Windows driver does, and installs both.

Nothing is redistributed: each user's firmware comes from their own adapter.
Run it while the adapter is still in CD mode, i.e. before the mode switch.

Settings block (vendor FUN_14000d430 / FUN_14000e76c): 0xcf bytes, zeroed,
rwnx_settings.ini then ztop_custom.ini (optional) applied on top, written by
the driver to 0x210ce700. Integers are decimal or 0x-hex with optional sign;
a value that does not parse is ignored. '#' and ';' start comment lines.
"""
import argparse
import glob
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile

FW_NAME = "zt9612_fw.bin"
INI_NAME = "rwnx_settings.ini"
SETTINGS_NAME = "zt9612_settings.bin"
SETTINGS_LEN = 0xCF

# builds seen so far (sha256 -> where they came from)
KNOWN_FW = {
    "89387627d8f0d946bf01b40acd6f0fc7508c99dcf559b0ddf2909ca74d9f878d":
        "driver disc, 2026-01-06 build ca63db4",
    "8562003c3558c7f608d5ff926d368d6de021c1ae12ac833978ea7c4e5a9ebe2d":
        "older build listed by the zt9612-linux project",
}

RATES = ["1M", "2M", "5M", "11M", "6M", "9M", "12M", "18M", "24M", "36M",
         "48M", "54M"] + ["MCS%d" % i for i in range(12)]

MAX_SCAN = 256 << 20


def die(msg):
    print("zt9612-fwcutter: " + msg, file=sys.stderr)
    sys.exit(1)


def log(msg):
    print("zt9612-fwcutter: " + msg)


# ---------------------------------------------------------------- input

DISC_IDS = {("350b", "f179")}	# USB vendor:product in CD mode (SCSI vendor reads "S9612USB")


def usb_ids(path):
    """Walk up from a sysfs device to the first USB device; return (idVendor, idProduct)."""
    p = os.path.realpath(path)
    while p not in ("/", "/sys"):
        try:
            with open(p + "/idVendor") as f:
                v = f.read().strip().lower()
            with open(p + "/idProduct") as f:
                return v, f.read().strip().lower()
        except OSError:
            p = os.path.dirname(p)
    return None


def find_discs():
    """CD devices that belong to a ZT9612U in CD mode."""
    return ["/dev/" + os.path.basename(blk) for blk in sorted(glob.glob("/sys/block/sr*"))
            if usb_ids(blk + "/device") in DISC_IDS]


def read_source(path):
    with open(path, "rb") as f:
        data = f.read(MAX_SCAN)
    if not data:
        die("%s: empty (is there a disc? the adapter may already be in Wi-Fi mode)" % path)
    return data


def cabinets(data):
    """Yield (offset, bytes) for each plausible CAB inside data."""
    if data[:4] == b"MSCF":
        yield 0, data
        return
    i = data.find(b"MSCF\0\0\0\0")
    while i >= 0:
        if i + 36 <= len(data):
            size = struct.unpack_from("<I", data, i + 8)[0]
            major, minor = data[i + 25], data[i + 24]
            if 36 <= size <= len(data) - i and major == 1 and minor == 3:
                yield i, data[i:i + size]
        i = data.find(b"MSCF\0\0\0\0", i + 4)


def cab_extract(cab_path, outdir):
    if shutil.which("cabextract"):
        cmd = ["cabextract", "-q", "-d", outdir, "-F", FW_NAME, "-F", INI_NAME, cab_path]
    elif shutil.which("7z"):
        cmd = ["7z", "e", "-y", "-o" + outdir, cab_path, FW_NAME, INI_NAME]
    else:
        die("needs cabextract (or 7z) to unpack the vendor CAB (LZX)")
    subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)


def extract(data, tmp):
    for off, cab in cabinets(data):
        cp = os.path.join(tmp, "c%x.cab" % off)
        with open(cp, "wb") as f:
            f.write(cab)
        d = os.path.join(tmp, "x%x" % off)
        os.mkdir(d)
        cab_extract(cp, d)
        fw = os.path.join(d, FW_NAME)
        if os.path.isfile(fw):
            ini = os.path.join(d, INI_NAME)
            return fw, (ini if os.path.isfile(ini) else None), off
    return None, None, None


# ---------------------------------------------------------------- checks

def check_fw(blob, strict):
    # "ZT", u16, u32 pid 0x9612, u8 nsec, nsec x {u8 type, u16, u32, u32 load, u32 len, u32 off}
    ok = len(blob) >= 9 and blob[:2] == b"ZT" and struct.unpack_from("<I", blob, 4)[0] == 0x9612
    nsec = blob[8] if ok else 0
    ok = ok and 1 <= nsec <= 16 and len(blob) >= 9 + 19 * nsec
    for i in range(nsec if ok else 0):
        load, ln, off = struct.unpack_from("<III", blob, 9 + 19 * i + 7)
        ok = ok and ln > 0 and off + ln <= len(blob)
    if not ok:
        die("%s is not a ZT9612 firmware container" % FW_NAME)
    h = hashlib.sha256(blob).hexdigest()
    if h in KNOWN_FW:
        log("firmware %s… (%s)" % (h[:16], KNOWN_FW[h]))
    elif strict:
        die("unknown firmware build %s (rerun without --strict to accept it)" % h)
    else:
        log("firmware %s… is a build not seen before; container looks valid, using it" % h[:16])
    return h


# ---------------------------------------------------------------- settings

def parse_ini(text):
    """Vendor zt_ini_file_parse: sections of key=int; unparsable values dropped."""
    secs, cur = {}, None
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line[0] in "#;":
            continue
        if line[0] == "[":
            end = line.find("]")
            if end < 0:
                continue
            cur = secs.setdefault(line[1:end].strip(), {})
            continue
        if cur is None or "=" not in line:
            continue
        k, v = line.split("=", 1)
        k, v = k.strip(), v.strip()
        if not k:
            continue
        n = parse_int(v)
        if n is not None:
            cur[k] = n
    return secs


def parse_int(s):
    """FUN_14000fa84: [+-][0x]digits, nothing else."""
    sign, base = 1, 10
    if s[:1] in "+-":
        sign = -1 if s[0] == "-" else 1
        s = s[1:]
    if s[:2] in ("0x", "0X"):
        s, base = s[2:], 16
    digits = "0123456789abcdefABCDEF" if base == 16 else "0123456789"
    if not s or any(c not in digits for c in s):
        return None
    return sign * int(s, base)


def apply_ini(b, secs):
    """FUN_14000e76c."""
    def get(sec, key):
        return secs.get(sec, {}).get(key)

    if "platform" in secs:
        v = get("platform", "gpio_led_mode")
        if v is not None:
            if 0 <= v < 3:
                b[0] = v
            else:
                log("warning: gpio_led_mode must be 0, 1 or 2; ignored")
        v = get("platform", "cldo_vout_norm_mode")
        if v is not None:
            if 0 <= v < 9 and v != 4:
                b[1] = v
            else:
                log("warning: cldo_vout_norm_mode must be 0-8 except 4; ignored")
        v = get("platform", "cldo_vout_high_mode")
        if v is not None:
            if 0 <= v < 9:
                b[2] = v
            else:
                log("warning: cldo_vout_high_mode must be 0-8; ignored")
    if "business_wifi" in secs and get("business_wifi", "test_wifi") is not None:
        b[0xCD] = get("business_wifi", "test_wifi") & 0xFF
    if "business_bt" in secs and get("business_bt", "test_bt") is not None:
        b[0xCE] = get("business_bt", "test_bt") & 0xFF
    if "xtal_offset" in secs:
        b[3] = 1
        for i in range(13):
            v = get("xtal_offset", "xtal_offset_%d" % i)
            if v is not None:
                b[4 + i] = v & 0xFF
    if "xtal_temp_threshold" in secs:
        for i in range(12):
            v = get("xtal_temp_threshold", "xtal_temp_%d" % i)
            if v is not None:
                struct.pack_into("<H", b, 0x11 + 2 * i, v & 0xFFFF)
    for sec, flag, fmt in (("dbb_code_2g", 0x29, "rate_%s_2g_dbb_code"),
                           ("dbb_code_5g", 0x42, "rate_%s_5g_dbb_code"),
                           ("txlpf_code_2g", 0x5B, "rate_%s_2g_txlpf_code"),
                           ("txlpf_code_5g", 0x74, "rate_%s_5g_txlpf_code"),
                           ("txlpf_code_low_temp_2g", 0x8D, "rate_%s_2g_lt_txlpf_code"),
                           ("txlpf_code_low_temp_5g", 0xA6, "rate_%s_5g_lt_txlpf_code")):
        if sec in secs:
            b[flag] = 1
            for i, r in enumerate(RATES):
                v = get(sec, fmt % r)
                if v is not None:
                    b[flag + 1 + i] = v & 0xFF
    if "dbb_offset" in secs:
        b[0xBF] = 1
        for i in range(13):
            v = get("dbb_offset", "dbb_offset_%d" % i)
            if v is not None:
                b[0xC0 + i] = v & 0xFF


def build_settings(ini_paths):
    b = bytearray(SETTINGS_LEN)
    for p in ini_paths:
        with open(p, "rb") as f:
            apply_ini(b, parse_ini(f.read().decode("latin-1")))
    return bytes(b)


# ---------------------------------------------------------------- install

def install(outdir, name, blob):
    dst = os.path.join(outdir, name)
    try:
        with open(dst, "rb") as f:
            if f.read() == blob:
                log("%s already up to date" % dst)
                return
    except OSError:
        pass
    fd, tmp = tempfile.mkstemp(dir=outdir, prefix="." + name)
    with os.fdopen(fd, "wb") as f:
        f.write(blob)
    os.chmod(tmp, 0o644)
    os.replace(tmp, dst)
    log("installed %s (%d bytes)" % (dst, len(blob)))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[1].strip())
    ap.add_argument("source", nargs="?",
                    help="CD device, disc image, auto_load.exe or .cab (default: find the adapter's disc)")
    ap.add_argument("-o", "--outdir", default="/lib/firmware", help="install directory (default %(default)s)")
    ap.add_argument("--custom", help="ztop_custom.ini to apply after rwnx_settings.ini")
    ap.add_argument("--strict", action="store_true", help="refuse firmware builds not in the known list")
    ap.add_argument("-n", "--dry-run", action="store_true", help="extract and check, install nothing")
    ap.add_argument("--check", metavar="FW_BIN", help="only validate an installed %s and report its build" % FW_NAME)
    a = ap.parse_args()

    if a.check:
        with open(a.check, "rb") as f:
            check_fw(f.read(), a.strict)
        return 0

    src = a.source
    if not src:
        found = find_discs()
        if not found:
            die("no ZTOP disc found; plug the adapter in (CD mode, 350b:f179) or give a path")
        src = found[0]
    log("reading %s" % src)
    data = read_source(src)

    with tempfile.TemporaryDirectory(prefix="zt9612-fwcutter.") as tmp:
        fw, ini, off = extract(data, tmp)
        if not fw:
            die("no CAB containing %s found in %s" % (FW_NAME, src))
        log("found %s in the CAB at offset %#x" % (FW_NAME, off))
        with open(fw, "rb") as f:
            blob = f.read()
        check_fw(blob, a.strict)
        inis = ([ini] if ini else []) + ([a.custom] if a.custom else [])
        if not ini:
            log("warning: no %s in the CAB; settings left at the vendor defaults (all zero)" % INI_NAME)
        settings = build_settings(inis)
        if a.dry_run:
            log("dry run: firmware %d bytes, settings %d bytes; nothing installed" % (len(blob), len(settings)))
            return
        os.makedirs(a.outdir, exist_ok=True)
        install(a.outdir, FW_NAME, blob)
        install(a.outdir, SETTINGS_NAME, settings)


if __name__ == "__main__":
    main()
