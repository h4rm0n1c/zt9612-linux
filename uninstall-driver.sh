#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# ZT9612U driver uninstall script
#
# By default this only removes the module files and configuration and does
# not rmmod: repeated unload/load has left test hosts hung (see
# TROUBLESHOOTING.md). A module that is still loaded goes away on reboot.
#
# Usage:
#   sudo ./uninstall-driver.sh                # remove the files, suggest a reboot
#   sudo ./uninstall-driver.sh --force-rmmod  # also try to unload a loaded module (risky)
set -u

DRV_NAME=zt9612
SRC_DIR=$(cd "$(dirname "$0")" && pwd)
KVER=$(uname -r)
MODDESTDIR=/lib/modules/$KVER/extra
DKMS_DEST=/lib/modules/$KVER/updates/dkms
BLACKLIST=/etc/modprobe.d/$DRV_NAME-blacklist.conf

FORCE_RMMOD=0
for arg in "$@"; do
	case "$arg" in
		--force-rmmod) FORCE_RMMOD=1 ;;
		-h|--help) sed -n '3,15p' "$0"; exit 0 ;;
		*) echo "unknown option: $arg (see --help)"; exit 1 ;;
	esac
done

if [ "$(id -u)" -ne 0 ]; then
	echo "run this with sudo"; exit 1
fi

removed=0

if command -v dkms >/dev/null 2>&1 && [ -f "$SRC_DIR/dkms.conf" ]; then
	# shellcheck disable=SC1091
	. "$SRC_DIR/dkms.conf"
	if dkms status "$PACKAGE_NAME/$PACKAGE_VERSION" 2>/dev/null | grep -q .; then
		echo "dkms remove $PACKAGE_NAME/$PACKAGE_VERSION --all"
		dkms remove "$PACKAGE_NAME/$PACKAGE_VERSION" --all && removed=1
	fi
fi

for f in "$MODDESTDIR/$DRV_NAME.ko" "$DKMS_DEST/$DRV_NAME.ko"; do
	if [ -f "$f" ]; then
		rm -f "$f" && echo "removed $f" && removed=1
	fi
done

if [ -f "$BLACKLIST" ]; then
	rm -f "$BLACKLIST" && echo "removed $BLACKLIST" && removed=1
fi

/sbin/depmod -a "$KVER"

if [ "$removed" -eq 0 ]; then
	echo "no installed $DRV_NAME found (it may not have been installed)"
fi

if lsmod | grep -q "^$DRV_NAME"; then
	if [ "$FORCE_RMMOD" -eq 1 ]; then
		echo
		echo "note: running rmmod $DRV_NAME ... (if it does not return, the unload is stuck; replug the adapter or reboot)"
		rmmod "$DRV_NAME" && echo "unloaded" || echo "rmmod failed"
	else
		echo
		echo "note: the module is still loaded; this script does not rmmod by default"
		echo "      (unloading has hung hosts). It goes away on reboot; use --force-rmmod"
		echo "      to unload it now."
	fi
fi

echo
echo "done. Reboot for a clean state."
