---
name: Bug report
about: Load failures, dmesg errors, adapter misbehaving
title: ''
labels: bug
assignees: ''
---

<!--
Please fill in as much as you can. Almost every Wi-Fi driver problem shows
up in dmesg and lsusb; without them we have to ask back and forth.

The quickest way to gather sections 1-4 is
  sudo ./scripts/collect-debug-info.sh
and attaching the file it writes. Its output contains your host name, MAC
addresses, SSIDs and possibly IP addresses: review and mask them first.
-->

## 1. Hardware and system

- Adapter model / label on the case:
- Output of `lsusb | grep -i 350b`:
- `uname -a`:
- Distribution and version:
- Secure Boot state (`mokutil --sb-state`):

## 2. Installation

- [ ] `install-driver.sh`
- [ ] `install-driver.sh --dkms`
- [ ] `make` + `make install` by hand
- [ ] Other (describe)

Is the firmware installed? Paste the checksums:

```bash
sha256sum /lib/firmware/zt9612_fw.bin /lib/firmware/zt9612_settings.bin
# zt9612_fw.bin should match a build listed in firmware/README.md;
# zt9612_settings.bin is 207 bytes
```

## 3. Driver state

```bash
modinfo zt9612 | head -20
lsmod | grep zt9612
grep . /sys/module/zt9612/parameters/*
cat /proc/sys/kernel/tainted      # non-zero is normal once an out-of-tree module is loaded
```

## 4. dmesg (relevant part)

```bash
sudo dmesg -C
sudo modprobe zt9612      # or sudo insmod ...
sudo dmesg | tail -60
```

```
(paste dmesg here)
```

## 5. What happens

- What you expected:
- What happened:
- Reproducible (every time / sometimes / once):
- Final state of the adapter: `f179` (disc) / `9612` (Wi-Fi) / gone

## 6. Already tried

- [ ] Unplugged the adapter for 10 seconds and plugged it back in
- [ ] Rebooted
- [ ] Switched the mode again (`sudo eject /dev/srN`)
- [ ] Another USB port / another cable
- [ ] Turned Secure Boot off or enrolled the MOK

## 7. Other

- Does the adapter work on Windows:
- Did it start after a particular version or change:
- Anything else:
