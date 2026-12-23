#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Collect troubleshooting information into one text file that can be
# attached to a GitHub issue.
#
# The bug report template (.github/ISSUE_TEMPLATE/bug_report.md) asks for
# lsusb, uname, dmesg, the firmware checksums and the module parameters;
# this gathers them in one go (other out-of-tree drivers ship similar
# scripts, e.g. save-log.sh in the morrownr repositories).
#
# Usage:
#   ./scripts/collect-debug-info.sh              # write to the current directory
#   sudo ./scripts/collect-debug-info.sh /tmp    # write to /tmp (sudo if dmesg needs root)
#
# Privacy: uname, ip, iw and dmesg output contains the host name, real MAC
# addresses, SSIDs and possibly IP addresses. Review the file and mask them
# before posting it publicly; never post vendor firmware or credentials.
#
# Read-only: loads or unloads nothing and changes no configuration; it only
# writes command output into one file.
set -u

OUT_DIR=${1:-.}
STAMP=$(date +%Y%m%d-%H%M%S)
OUT="$OUT_DIR/zt9612-debug-$STAMP.txt"

if ! touch "$OUT" 2>/dev/null; then
	echo "cannot write $OUT; try another directory (or sudo)." >&2
	exit 1
fi

# section heading
section() {
	printf '\n===== %s =====\n' "$1" >>"$OUT"
}

# run one command, append stdout and stderr to the report, carry on if it fails
collect() {
	label=$1
	cmd=$2
	section "$label"
	sh -c "$cmd" >>"$OUT" 2>&1 || printf '(command failed: %s)\n' "$cmd" >>"$OUT"
}

section "zt9612 debug info ($(date -Is 2>/dev/null || date))"
printf 'command: %s\n' "$0 $*" >>"$OUT"

collect "System" 'uname -a; cat /etc/os-release 2>/dev/null | head -5'
collect "USB devices (350b:)" 'lsusb 2>/dev/null | grep -i 350b || echo "(no 350b: device)"'
collect "Module info" 'command -v modinfo >/dev/null && modinfo zt9612 2>&1 | head -30 || echo "(modinfo not available)"'
collect "Loaded modules" 'lsmod 2>/dev/null | grep -E "^(zt9612|mac80211|cfg80211|usbcore) " || echo "(not loaded)"'
collect "Module version" 'cat /sys/module/zt9612/version 2>/dev/null || echo "(module not loaded)"'
collect "Firmware checksums (compare with firmware/README.md)" \
	'sha256sum /lib/firmware/zt9612_fw.bin /lib/firmware/zt9612_settings.bin 2>&1'
collect "Interfaces" 'ip -br link 2>/dev/null; command -v iw >/dev/null && iw dev 2>/dev/null'
collect "/dev/zt9612-N (make DEBUG=1 builds only)" 'ls -l /dev/zt9612-* 2>&1 || echo "(no /dev/zt9612-N)"'
collect "Module parameters" 'for f in /sys/module/zt9612/parameters/*; do [ -e "$f" ] && printf "%s = %s\n" "$(basename "$f")" "$(cat "$f")"; done 2>/dev/null || echo "(module not loaded)"'
collect "Secure Boot" 'command -v mokutil >/dev/null && mokutil --sb-state 2>&1 || echo "(mokutil not available)"'
# test dmesg itself, not the pipeline (tail always succeeds)
collect "dmesg (last 200 lines)" 'if L=$(dmesg 2>/dev/null) || L=$(sudo -n dmesg 2>/dev/null); then printf "%s\n" "$L" | tail -200; else echo "(cannot read dmesg: needs root or kernel.dmesg_restrict=0)"; fi'

section "Before posting"
printf '%s\n' \
	'- the uname / ip / iw / dmesg output above can contain the host name, real MAC' \
	'  addresses, SSIDs and IP addresses: review and mask them before posting;' \
	'- do not post the vendor firmware or any credentials;' \
	'- also say what you expected, what happened, and whether it happens every time.' >>"$OUT"

printf 'written: %s\n' "$OUT"
printf 'next: attach it to the issue (review it for private data first).\n'
