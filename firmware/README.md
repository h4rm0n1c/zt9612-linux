# Firmware

This directory contains no firmware. `zt9612_fw.bin` is the vendor's
(ZTOP). Every adapter carries a copy on the CD-ROM it presents before the
mode switch (`350b:f179`, label "Wi-Fi6 Adapter"), and
[scripts/zt9612-fwcutter.py](../scripts/zt9612-fwcutter.py) installs it from
there. `.gitignore` excludes `*.bin`; do not commit firmware.

The driver requests both files from `/lib/firmware/` (no subdirectory):

```c
request_firmware(&fw, "zt9612_fw.bin", ...);
request_firmware(&st, "zt9612_settings.bin", ...);
```

## Installing

```bash
sudo ./scripts/setup-mode-switch.sh         # once: every plug-in refreshes the firmware, then switches
sudo ./scripts/install-firmware.sh          # or by hand, adapter still in disc mode
sudo ./scripts/install-firmware.sh auto_load.exe   # or from a copy of the disc / .exe / .cab / image
```

The cutter finds `auto_load.exe` on the disc, cuts out the first Microsoft
CAB, extracts `zt9612_fw.bin` and `rwnx_settings.ini` with `cabextract` (or
`7z`), checks the firmware container (`"ZT"`, pid `0x9612`, section table
bounds) and writes both files. Builds it knows:

| SHA-256 of `zt9612_fw.bin` | Source |
|---|---|
| `89387627d8f0d946bf01b40acd6f0fc7508c99dcf559b0ddf2909ca74d9f878d` | driver disc, 2026-01-06 build |
| `8562003c3558c7f608d5ff926d368d6de021c1ae12ac833978ea7c4e5a9ebe2d` | older build (219,076 bytes) listed by the original zt9612-linux project |

Other builds with a valid container are accepted with a notice
(`--strict` refuses them).

## Settings block

`zt9612_settings.bin` is the download protocol's settings block, written to
`0x210ce700`. The cutter builds it from `rwnx_settings.ini` as the vendor
driver does (FUN_14000d430 / FUN_14000e76c): 0xcf bytes, zeroed, the `.ini`
values at the vendor offsets, then an optional `ztop_custom.ini`
(`--custom`) on top.
