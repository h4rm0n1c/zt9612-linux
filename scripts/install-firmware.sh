#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Install zt9612_fw.bin + zt9612_settings.bin into /lib/firmware from the
# adapter's own driver disc (nothing vendor-made ships with this repo).
#
#   sudo ./scripts/install-firmware.sh              # adapter plugged in, still in CD mode
#   sudo ./scripts/install-firmware.sh /dev/sr0     # a specific CD device
#   sudo ./scripts/install-firmware.sh auto_load.exe   # or a copy of the disc / its .exe / .cab
#
# Needs python3 and cabextract (or 7z). See scripts/zt9612-fwcutter.py --help.
exec python3 "$(dirname "$0")/zt9612-fwcutter.py" "$@"
