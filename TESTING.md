# Testing

This page describes how 0.4.0 was tested, and what was not tested. Every number here comes from a test log.

## Test setup

- **Hardware:** two ZT9612U adapters on one Linux host (kernel 6.12), USB 2.0 hub ports.
- **Isolation:** each adapter is passed through to its own QEMU virtual machine. Each VM runs the host's 6.12 kernel and a minimal busybox userland (hostapd, wpa_supplicant, iw). The driver is never loaded into the host kernel.
- **Cold start on every run:** each run stops both VMs. Without the driver's heartbeat, the firmware watchdog resets each adapter back to CD mode within 5 s. The next boot then does the whole start-up from scratch: mode switch, firmware download, firmware boot and radio calibration. No run reuses state from the one before.
- **Pass criteria for one run:**
  - the AP reports the station as authorized 20 s after the station starts;
  - 120 pings at 0.25 s intervals (30 s);
  - the driver's RX counters show no URB errors and no failed resubmits;
  - no `WARN` lines in either VM's kernel log (the log kept per run holds the driver's lines and any `WARN`).

## Results

### Adapter to adapter

One adapter runs hostapd as the AP, the other wpa_supplicant as the station.

| Build | Band and security | Cold boots | Clean | Notes |
|---|---|---|---|---|
| 0.4.0 release | 5 GHz, WPA2-CCMP | 10 | 10 | 0% ping loss on every run |
| 0.4.0 release | 2.4 GHz, WPA2-CCMP | 10 | 10 | 0% ping loss on every run |
| 384 RX reads (pre-release) | 5 GHz, WPA2-CCMP | 15 | 15 | 0% ping loss on every run |
| pre-release, side by side | 2.4 GHz, WPA2-CCMP | 20 / 20 / 20 | 18 / 17 / 18 | Failures traced to receiver overload, see below |
| pre-release | 5 GHz, HE (802.11ax) 80 MHz, CCMP-256 | spot checks | pass | HE-MCS7, 2 spatial streams. hostapd automatic channel selection (ACS) also passes |

### Against Apple AirPort base stations

An AirPort base station is an independent implementation on the other end of the link, so these runs check that the driver works with something that isn't itself.

| Test | Peer | Runs | Result |
|---|---|---|---|
| Our station, open network | AirPort Extreme (A1408), 5 GHz (5785 MHz) | 20 | 20 joined, no stall |
| Our station, WPA2 | AirPort Extreme (A1408), 5 GHz (5785 MHz) | 20 | 20 joined. Ping loss 0% in 13 runs, at most 11% |
| Our AP, WPA2, 2.4 GHz | AirPort Extreme (A1354) as a Wi-Fi client | 20 | 20 joined, 4-way handshake about 1 s after association. Ping loss 0-3% |

### Other checks

- **Monitor mode and injection:** 20 injected probe requests drew 138 probe responses addressed to the adapter. A second adapter in monitor mode captured injected frames, including the firmware's retransmissions.
- **Teardown paths:** with traffic running, link down and up, interface stop and start, and module unload, followed by a check of both VMs' kernel logs for warnings.
- **Firmware extraction:** `scripts/zt9612-fwcutter.py` was run on the adapter's own CD and the extracted firmware loaded. The udev and systemd autoload parts were not tested, because the busybox guest has no udev or systemd.

## The adjacent-adapter failures

With both adapters a few centimetres apart, 2 to 3 of every 20 cold boots at 2.4 GHz failed their first association. The cause was investigated rather than retried away:

- **Received signal:** RX descriptors showed each adapter hearing the other at about 0 dBm. That saturates the receiver, and turning TX power down to 0 dBm made no difference.
- **What failed:** each failure starts at the first association. In one mode the association response is late, so hostapd runs the 4-way handshake twice with different nonces, which fails with `invalid MIC`. In the other, EAPOL arrives before association has completed. Once a link came up, it stayed up.
- **Ruled out:** USB RX flow control, through firmware counters showing the firmware never stopped receiving for lack of host buffers. Also ruled out, the firmware's boot calibration: over 20 cold boots, about 800 bytes of calibration results and 68 radio registers were dumped from each adapter after boot, and the failing boots were no different from the good ones (temperature, fallback values, failure flags).
- **No failures at normal distances:** the AirPort runs above had no such failures.

Keep test adapters at least 1-2 m apart, or use a USB extension cable. See [TROUBLESHOOTING.md](TROUBLESHOOTING.md).

## Build and static checks (CI)

The GitHub Actions workflows in `.github/workflows/` run:

- a build on Ubuntu 24.04, both the default and the `DEBUG=1` variants, with `W=1` and no warnings allowed;
- informational builds on kernels 6.12 to 6.16, plus one on Ubuntu 22.04 that is expected to fail (below the 6.12 minimum);
- `checkpatch.pl`, `shellcheck` on every script, and documentation checks (versions agree, links resolve, USB IDs agree).

## Not tested

- Installing on a physical machine with DKMS, or under Secure Boot. All runtime testing so far was in VMs.
- Kernels other than 6.12 at run time. The other kernels are build-only.
- Hosts other than x86-64, including Raspberry Pi and other ARM boards.
- USB 3 ports, suspend and resume, and runs longer than a few minutes.
- WPA3 (SAE), WPA2-Enterprise, and phones or laptops as peers.

Reports of any of these are welcome, see [CONTRIBUTING.md](CONTRIBUTING.md).
