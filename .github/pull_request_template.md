## What this PR does

<!-- One sentence; if it fixes an issue, write "Closes #123" -->

## Why

<!-- Symptom / root cause / background -->

## How it was tested

- Kernel version / distribution:
- Adapter ID (`lsusb | grep 350b`):
- Commands and key output (dmesg excerpt):

```
(paste here)
```

- [ ] **Tested on a real machine with the adapter**
- [ ] Not tested on hardware (say why, e.g. no hardware / docs only)

## Checklist

- [ ] Every new file has an `SPDX-License-Identifier: GPL-2.0-only` header
- [ ] `make checkpatch` adds no ERROR / WARNING
- [ ] Script changes checked with `shellcheck`
- [ ] Commits carry `Signed-off-by:` (`git commit -s`)
- [ ] AI help marked with an `Assisted-by:` trailer (an AI never signs the DCO)
- [ ] No firmware, captures, keys, credentials or personal data committed (see CONTRIBUTING.md)
- [ ] Driver behaviour changes come with dmesg evidence
- [ ] Docs / `CHANGELOG.md` `[Unreleased]` updated (if user-visible behaviour changes)
- [ ] Ran `python ci/version_check.py` after changing `dkms.conf` / `MODULE_VERSION` / the README version
