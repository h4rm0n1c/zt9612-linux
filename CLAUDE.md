# CLAUDE.md

This file gives Claude Code (claude.ai/code) its guidance for this repository.

All conventions live in [AGENTS.md](AGENTS.md): house rules, build and
checks, architecture, hardware rules, parameters, commits and provenance.
Read it first; this file only repeats what matters most, and the two must be
kept in step.

- Linux mac80211 driver for the ZTOP ZT9612U (ACEV100), one source file:
  `driver/zt9612.c`. Kernel 6.12 or newer.
- English everywhere; no emoji; no bare `~` in markdown.
- Build with `make -C driver` (`W=1` warning-free, `make checkpatch` with no
  new warnings). CI does not run the driver: behaviour changes need evidence
  from a real adapter.
- Never send the messages listed under "Hardware rules" in AGENTS.md; several
  crash the firmware, and eFuse writes are permanent.
- Never commit vendor firmware or binaries, captures, decompiler output, keys,
  credentials or personal data. Firmware comes from the adapter's own disc
  via `scripts/zt9612-fwcutter.py`.
- Provenance is "reverse-engineered for interoperability", not clean-room.
  Never paste decompiler output; cite the vendor function instead.
- AI-assisted commits carry an `Assisted-by:` trailer and never an AI
  `Signed-off-by`.
