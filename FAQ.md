# FAQ

**Which adapters are supported?**
Only the ZT9612U / ACEV100 in Wi-Fi mode, `350b:9612`. Other ZTOP models (`350b:9101`, `350b:9611`) are not supported. See [supported-device-IDs](supported-device-IDs).

**I only see a CD-ROM (`350b:f179`).**
That is the adapter's default mode, and the disc holds the vendor's Windows driver and the firmware. Run `sudo ./scripts/setup-mode-switch.sh` once. After that, plugging the adapter in copies the firmware and switches it to Wi-Fi mode. To switch by hand, run `sudo eject /dev/srN`.

**Why is there no firmware in the repository?**
The firmware is the vendor's. Every adapter carries its own copy on the disc, and `scripts/zt9612-fwcutter.py` extracts it from there. See [firmware/README.md](firmware/README.md).

**Does AP mode work?**
Yes, with hostapd, on 2.4 GHz and 5 GHz, up to 80 MHz with HE. The firmware transmits the beacons. `channel=acs_survey` works.

**Does monitor mode / injection work?**
Monitor mode captures data, management and control frames with radiotap frequency, signal and rate. Injected frames go out through the normal TX path. Error frames (bad FCS/PLCP) cannot be captured: enabling them is a fatal firmware assert.

**Which ciphers are in hardware?**
CCMP-128 and CCMP-256. GCMP is offered to the firmware, which this MAC refuses, so mac80211 does it in software. That costs CPU but works. WEP, TKIP and BIP are software.

**How fast is it?**
In KVM guests with the adapters passed through, it ran at about 35-47 Mbit/s TCP and 41-74 Mbit/s UDP, at VHT-MCS7..9 NSS2 air rates. The emulated USB controller is the limit there. Bare-metal reports are welcome.

**`Key was rejected by service` on load.**
Secure Boot is on and the module is unsigned. See the Secure Boot section of [INSTALL.md](INSTALL.md).

**The interface is not called `wlan0`.**
systemd names it from the MAC (`wlx` + 12 hex digits).

**Which kernels are supported?**
6.12 and newer (`linux/unaligned.h`). The `radio_idx` argument that 6.17 added to `config` is handled by a wrapper.

**Is this a clean-room driver?**
No. It is an interoperability driver, informed by reverse engineering of the vendor's Windows driver and of the device firmware. It contains no vendor code or firmware. It is forked from the community driver [Spkicn/zt9612-linux](https://github.com/Spkicn/zt9612-linux). See "Provenance" in [README.md](README.md).

**Will it go upstream?**
Not as it is. Mainline needs firmware that `linux-firmware` can redistribute, and a maintainer.
