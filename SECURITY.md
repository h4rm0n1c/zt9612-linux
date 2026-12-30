# Security Policy

## Threat model

The driver runs in the kernel and treats the USB device as semi-trusted
input: the device supplies its descriptors, messages and response lengths,
and the driver has to check them rather than assume they are sane.

- **A device under an attacker's control** is treated as untrusted, for
  example an adapter with tampered or broken firmware plugged in. This is a
  local threat that needs physical access, not a remote one.
- **No effect on normal operation**: normal firmware does not reach these
  checks, and hardening must not change any normal code path.
- The driver's behaviour comes from captures and tests on real adapters;
  anything the device supplies is bounded by its worst case.

## Supported versions

The project is at the experimental `0.x` stage. Only the latest code on the
main branch is maintained.

## Reporting a vulnerability

Do not open a public issue. Use GitHub's private reporting:

> repository page -> **Security** tab -> **Report a vulnerability**

Or open an issue that only says "I have a security issue, please give me a
private contact", without details.

Please include the affected version or commit, the steps to reproduce, the
impact (privilege escalation / crash / information leak) and a suggested
fix if you have one. Reporters are credited in `CHANGELOG.md` and the
release notes unless they want to stay anonymous.

## Known issues that are not security issues

These are documented and are not vulnerabilities; use a normal issue:

| Symptom | Notes |
|---|---|
| `dmesg` shows `taints kernel`, `/proc/sys/kernel/tainted` is non-zero | Normal for an out-of-tree module (`O` flag) |
| Repeated `rmmod` / `insmod` leaks an instance or hangs the host | See [TROUBLESHOOTING.md](TROUBLESHOOTING.md), "Known issues" |
| A hung chip (`-110`) needs a power cycle | Hardware / firmware behaviour, see [TROUBLESHOOTING.md](TROUBLESHOOTING.md) |
| Secure Boot rejects the unsigned module | Expected; sign it and enrol a MOK, see [INSTALL.md](INSTALL.md) |

## Issues that need a malicious or broken device

| Issue | Status |
|---|---|
| **Response payload overran the caller's buffer**: `zt_cmd()` and `zt_cmd_fifo_resp()` copied the CFM payload bounded only by the received frame length minus 16, not by the caller's 64-byte buffer, while the device can send about 8 KB, so a malicious device could write onto the kernel stack. | Fixed: both take the buffer size (`resp_max`) and bound the copy by the frame, the device's length field and the buffer. |
| **Double free on the aggregate TX error path** (`zt_tx_agg_send()` freed entries that it later freed again when bulk OUT failed) | The old aggregate TX path was removed; TX now goes through the vendor TX engine (`zt_v_*`). |
| **Work items re-queued during teardown** (`.wake_tx_queue`, the driver's former `hw_scan`, `set_tim` and `sta_rc_update` could queue work after `zt_disconnect()` had cancelled it, running it after `kfree(z)`) | Fixed: `zt_disconnect()` cancels `tim_work`, `rc_work`, `bcn_work`, `tick_work`, `tx_work` and `ba_work` again after `ieee80211_unregister_hw()`, when nothing can queue them any more. |

## Supply chain

- The repository contains no vendor firmware, Windows driver or other binary
  blob. `scripts/install-firmware.sh` (`scripts/zt9612-fwcutter.py`)
  installs the firmware from your own adapter's driver disc and checks the
  firmware container and its SHA-256 against the known builds.
- Module signing keys (`MOK.priv` and friends) belong on your machine only
  and are excluded by `.gitignore`. A leaked key lets anyone sign kernel
  modules for your machine: revoke it and generate a new one.
- If you find a key or credential committed to the repository by mistake,
  report it privately as above.
