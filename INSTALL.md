# Installation

This is the installation part of [README.md](README.md). The steps are: firmware, mode switch, building and installing the driver, Secure Boot signing, and checks.

## 1. Dependencies

```bash
sudo apt install build-essential linux-headers-$(uname -r) python3 cabextract eject usb-modeswitch
```

`7z` (p7zip) can be used instead of `cabextract`. Install `dkms` as well if you want a DKMS install.

## 2. Firmware and mode switch

This repository ships no vendor files. The adapter enumerates first as a CD-ROM (`350b:f179`), and its firmware is on that disc. Run this one-time setup:

```bash
sudo ./scripts/setup-mode-switch.sh
```

The script installs `zt9612-fwcutter`, a systemd unit and a udev rule. Each time the adapter shows up in disc mode, the rule does three things:

1. It copies `zt9612_fw.bin` from the disc to `/lib/firmware/`.
2. It builds `zt9612_settings.bin` from the disc's `rwnx_settings.ini`.
3. It ejects the disc. The adapter then re-enumerates as `350b:9612`.

You can also install the firmware by hand, from the plugged-in adapter or from a copy of the disc:

```bash
sudo ./scripts/install-firmware.sh                 # adapter still in disc mode
sudo ./scripts/install-firmware.sh /dev/sr0        # a specific CD device
sudo ./scripts/install-firmware.sh auto_load.exe   # a copy of the disc's .exe (or its .cab, or an image)
python3 scripts/zt9612-fwcutter.py --dry-run SRC   # extract and check only
```

To switch the adapter to Wi-Fi mode once by hand:

```bash
sudo eject /dev/sr0     # or: sudo usb_modeswitch -K -W -v 350b -p f179
```

After the switch, the chip's ROM accepts a firmware download for only a few seconds. Load the driver straight away, or let it load automatically (see step 3).

## 3. Driver

```bash
sudo ./install-driver.sh                     # build, sign if needed, install, load once
sudo ./install-driver.sh --enable-autoload   # the same, and load automatically when plugged in
sudo ./install-driver.sh --dkms              # install through DKMS (rebuilt on kernel updates)
```

By default, `install-driver.sh` writes `/etc/modprobe.d/zt9612-blacklist.conf` (`blacklist zt9612`). The blacklist only stops automatic loading; a manual `sudo modprobe zt9612` still works. Because the ROM window after the mode switch is short, `--enable-autoload` is the practical choice. It removes the file.

If someone added `install zt9612 /bin/true` to a modprobe file, `modprobe zt9612` silently does nothing. Use `sudo modprobe --ignore-install zt9612`.

With DKMS directly:

```bash
sudo dkms install .
dkms status
sudo dkms remove zt9612/0.4.1 --all
```

To build by hand:

```bash
cd driver
make                  # zt9612.ko
make DEBUG=1          # with the debug interfaces (see PARAMETERS.md)
make sign             # Secure Boot: sign with the MOK key
sudo make install     # /lib/modules/$(uname -r)/extra/, depmod
sudo modprobe zt9612
```

`make help` lists the targets. You can override `KVER`, `KSRC` (or `KERNEL_SRC`) and `JOBS`.

## 4. Secure Boot

With Secure Boot on, the kernel rejects unsigned modules. Either turn Secure Boot off, or create and enrol a MOK once:

```bash
cd driver
openssl req -new -x509 -newkey rsa:2048 -keyout MOK.priv -outform DER -out MOK.der \
    -nodes -days 36500 -subj "/CN=zt9612 module signing/"
openssl x509 -inform DER -in MOK.der -out MOK.pem
sudo mokutil --import MOK.der     # set a one-time password
sudo reboot                       # choose "Enroll MOK" and enter the password
make sign
```

`install-driver.sh` offers these steps when it finds Secure Boot on and no key. `MOK.*` is in `.gitignore`; never commit it.

dkms 3.0.11 does not sign a compressed `.ko.zst`, even with `mok_signing_key` set, and `modprobe` then fails with `Key was rejected by service`. Sign the module in place:

```bash
KVER=$(uname -r); KO=/lib/modules/$KVER/updates/dkms/zt9612.ko.zst
sudo zstd -d -f $KO -o /tmp/zt9612.ko
sudo /lib/modules/$KVER/build/scripts/sign-file sha256 MOK.priv MOK.pem /tmp/zt9612.ko
sudo zstd -f -q /tmp/zt9612.ko -o $KO
sudo depmod -a && sudo modprobe zt9612
```

## 5. Checks

```bash
sudo dmesg | grep zt9612
```

A normal probe takes about 7 s, most of it MM_START waiting for the RF calibration. It logs three lines:

```
zt9612 1-9:1.0: MAC = xx:xx:xx:xx:xx:xx
zt9612 1-9:1.0: firmware loaded
zt9612 1-9:1.0: mac80211 registered
```

The per-step bring-up messages are at debug level:

```bash
echo 'module zt9612 +p' | sudo tee /sys/kernel/debug/dynamic_debug/control
```

Then check the interface. Its name usually comes from the MAC (`wlx...`), not `wlan0`.

```bash
IFACE=$(ls /sys/class/net | grep -E '^(wlx|wlan)' | head -1)
ethtool -i "$IFACE" | head -1                 # driver: zt9612
iw phy | grep -A3 'Supported interface modes'
sudo iw dev "$IFACE" scan | grep -c '^BSS'
```
