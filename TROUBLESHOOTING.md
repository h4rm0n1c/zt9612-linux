# Troubleshooting

## Known issues

- **A hung adapter needs a power cycle.** These messages mean the chip has hung:
  - `-110`, `can't set config #1` or `Entity not found`
  - repeated `hello ack timeout` or `firmware boot failed: -110`

  The ROM's firmware download window only reopens when USB VBUS is cut. A warm reboot, unbind/bind, `USBDEVFS_RESET` or `usb_modeswitch -R` does not cut it. Replug the adapter, or power the machine off (S5). Remotely:

  ```bash
  sudo rtcwake -m no -s 180 && sudo systemctl poweroff
  ```

- **The adapter falls back to disc mode (`350b:f179`).** The firmware watchdog resets the chip when no heartbeat (0x05c2) arrives for more than 5 s. The driver sends one every 5 s. Without the driver loaded, or with a user-space tool driving the debug interface, nothing keeps the firmware alive.
- **A fatal firmware assert also returns the adapter to disc mode.** The driver refuses the requests it knows are fatal:
  - SMS4 keys
  - key index > 3, key length > 32, or station index > 9
  - CFG_RSSI on a non-station interface
  - ACCEPT_ERROR_FRAMES (FIF_FCSFAIL / FIF_PLCPFAIL)

  The debug-build interfaces can still trigger an assert.
- **Repeated `rmmod` / `insmod` can leak an instance.** When the device does not complete its in-flight bulk-IN reads, unload waits 2 s and then leaks the URBs rather than risk a use-after-free (`rx urbs not reaped in 2 s`). Replug the adapter before loading again.
- **The firmware must be loaded right after the mode switch.** The ROM accepts it for a few seconds only. Use the udev setup (`scripts/setup-mode-switch.sh`) together with `install-driver.sh --enable-autoload`.
- **The `iw link` TX bitrate is the firmware's current rate** (0x0601 report, once a second), not a per-frame value.
- **Two adapters a few centimetres apart overload each other's receivers.** Each hears the other at about 0 dBm, even with TX power at 0 dBm. In a 20-boot 2.4 GHz WPA2 loop with both dongles side by side, 2 to 3 boots fail the first association: the association response is late, so hostapd runs the 4-way handshake twice with different ANonces (`invalid MIC in msg 2/4`), or EAPOL arrives before association completes. Once a link is up, it stays clean. A fingerprint of the firmware's boot calibration (temperature, fallback values, failure flags) showed nothing different on the failing boots. Keep test adapters at least 1-2 m apart or use a USB extension cable. The same driver at a normal distance from an AirPort Extreme passed 40/40 and 20/20.
- **Not supported:** Bluetooth, 160 MHz, mesh. WPA2-Enterprise has not been tested.

## Reporting a problem

Attach the output of:

```bash
sudo ./scripts/collect-debug-info.sh       # writes zt9612-debug-<time>.txt
```

The script only reads. Review the output before posting, because `dmesg`, `ip` and `iw` output can contain MAC addresses, SSIDs and host names. For the most detail, enable the debug messages before reproducing the problem:

```bash
echo 'module zt9612 +p' | sudo tee /sys/kernel/debug/dynamic_debug/control
```

| What you see | Meaning | Next step |
|---|---|---|
| `request_firmware failed: -2` | The firmware is not installed | `sudo ./scripts/install-firmware.sh` with the adapter in disc mode |
| No `350b:` device in `lsusb` | Not plugged in, or stuck | Replug |
| Only `350b:f179` | Still in disc mode | `sudo eject /dev/srN`, or run `setup-mode-switch.sh` |
| `hello ack timeout`, `-110` | The ROM download window was missed, or the chip hung | Power cycle (see above) |
| `WARNING:`, `BUG:`, `Oops` | A kernel-side problem | Report it with 20 lines of context and the steps to reproduce |
