# AGENTS.md

Guidance for coding agents (and humans) working in this repository: an
out-of-tree mac80211 driver for the ZTOP ZT9612U USB Wi-Fi 6 adapter
(ACEV100 chip, USB `350b:9612`; `350b:f179` while it shows its driver disc).
`CLAUDE.md` points here; keep the two in step.

## House rules

- Docs, code comments and log strings are in English.
- No emoji anywhere (docs or code). Checked by `python ci/emoji_check.py` in CI.
  Use `> [!WARNING]` alerts or plain words for emphasis.
- No bare `~` in markdown: GitHub renders a single `~` as strikethrough. Write
  ranges with `–` and approximations as "about 15 Mbit/s"; put a literal `~`
  in backticks. Checked by `python ci/markdown_check.py`.
- Source line numbers drift: always `grep -n` instead of quoting old ones.
- Current status lives in `README.md` and the top of `CHANGELOG.md`
  (`[Unreleased]`). Older statements elsewhere may be stale.

## Build and check

The driver builds against kernel 6.12 or newer (`linux/unaligned.h`;
`BUILD_EXCLUSIVE_KERNEL` in `dkms.conf`). Kernels 6.17+ add `radio_idx` to
`config` and friends; a `LINUX_VERSION_CODE` wrapper handles both.

```bash
cd driver
make                  # zt9612.ko (override KVER / KSRC / JOBS)
make DEBUG=1          # also the firmware-poking debug interfaces (see below)
make W=1              # must stay warning-free
make checkpatch       # --no-tree --strict --max-line-length=100; no new warnings
make sign             # Secure Boot: MOK signing; make sign-install = sign + install

python ci/version_check.py    # after a version or README status change
python ci/check_comments.py   # unclosed block comments that swallow code
```

CI only builds and lints (`.github/workflows/`): the default and `DEBUG=1`
builds at `W=1` must be warning-free, checkpatch ERROR blocks, and every
shell script (found by its `#!` line) must be shellcheck warning-clean.
There are no runtime tests:
every behaviour change needs evidence from a real adapter (dmesg, `iw`,
ping/iperf), and the commit must say what was tested and where.

Firmware is never committed. `scripts/zt9612-fwcutter.py` installs
`zt9612_fw.bin` and `zt9612_settings.bin` from the adapter's own disc;
`scripts/setup-mode-switch.sh` installs the udev rule and the
`zt9612-firstplug@.service` unit that do this on first plug.

## Architecture

Everything is in `driver/zt9612.c`, top to bottom:

1. **Firmware download** (`zt_boot()`): hello, 488-byte blocks, XOR16 check
   block, the settings block at `0x210ce700`, RUN, boot notification.
2. **Transport and IPC**: frames are `"WLAN" + u16 hlen + u16 type + payload`.
   IPC host-to-device on EP8-OUT, device-to-host on EP4-IN; data TX on
   EP5-OUT. Messages use the vendor's packed layouts (`zt_v_*` helpers, each
   citing the vendor function it mirrors). The firmware's message ids are its
   own, not the upstream rwnx numbering.
3. **mac80211**: STA, AP and monitor interfaces; software scan; firmware rate
   control (`HAS_RATE_CONTROL`); hardware CCMP/CCMP-256; firmware-generated
   beacons (a second AP's are host-sent, see `zt_v_tick_work()`); ACK reports (0x0211); per-station TX rate (0x0601); connection
   loss (0x0201); channel survey (0x020c).

Data flow: `.tx`/`.wake_tx_queue` only queue; `zt_tx_work()` (process
context) builds the 28-byte descriptor (`zt_tx_build()`) and packs MPDUs into
bulk transfers. RX: bulk URBs, `zt_rx_inject()` into mac80211. A 5 s heartbeat
(`0x05c2`) keeps the firmware watchdog from resetting the chip.

Teardown (`zt_disconnect()`): set `z->alive = false` first so no new USB I/O
starts, then `usb_poison_urb()` with a bounded wait; on timeout the instance is
leaked on purpose rather than risking a use-after-free. New teardown code must
follow the same pattern; never wait unbounded in `usb_kill_urb()`.

## Hardware rules (things that crash the firmware or the host)

1. One IPC message at a time: send, wait for its CFM, then send the next.
2. Never call `usb_set_interface()` (single alt setting; the device misbehaves).
3. Messages that are fatal firmware asserts or worse, so never send them:
   - `FORCE_IDLE` 0x0300 (the firmware jumps to its parameter);
   - `CFG_RSSI` / `SET_PS_OPTIONS` on a non-STA vif;
   - any sta_idx from 10 to 254;
   - `KEY_ADD` with key index > 3, key length > 32, or cipher 4 (SMS4);
   - `BCN_CHANGE` longer than 512 bytes;
   - RX filter bit 5 (accept error frames);
   - anything that writes eFuse (`WR_*_EFUSE`), which is permanent.
4. `RRM_CFG_RATE_INFO` 0x0500: only the one-station form (type 0) is allowed,
   and only for injection. AP mode still beaconed after it on both bands. An
   earlier debug session left an AP not beaconing; which form did it is unknown.
5. At most two AP VIFs: a third is a fatal assert. Do not advertise power save:
   after `SET_PS_MODE` 0x0030 the firmware does not wake for beacons.
6. Recovery: a fatal assert or a stopped heartbeat makes the watchdog reset the
   chip back to disc mode, ready for a fresh firmware download. An adapter
   switched to Wi-Fi mode without firmware stays there; loading the driver
   recovers it.
7. Test on a disposable machine or a VM with USB passthrough. Repeated
   `rmmod`/`insmod` of a broken build has hung whole hosts. Save `dmesg`
   after each experiment.
8. TX experiments need a functional check (the peer receives the frames),
   not just fast URB completion. Bind test traffic to the Wi-Fi interface
   when the test host has other links on the same subnet.

## Parameters

Load-time parameters, each an escape hatch back to an already-exercised
behaviour: `fw_bcn`, `ack_rep`, `survey`, `hw_gcmp`, `fw_fix`, `cal_retry`; and `rx_urbs`, the RX
read depth for memory-constrained systems; and `msg_trace`, a diagnostic
log of the firmware messages sent (see `PARAMETERS.md`).
New behaviour goes in as the default only after it has been tested on
hardware; add a parameter only if there is a real reason to switch it off.
When parameters change, update `PARAMETERS.md`, `zt9612.conf` and the
`CHANGELOG.md` `[Unreleased]` section in the same commit.

## Commits

- Prefix by area: `driver`, `scripts`, `docs`, `ci`, `build`. Imperative
  subject of 75 characters or less, body wrapped at 75, one logical change per
  commit (keep it bisectable).
- Say what was tested: hardware, kernel, commands and results, or "not tested
  on hardware".
- Sign off (`git commit -s`, DCO; see `CONTRIBUTING.md`). Mark AI help with an
  `Assisted-by:` trailer. An AI must never add a `Signed-off-by`.
- Never commit vendor firmware, vendor drivers, captures, memory dumps,
  decompiler output, signing keys or credentials, or personal data such as
  real MAC addresses, SSIDs, IP addresses or host names.

## Provenance

This is an interoperability driver informed by USB captures and by reverse
engineering of the vendor Windows driver and the device firmware. It is not
a clean-room implementation. Describe new work the same way: cite the vendor
function or firmware address a behaviour came from, and write the code
yourself; never paste decompiler output.
