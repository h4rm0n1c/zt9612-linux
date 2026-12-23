# Contributing

Contributions are welcome. Please read this page first, especially
"Hardware rules" and "What not to commit".

## 1. Useful work

| Priority | Item | Notes |
|---|---|---|
| High | Test on real hardware and post dmesg | Different hosts, kernels and USB controllers; failures are as useful as successes |
| High | Interoperability reports | Real APs, phones and laptops as peers, in both STA and AP mode, 2.4 and 5 GHz, WPA2/WPA3 |
| High | Intermittent WPA2 data stall | Seen occasionally in VM testing: associated and authorized, then no data and repeated re-association. Logs from a reproduction help most |
| Medium | Kernel coverage | The driver is tested on 6.12; CI builds other versions but nothing runs them |
| Medium | Real-hardware udev flow | `scripts/setup-mode-switch.sh` (udev rule + `zt9612-firstplug@.service`) has not been tested on a normal distribution yet |
| Low | Docs and scripts | Typos, dead links, compatibility notes |

If unsure where to start, open an issue describing your hardware and kernel.

## 2. Development setup

- Linux with `build-essential` and `linux-headers-$(uname -r)` (kernel 6.12+).
- For firmware installation: `python3`, `cabextract` (or `7z`) and `eject`.
- A ZT9612U adapter (`350b:f179` in disc mode, `350b:9612` in Wi-Fi mode; see
  `supported-device-IDs`).
- Build and usage: `README.md` and `INSTALL.md`. CI only proves the driver
  builds; behaviour must be checked on a real adapter. A VM with USB
  passthrough is a good way to keep a crashing build away from your host.

## 3. Code

### 3.1 Style

- Kernel coding style (`Documentation/process/coding-style.rst`): tabs, width 8.
- Lines up to 100 columns (`.checkpatch.conf`); do not split user-visible
  strings to fit.
- Before sending: `cd driver && make W=1 && make checkpatch`. Existing
  warnings do not block a merge, but new code must not add any.
- English comments and log strings; no emoji.

### 3.2 SPDX

Every file starts with a licence identifier:

```c
// SPDX-License-Identifier: GPL-2.0-only
```

The driver uses GPL-only symbols (`ieee80211_*`), so everything is
GPL-2.0-only. Headers use the `/* */` form; scripts put it after the shebang.

### 3.3 Kernel-side conventions

- Log with `dev_err` / `dev_warn` / `dev_info(&z->intf->dev, ...)`; routine
  per-scan or per-frame messages go to `dev_dbg`. No bare `printk`.
- Time with `jiffies` and `msecs_to_jiffies()`; no busy-waiting.
- Check `z->alive` before starting USB I/O; never start I/O after disconnect.
- Teardown waits must be bounded: `usb_poison_urb()` plus a 2 s limit, leaking
  the instance on timeout rather than risking a use-after-free. Never an
  unbounded `usb_kill_urb()`.
- Never call `usb_set_interface()` (single alt setting).
- One IPC message at a time: send, wait for its CFM, send the next.
- Keep the 5 s heartbeat (`0x05c2`) running once the firmware is up, or the
  watchdog resets the chip.
- When a behaviour comes from the vendor driver or the firmware, cite the
  vendor function (`FUN_1400xxxxx`) or firmware address in a comment.

### 3.4 File layout

The driver is a single file (`driver/zt9612.c`: firmware download, IPC,
mac80211). If it is ever split, the natural seams are transport, message
layer and mac80211; discuss it in an issue first.

## 4. Commits

### 4.1 DCO

Every commit needs a `Signed-off-by` line, meaning you agree to the
[Developer Certificate of Origin 1.1](https://developercertificate.org/):

```
Developer's Certificate of Origin 1.1

By making a contribution to this project, I certify that:

(a) The contribution was created in whole or in part by me and I have the right
    to submit it under the open source license indicated in the file; or

(b) The contribution is based upon previous work that, to the best of my
    knowledge, is covered under an appropriate open source license and I have
    the right under that license to submit that work with modifications,
    whether created in whole or in part by me, under the same open source
    license (unless I am permitted to submit under a different license), as
    indicated in the file; or

(c) The contribution was provided directly to me by some other person who
    certified (a), (b) or (c) and I have not modified it.

(d) I understand and agree that this project and the contribution are public
    and that a record of the contribution (including all personal information
    I submit with it, including my sign-off) is maintained indefinitely and may
    be redistributed consistent with this project or the open source license(s)
    involved.
```

`git commit -s` adds the line.

### 4.2 Commit messages

```
<area>: <what the change does>

Why: background, symptom, root cause.

How it was tested: hardware, kernel, commands and the key output. Say so
if it was not tested on hardware.

Signed-off-by: Your Name <you@example.com>
```

- Areas: `driver`, `scripts`, `docs`, `ci`, `build`.
- Imperative subject of 75 characters or less; body wrapped at 75.
- One logical change per commit, so the history stays bisectable.

### 4.3 Branches and pull requests

- Branch from the default branch (`fix/...`, `feat/...`).
- Describe what changed, why, and how it was verified; CI must pass.
- Driver behaviour changes need dmesg evidence. Mark untested changes as
  "not tested on hardware".

## 5. Hardware rules

These are not style points; ignoring them crashes the firmware or the host.

1. Never send the messages listed under "Hardware rules" in
   [AGENTS.md](AGENTS.md) (fatal firmware asserts, out-of-range station
   indices, eFuse writes, which are permanent).
2. Do not repeatedly `rmmod`/`insmod` a broken build on a machine you care
   about: it has hung whole hosts. Use a disposable machine or a VM with USB
   passthrough, and keep `blacklist zt9612` in place while developing so a
   bad build is not auto-loaded at boot.
3. Clear `dmesg` before an experiment and save it afterwards; logs on a hung
   host may not survive.
4. Prototype protocol changes in user space (or behind a `DEBUG=1` build)
   before they go into the default path.
5. Recovery: a fatal firmware assert or a stopped heartbeat makes the
   watchdog reset the chip to disc mode, ready for a new download. An adapter
   switched to Wi-Fi mode without firmware stays there until a driver loads
   it. If the chip is wedged beyond that, power-cycle the USB port (unplug,
   or a full power-off of the host).
6. TX experiments need a functional check: the peer must actually receive
   the frames (ping, DHCP, iperf), and test traffic must be bound to the
   Wi-Fi interface if the host has other links on the same subnet.

## 6. What not to commit

`.gitignore` catches most of it, but check anyway:

| Do not commit | Why |
|---|---|
| `*.bin`, `*.sys`, `*.inf`, `*.cab`, `*.exe` | Vendor firmware and Windows driver; not ours to distribute |
| USB captures (`*.pcap`), register or memory dumps, decompiler output | May contain vendor code or device-unique data |
| `MOK.priv`, `MOK.pem`, `MOK.der`, any `*.pem` or `*.priv` | Module signing keys |
| SSH keys, passwords, `known_hosts` | Credentials |
| Test host IPs, user names, real MAC addresses, SSIDs | Privacy and security |
| Build output (`*.ko`, `*.o`, `*.mod*`, `Module.symvers`, `modules.order`) | Generated, conflict-prone |

Before committing:

```bash
git status --ignored --short | head -40     # nothing sensitive tracked
git diff --cached --stat                    # the change is what you meant
```

## 7. AI-assisted contributions

AI tools are allowed under the kernel's rules
(`Documentation/process/coding-assistants.rst`):

- An AI cannot sign the DCO. `Signed-off-by` is a legal statement and only a
  human may add it; AI-generated commits must not carry an AI sign-off.
- You are responsible for the change: do not submit code you have not read,
  understood and tested.
- Say so: add a trailer at the end of the commit message, one line per tool:

  ```
  Assisted-by: LLM <tool name>
  ```

- The bar does not drop: checkpatch and hardware evidence still apply.

## 8. Licence and provenance

By contributing you license your contribution under GPL-2.0-only. Do not
submit code of unknown origin or under an incompatible licence.

This driver is an interoperability driver informed by USB captures and by
reverse engineering of the vendor Windows driver and the device firmware. It
is not a clean-room implementation; see the Provenance section of
`README.md`. It is a fork of the community driver
[Spkicn/zt9612-linux](https://github.com/Spkicn/zt9612-linux).

When you contribute reverse-engineering findings:

- describe the behaviour in your own words and code, citing the vendor
  function or firmware address it came from;
- never paste decompiler or disassembler output, vendor strings tables or
  vendor binaries into the repository;
- do not submit material obtained under NDA or from leaked or cracked
  sources (datasheets, SDKs, vendor driver source).
