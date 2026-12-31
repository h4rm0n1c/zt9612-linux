# zt9612: Linux driver for the ZTOP ZT9612U (ACEV100) USB Wi-Fi 6 adapter

[![License: GPL-2.0-only](https://img.shields.io/badge/License-GPL--2.0--only-blue.svg)](LICENSE)

This is an out-of-tree mac80211 driver for the ZT9612U / ACEV100 USB adapter. The adapter first shows up as a CD-ROM (`350b:f179`). After the mode switch it is `350b:9612`, the Wi-Fi device this driver binds to. Version 0.4.2.

This page describes the current source, which has changes made after 0.4.2: see `[Unreleased]` in [CHANGELOG.md](CHANGELOG.md).

## Features

| Feature | Notes |
|---|---|
| Station (managed) | 2.4 GHz (14 channels) and 5 GHz (25 channels); WPA2-PSK and WPA3-SAE with management frame protection (802.11w) |
| Access point | Works with hostapd, including WPA3-SAE and WPA2/WPA3 transition mode. The firmware transmits beacons from the template, and the host releases buffered broadcast/multicast each beacon interval. Channel switching (`hostapd_cli chan_switch`) works, and clients follow. |
| Several interfaces | Up to two access points and one station on one adapter, all on the same channel. See [Several interfaces](#several-interfaces). |
| Monitor | Radiotap frequency, signal and rate. Control frames (ACK/RTS/CTS/BA) are included. Unicast frames can be injected at a chosen OFDM, HT or VHT rate, and report whether they were acknowledged. An active monitor also acknowledges frames sent to its own MAC, A-MPDUs included. |
| PHY | 802.11n/ac/ax, up to 80 MHz, 2x2 (HT40 SGI LDPC STBC, VHT80 MCS0-9, HE MCS0-11) |
| Crypto | CCMP-128 and CCMP-256 run in hardware. GCMP-128/256 keys are offered to the firmware, which this MAC refuses, so mac80211 handles GCMP in software. WEP, TKIP and BIP are software, and so is CCMP for protected management frames (the firmware has no BIP engine). |
| TX | The firmware picks the rates (`HAS_RATE_CONTROL`). A-MPDU with BA sessions. Packed asynchronous TX, up to 8 frames per USB transfer. |
| TX status | The firmware sends ACK reports (0x0211) for frames outside an A-MPDU. During aggregation the driver samples one frame per 100 ms, so `tx failed` is an estimate there. The current TX rate per station is reported (`iw station dump`). |
| Survey / ACS | `iw survey dump` and hostapd `channel=acs_survey` work from the firmware's channel reports (0x020c). |
| Other | HE BSS colour, connection-loss indication, CQM RSSI threshold events, per-chain RX signal |

Throughput was measured with two adapters passed through to KVM guests (5 GHz, 80 MHz, WPA2):

- TCP: about 35-47 Mbit/s
- UDP: 41-74 Mbit/s
- Air rates: VHT-MCS7..9 NSS2 (585-867 Mbit/s), 0% loss

The limit in that setup is the VM's emulated USB host controller, not the adapter. Bare-metal numbers are welcome.

Not supported: 160 MHz, mesh and client power saving (see [TROUBLESHOOTING.md](TROUBLESHOOTING.md)). There is no Bluetooth: the adapter's USB interface carries only Wi-Fi, and its firmware only coordinates with a Bluetooth radio elsewhere (coexistence).

## Hardware

| Item | Value |
|---|---|
| Vendor | ZTOP (Shandong Zhaotong Micro) |
| Module | ZT9612U V1.0 (FCC ID `2BOBE-ZT9612UV10`) |
| Chip | ACEV100, Wi-Fi 6 2T2R, RivieraWaves-derived MAC |
| Wi-Fi mode | `350b:9612`, bcdDevice `0x0200`, iProduct `802.11ax 2x2 WLAN Adapter` |
| Disc mode | `350b:f179` (USB CD-ROM, label "Wi-Fi6 Adapter") |
| Interface | One interface, class `FF/FF/FF`, five 512-byte bulk endpoints (EP4 IN, EP5-EP8 OUT) |
| Firmware | `zt9612_fw.bin` and `zt9612_settings.bin`, taken from the adapter's own disc |

Other ZTOP models (`350b:9101`, `350b:9611`, ...) are not supported. See [supported-device-IDs](supported-device-IDs).

## Firmware

This repository ships nothing made by the vendor. The driver adds small corrections of its own to the firmware as it loads it ([firmware/detector-fix.S](firmware/detector-fix.S), [firmware/reply-queue.S](firmware/reply-queue.S)); the file on disk is not changed, and `fw_fix=0` turns it off. The adapter carries its firmware on the CD-ROM it presents before the mode switch.

[scripts/zt9612-fwcutter.py](scripts/zt9612-fwcutter.py) gets the firmware from that disc:

1. It reads the disc and cuts the CAB archive out of `auto_load.exe`.
2. It extracts `zt9612_fw.bin` and `rwnx_settings.ini`.
3. It checks the firmware container.
4. It builds `zt9612_settings.bin` from the `.ini`, the same way the vendor driver does.

[scripts/setup-mode-switch.sh](scripts/setup-mode-switch.sh) installs a udev rule. The first time the adapter is plugged in, the rule runs the cutter and then switches the adapter to Wi-Fi mode. See [firmware/README.md](firmware/README.md).

## Quick start

[INSTALL.md](INSTALL.md) has the full steps, including Secure Boot and DKMS.

```bash
sudo apt install build-essential linux-headers-$(uname -r) cabextract eject
sudo ./scripts/setup-mode-switch.sh   # firmware from the disc + automatic mode switch
sudo ./install-driver.sh --enable-autoload   # build, sign if needed, install
# plug the adapter in: disc -> firmware copied -> Wi-Fi mode -> driver loads
sudo dmesg | grep zt9612              # MAC, "firmware loaded", "mac80211 registered"
```

## Several interfaces

To add a second interface, find the phy with `iw dev` and create it. The kernel gives it its own MAC address:

```bash
sudo iw phy phy0 interface add wlan1 type managed
```

Then run hostapd or wpa_supplicant on each interface as usual. The limits come from the hardware and firmware:

- At most two access points and one station.
- All of them share one channel. An access point next to a station must use the channel the station is connected on.
- Both access points must use the same beacon interval.
- If you set a MAC address yourself, it may differ from the adapter's only in bits 1 and 2 of the first byte (mask `06:00:00:00:00:00`).

## Module parameters

There are nine parameters. Their defaults give the normal behaviour. See [PARAMETERS.md](PARAMETERS.md).

| Parameter | Default | Purpose |
|---|---|---|
| `fw_bcn` | 1 | 1: the firmware transmits AP beacons from the template (the host sends a second AP's). 0: the host sends them from a timer; use one AP only. |
| `ack_rep` | 1 | Request firmware ACK reports for frames sent outside an A-MPDU |
| `survey` | 1 | Channel survey from the firmware reports (`iw survey dump`, ACS) |
| `hw_gcmp` | 1 | Offer GCMP-128/256 and CCMP-256 keys to the firmware before falling back to software |
| `rx_urbs` | 384 | Bulk-IN reads kept in flight (8 to 384, about 16 KB each) |
| `fw_fix` | 1 | Correct a calibration fault and the handling of block ACKs in the vendor firmware while loading it (known version only) |
| `cal_retry` | 2 | Times to repeat the radio calibration if it failed at start-up (about 7 s each) |
| `rx_retry` | 3 | Times to restart the adapter if its receiver comes up dead at start-up (about 22 s each; needs the mode switch again) |
| `msg_trace` | 0 | Log each firmware message sent (diagnostics; key bytes never logged) |

## Compatibility

- Needs kernel 6.12 or newer, for `linux/unaligned.h` (see `BUILD_EXCLUSIVE_KERNEL` in [dkms.conf](dkms.conf)).
- Compiled on 6.12, 6.14, 6.16 and 7.0. It has only been run on 6.12.
- Builds warning-free with `W=1`. `checkpatch.pl` reports no errors.

## Debug build

`make -C driver DEBUG=1` adds interfaces that hand raw bytes to the firmware:

- `/dev/zt9612-N` (one per adapter): raw "WLAN" frames and the `ZT_IOC_TXRAW` ioctl
- debugfs `tx_raw`, `vmsg`, `rx_filter_or`, `desc_dump` and `bcn_kick`

The default build leaves them out. Even in the debug build, the driver refuses messages that would write the chip's eFuse, which is permanent (see [PARAMETERS.md](PARAMETERS.md)). A malformed message is a fatal firmware assert, and it drops the adapter back to disc mode. The read-only counters (`txe_*`, `rx_v_drop_*`, `ackrep_cnt`, `ipc_hist`, ...) are always in `/sys/kernel/debug/ieee80211/phyN/zt9612/`, one directory per adapter.

## Documentation

| Document | Contents |
|---|---|
| [INSTALL.md](INSTALL.md) | Installation, Secure Boot / MOK, DKMS, checks |
| [PARAMETERS.md](PARAMETERS.md) | Module parameters, debugfs, debug build |
| [TESTING.md](TESTING.md) | How each release was tested, results, and what is not tested yet |
| [TROUBLESHOOTING.md](TROUBLESHOOTING.md) | Known issues, recovery from a hung adapter, bug reports |
| [FAQ.md](FAQ.md) | Common questions |
| [CHANGELOG.md](CHANGELOG.md) | Change history |

## How the device works

- All traffic uses bulk endpoints. Each transfer is framed as `"WLAN" + u16 hlen + u16 type + payload`.
  - Control messages go out on EP8 OUT.
  - Frames go out on EP5 OUT.
  - Everything from the device arrives on EP4 IN.
- Control messages are RivieraWaves `lmac_msg { u16 id; u16 dest; u16 src; u16 param_len; }`.
  - Each request waits for its confirm, which has id + 1.
  - In places, the vendor's message ids and layouts differ from upstream rwnx.
- Bring-up runs in this order:
  1. Firmware download: hello handshake, 488-byte blocks, XOR16 checksum, settings block at `0x210ce700`, then RUN.
  2. Initialisation: MM_RESET, VERSION, then START (about 6.5 s).
  3. From then on, a heartbeat (0x05c2) every 5 s keeps the firmware watchdog from resetting the adapter back to disc mode.
- Each frame carries a 28-byte TX descriptor: queue, station and VIF index, frame class, and the host id for ACK reports. The firmware chooses the rates.

## Provenance

This is an interoperability driver. It is based on USB captures and on reverse engineering of the vendor's Windows driver (`usbwifi_ndis650.sys`) and of the device firmware. Comments cite the vendor function addresses (`FUN_1400xxxxx`) and the firmware addresses each behaviour was taken from. It is not a clean-room implementation. No vendor source code, binaries or firmware are included.

It is a fork of the community driver [Spkicn/zt9612-linux](https://github.com/Spkicn/zt9612-linux) (GPL-2.0), which did the original firmware-download, IPC and station work. This fork added:

- AP and monitor modes
- the vendor message layer
- the TX engine
- the crypto paths
- the reporting paths (ACK reports, TX rate, survey)

This project is not affiliated with or endorsed by ZTOP. The vendor and model names are used only to identify the hardware. Licence: GPL-2.0-only, see [LICENSE](LICENSE).
