#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# One-time setup: when a ZT9612U is plugged in (disc mode, 350b:f179), install
# its firmware from the disc and switch it to Wi-Fi mode (350b:9612).
#
# Usage: sudo ./scripts/setup-mode-switch.sh
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
for t in python3 eject; do
    command -v $t >/dev/null 2>&1 || { echo "missing $t"; exit 1; }
done
command -v cabextract >/dev/null 2>&1 || command -v 7z >/dev/null 2>&1 ||
    { echo "missing cabextract (apt install cabextract)"; exit 1; }

install -D -m 755 "$HERE/zt9612-fwcutter.py" /usr/lib/zt9612/zt9612-fwcutter
install -D -m 755 "$HERE/zt9612-firstplug" /usr/lib/zt9612/zt9612-firstplug
install -D -m 644 "$HERE/systemd/zt9612-firstplug@.service" /etc/systemd/system/zt9612-firstplug@.service
install -D -m 644 "$HERE/udev/99-zt9612.rules" /etc/udev/rules.d/99-zt9612.rules
rm -f /etc/udev/rules.d/99-zt9612-autoswitch.rules	# older rule switched before the disc was read

systemctl daemon-reload
udevadm control --reload-rules
udevadm trigger --subsystem-match=block --action=add
echo "Installed. Plug the adapter in: the firmware is copied from its disc, then it switches to 350b:9612."
