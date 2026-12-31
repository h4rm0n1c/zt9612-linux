# Testing

This page describes how 0.4.0, 0.4.1, 0.4.2 and 0.5.0 were tested, and what was not tested. Every number here comes from a test log.

## Test setup

- **Hardware:** two ZT9612U adapters on one Linux host (kernel 6.12), USB 2.0 hub ports.
- **Isolation:** each adapter is passed through to its own QEMU virtual machine. Each VM runs the host's 6.12 kernel and a minimal busybox userland (hostapd, wpa_supplicant, iw). The driver is not loaded into the host kernel, except for the bridge test of 0.5.0.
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

### Crash fix (0.4.2)

Frames injected as fast as possible to an address that does not exist, each adapter in its own VM:

| Build | Time | Result |
|---|---|---|
| 0.4.1 | 15 s | Kernel crash at `skb_dequeue+0x50` |
| 0.4.1 with `ack_rep=0` | 35 s | No crash |
| 0.4.2 | 35 s | No crash |

After it, one run each of WPA2 on 2.4 GHz, WPA2 on 5 GHz and WPA3-SAE on 5 GHz between the two adapters: 60 of 60 pings each. The cold-boot series below were not repeated for 0.4.2.

### Changes in 0.5.0

Two adapters, each in its own VM on kernel 6.12. These are single runs unless a count is given, not a cold-boot series.

| Test | Result |
|---|---|
| Two WPA2 APs on one adapter (5 GHz, 80 MHz), one client joining each in turn | 20 of 20 pings on each join |
| Each adapter AP and station at once, connected to each other | 40 of 40 pings on both links at the same time |
| Second AP's beacon | About 1.2 ms after the first AP's |
| Second AP with a hidden SSID | Client joined |
| First AP stopped with a client on the second | 40 of 40 pings |
| Scan while connected (WPA3, 5 GHz) | 80 of 80 pings, 48 networks found |
| AP channel switch: 2.4 GHz channel 6 to 1, and 5 GHz 80 to 40 MHz | Client followed, no ping lost |
| TX power set to 5, 12 and 20 dBm | Reported as set |
| Client gone, 40 pings sent to it | 40 counted as `tx failed` (0 with `ack_rep=0`) |
| TCP with ACK sampling on and off, alternating | No consistent difference: 30-46 Mbit/s with it, 44-45 without |
| Injection at OFDM, HT20/40 and VHT20/80 rates, up to two streams, received by the other adapter | Every frame heard at the requested rate, also with the rate changing on every frame |
| Injection flood to an absent address, 20 s | No crash or kernel warning |

#### Block ACK requests

Injected from an active or ordinary monitor interface, after an agreement was set up. Before the change none of 420 requests between the two adapters was answered.

| Peer | Requests | Answered |
|---|---|---|
| 802.11n access point, 2.4 GHz | 78 | 78 |
| 802.11n access point, 5 GHz, 40 MHz | 29 | 29 |
| 802.11ac access point, 5 GHz, 80 MHz | 29 | 29 |
| Second adapter, one of four frames left out | 48 | 48, all with the right bitmap |
| Address that does not exist | 30 | 0; each sent three times |

As a station on the same access points: 9 joins, 1800 frames sent in A-MPDUs after each, no failed frame.

One adapter as the radio of an emulated access point (active monitor, WPA2, 2.4 GHz), driver in the host kernel, the other as its client: 122 scans in 30 s with two 1400-byte ping streams running, all finished, 2942 of 3000 pings answered. Not tested: requests that mac80211 sends itself.

#### Start-up calibration

Each start calibrated six times in a row, two adapters. "Bad start": one in which the firmware's baseband reset left the receive path dead in more than one reading.

| Firmware | Adapter | Calibrations | Failed |
|---|---|---|---|
| Unchanged | B | 30 | 3 |
| Corrected by the driver, good starts | A and B | 84 | 1 |
| Corrected by the driver, bad start (3105 readings repeated) | B | 6 | 0 |
| Corrected by the driver, bad start (1828 readings repeated) | A | 6 | 5 |

The six failures are all the RC search. In a bad start a reading can also be thousands of times too weak instead of zero, which that version did not notice. The RC search now uses the median of nine measurements. With that:

| Start | Calibrations | RC search failed | With wrong LO leakage values |
|---|---|---|---|
| Good | 162 | 0 | 0 |
| Bad (3 starts, both adapters) | 18 | 0 | 18 |

In every calibration of a bad start, 1 to 8 of the 40 LO leakage values were still wrong, and results of other steps too. Repeating the calibration does not help, because a start stays good or bad. In such a start the driver now calibrates again with at least six resets for each reading, after waits of varying length, and accepts a reading close to the strongest. All results, compared with the range seen in good starts of the same adapter:

| Bad starts | Calibration | Calibrations | Values out of range, each |
|---|---|---|---|
| 2 (adapter B) | normal | 2 | 16 and 17 |
| 2 (adapter B) | six readings, fixed time between resets | 2 | 15 and 21 |
| 2 (adapter B) | six readings, varying time | 8 | 0 to 2 |
| 4 (adapter B) | normal | 4 | 9 to 33 |
| 4 (adapter B) | the same, and for the transmit gain step the detector it uses | 18 | 0 to 3 |

The repeated calibration takes about 17 s, only in a bad start. About 1 start in 10 was bad. In good starts it gave the same results as the normal one. In 3 of the 8 calibrations in the third row one 5 GHz transmit gain setting ended on its lowest step; in the 18 of the last row none did. The driver uses the version of the last row. The one before it went through 3 real bad starts as a finished driver. The varying wait has not met a bad start on adapter A.

Beacons heard from an access point did not differ clearly between failed and good calibrations. After a forced careful calibration, links on 2.4 and 5 GHz passed 40 of 40 pings in each direction.

#### Dead receiver

Channel changes in a loop (channels 1, 11, 6, 36), two adapters, every start a new firmware load. "Deaf": both chains deliver zero samples only. "Affected start": one with deaf changes or resets by the driver.

| Driver | Adapter | Starts | Affected | Channel changes | Deaf |
|---|---|---|---|---|---|
| Without the receiver check | A | 18 | 1 | about 16400 | 1 |
| Without the receiver check | B | 18 | 4 | about 14800 | 555 |
| With it | A | 12 | 1 | 15628 | 1 |
| With it | B | 12 | 2 | 15048 | 0 |

In an affected start of adapter B, 16 to 20% of the changes left it deaf without the check. With it the driver made 704 resets in two such starts. Six times the receiver was dead just after the check, or died within 100 ms; in every start beacons arrived at the end. What brings a dead receiver back, 15 tries each: waiting 1 s 0, setting the same channel 0, a reset pulse 12, idle and back 12, another channel and back 11. The one dead receiver of adapter A ignored 40 pulses and came back with the next channel change, so the driver now also uses idle and back.

Whether a start is affected is settled when the firmware is loaded: on one affected start, 3 radio restarts and 6 more with a new clock lock all stayed affected. 100 loads of each adapter, 100 switch-ons each, with the two adapters swapped between two USB ports half way:

| Adapter | Port 1 | Port 2 | Affected loads |
|---|---|---|---|
| A | 0 of 40 | 1 of 60 | 1 of 100 |
| B | 5 of 60 | 3 of 40 | 8 of 100 |

None of 1108 clock, power and always-on registers differed between affected and good loads. On a link, two affected starts lost 22 to 100% of pings in one direction or more (one of them with the resets: up to 55%); good starts lost none. The driver therefore restarts the adapter when 40 switch-ons at start-up show one failure. With two failures simulated, both adapters came back after two restarts and registered.

114 starts with that driver: it found 7 affected loads (6 on adapter B, 1 on A) and restarted the adapter each time, once twice in a row. None of the starts it accepted after a restart had a dead receiver in 200 further switch-ons. Two other starts of adapter A needed four resets each in those 200. Afterwards links on 2.4 and 5 GHz passed 40 of 40 pings in each direction.

Client power saving was tried and removed: with the radio really asleep, the first connection after a firmware load was lost every time (see [TROUBLESHOOTING.md](TROUBLESHOOTING.md)).

### WPA3 (0.4.1)

Same setup and pass criteria. In addition, each run checks that the AP lists the station with MFP, and that the driver's drop counters for undecryptable and unexpectedly unencrypted frames stay at 0 on both adapters. Then hostapd is stopped, and the station must report the AP's deauthentication (not a locally generated disconnect).

| Build | Network | Cold boots | Clean | Notes |
|---|---|---|---|---|
| pre-release | 5 GHz, WPA3-SAE, PMF required | 10 | 9 | 0% ping loss. One first-association failure, see below |
| pre-release | 2.4 GHz, WPA3-SAE, PMF required | 10 | 10 | 0% ping loss |
| pre-release | 5 GHz, WPA2/WPA3 transition, SAE station | 5 | 5 | Station joined with SAE and PMF |
| pre-release | 5 GHz, WPA2/WPA3 transition, WPA2-PSK station | 5 | 5 | Station joined with WPA2 and no PMF. Deauthentication check: see below |
| 0.4.1 release candidate | 5 GHz and 2.4 GHz, WPA3-SAE | 5 + 5 | 10 | At most 1% ping loss, drop counters 0 |
| 0.4.1 release | 5 GHz, WPA3-SAE | 3 | 2 | One first-association failure, see below |
| 0.4.1 release | 5 GHz, WPA2/WPA3 transition, WPA2-PSK station | 2 | 2 | |
| firmware CCMP for management frames (not shipped) | 5 GHz and 2.4 GHz, WPA3-SAE | 5 + 5 | 9 | One run lost the link after joining, the adjacent-adapter pattern below |

All three failures were first-association failures of the kind described below, before any keys exist:

- the station never acknowledged the AP's SAE authentication replies; wpa_supplicant retried 10 s later and joined at once, but after the 20 s window;
- the station missed the AP's association responses 12 times in a row, and joined cleanly after 51 s;
- the same start as the first, followed by 16 beacon losses on the station while the AP was unaffected.

Once a link was up and the pings ran, no run lost frames to PMF. At 5 GHz, 3 of 23 WPA3 cold boots failed this way, against none of 25 WPA2 boots in 0.4.0 testing. At 2.4 GHz it was the reverse: 20 of 20 WPA3 boots were clean, against 2 to 3 failures per 20 with WPA2. The samples are small, and the adapters were side by side throughout.

In the transition network, the WPA2-only station did not act on the AP's deauthentication when hostapd stopped. It noticed the AP was gone only by beacon loss, about 10 s later. The cause is in mac80211, not the driver:

- hostapd says goodbye with one broadcast deauthentication. In a network with PMF enabled, the AP signs it with BIP, so it carries an MMIE.
- The station receives it: a second adapter in monitor mode saw it on the air, and the driver passed it to mac80211.
- mac80211 drops a broadcast management frame with an MMIE when the station holds no key for it (`ieee80211_rx_h_decrypt`). A WPA2-only station never has one.
- IEEE 802.11-2012 clause 11.5.16 says a station without PMF "shall ignore the protection on received group addressed robust management frames", that is, it should process the frame.
- On a plain WPA2 network, where the deauthentication carries no MMIE, the station disconnects at once with reason 3.

Every mac80211 driver shows this, not only this one.

#### CQM

`iw dev wlan0 cqm rssi` was checked by hand on a station. A threshold above the current signal gives a "went below threshold" event. A threshold below the current signal gives no event, because the firmware reports crossings only and starts each threshold from "above".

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

- a build on Ubuntu 24.04 (kernel 7.0 at the last run), both the default and the `DEBUG=1` variants, with `W=1` and no warnings allowed;
- informational builds on kernels 6.12 to 6.16, plus one on Ubuntu 22.04 that is expected to fail (below the 6.12 minimum);
- `checkpatch.pl`, `shellcheck` on every script, and documentation checks (versions agree, links resolve, USB IDs agree).

## Not tested

- Installing on a physical machine with DKMS, or under Secure Boot. All runtime testing so far was in VMs.
- Kernels other than 6.12 at run time. The other kernels are build-only.
- Hosts other than x86-64, including Raspberry Pi and other ARM boards.
- USB 3 ports, suspend and resume, and runs longer than a few minutes.
- Two APs with a client on each at the same time, and two APs plus a station together.
- WPA2-Enterprise, and phones or laptops as peers. WPA3 was tested only between two of these adapters.

Reports of any of these are welcome, see [CONTRIBUTING.md](CONTRIBUTING.md).
