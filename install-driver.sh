#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# ZT9612U (ZTOP / ACEV100) USB Wi-Fi driver installer: installs the firmware
# from the adapter's own disc if it is missing, builds, signs (Secure Boot),
# installs and loads the module once. See README.md and TROUBLESHOOTING.md.
#
# Usage:
#   sudo ./install-driver.sh                    build + install, keep the blacklist
#                                               (the module is not auto-loaded)
#   sudo ./install-driver.sh --enable-autoload  load automatically at boot / plug-in
#   sudo ./install-driver.sh --dkms             install with DKMS (rebuilt on kernel updates)
set -u

DRV_NAME=zt9612
SRC_DIR=$(cd "$(dirname "$0")" && pwd)
FW_DIR=/lib/firmware

ENABLE_AUTOLOAD=0
USE_DKMS=0

for arg in "$@"; do
	case "$arg" in
		--enable-autoload) ENABLE_AUTOLOAD=1 ;;
		--dkms)            USE_DKMS=1 ;;
		-h|--help)
			sed -n '3,13p' "$0"; exit 0 ;;
		*)
			echo "unknown option: $arg (see --help)"; exit 1 ;;
	esac
done

if [ "$(id -u)" -ne 0 ]; then
	echo "run this with sudo"; exit 1
fi

KVER=$(uname -r)
KDIR=/lib/modules/$KVER/build
MODDESTDIR=/lib/modules/$KVER/extra
BLACKLIST=/etc/modprobe.d/$DRV_NAME-blacklist.conf

echo "=============================================================="
echo " ZT9612U driver installation"
echo "--------------------------------------------------------------"
echo " source     : $SRC_DIR"
echo " kernel     : $KVER"
echo " arch       : $(uname -m)"
echo " compiler   : $(gcc --version 2>/dev/null | head -1)"
echo " DKMS       : $(dkms --version 2>/dev/null || echo 'not installed')"
echo " SecureBoot : $(mokutil --sb-state 2>/dev/null || echo 'unknown (no mokutil)')"
echo " device     : $(lsusb 2>/dev/null | grep -i '350b' || echo 'no 350b:xxxx device found')"
echo "=============================================================="

# ---- 1. dependencies -------------------------------------------------------
missing=""
for tool in make gcc python3; do
	command -v "$tool" >/dev/null 2>&1 || missing="$missing $tool"
done
[ -d "$KDIR" ] || missing="$missing linux-headers-$KVER"
if [ -n "$missing" ]; then
	echo "missing:$missing"
	echo "  sudo apt install -y build-essential python3 linux-headers-\$(uname -r)"
	exit 1
fi

# ---- 2. firmware (not shipped; cut from the adapter's own disc) ------------
if [ ! -f "$FW_DIR/${DRV_NAME}_fw.bin" ] || [ ! -f "$FW_DIR/${DRV_NAME}_settings.bin" ]; then
	echo
	echo "firmware missing in $FW_DIR; extracting it from the adapter's driver disc ..."
	if ! python3 "$SRC_DIR/scripts/zt9612-fwcutter.py" --outdir "$FW_DIR"; then
		echo
		echo "could not extract the firmware. Plug the adapter in (it shows a CD"
		echo "drive, 350b:f179) and rerun, or point the cutter at a copy of the"
		echo "disc or its auto_load.exe:"
		echo "  sudo python3 $SRC_DIR/scripts/zt9612-fwcutter.py <device|image|exe|cab>"
		printf "install the module anyway? [y/N] "
		read -r ans
		case "$ans" in y|Y) ;; *) echo "cancelled"; exit 1 ;; esac
	fi
else
	# reports the build and warns about an unknown one; never rewrites the files
	python3 "$SRC_DIR/scripts/zt9612-fwcutter.py" --check "$FW_DIR/${DRV_NAME}_fw.bin" || true
fi

# ---- 3. mode switch (disc mode -> Wi-Fi mode) ------------------------------
if lsusb 2>/dev/null | grep -qi '350b:f179'; then
	echo "adapter is in driver-disc mode (350b:f179), switching ..."
	"$SRC_DIR/scripts/switch-to-wifi-mode.sh" || true
fi

# ---- 4. Secure Boot signing keys -------------------------------------------
SB=$(mokutil --sb-state 2>/dev/null || true)
if [ -n "$SB" ] && echo "$SB" | grep -qi 'enabled'; then
	if [ ! -f "$SRC_DIR/driver/MOK.priv" ] || [ ! -f "$SRC_DIR/driver/MOK.pem" ]; then
		echo
		echo "Secure Boot is enabled but there is no MOK key (driver/MOK.priv, driver/MOK.pem)."
		printf "generate a key pair and enroll it now? (needs a reboot and a MOK Manager confirmation) [y/N] "
		read -r ans
		case "$ans" in
		y|Y)
			openssl req -new -x509 -newkey rsa:2048 \
				-keyout "$SRC_DIR/driver/MOK.priv" \
				-outform DER -out "$SRC_DIR/driver/MOK.der" \
				-nodes -days 36500 -subj "/CN=zt9612 module signing/"
			openssl x509 -inform DER -in "$SRC_DIR/driver/MOK.der" \
				-out "$SRC_DIR/driver/MOK.pem"
			echo "generated driver/MOK.{priv,der,pem}"
			echo "mokutil --import asks for a one-time password; after the reboot,"
			echo "choose Enroll MOK in the blue MOK Manager screen and enter it."
			mokutil --import "$SRC_DIR/driver/MOK.der" || true
			echo
			echo "reboot to finish the enrollment, then run this script again."
			exit 0
			;;
		*) echo "not signing; an unsigned module cannot load with Secure Boot on."; exit 1 ;;
		esac
	fi
	echo "Secure Boot enabled: signing with driver/MOK.{priv,pem}"
fi

# ---- 5. build / sign / install ---------------------------------------------
cd "$SRC_DIR/driver" || exit 1

if [ "$USE_DKMS" -eq 1 ]; then
	if ! command -v dkms >/dev/null 2>&1; then
		echo "--dkms needs dkms: sudo apt install dkms"; exit 1
	fi
	# shellcheck disable=SC1091
	. "$SRC_DIR/dkms.conf"
	echo "DKMS install $PACKAGE_NAME/$PACKAGE_VERSION ..."
	dkms remove "$PACKAGE_NAME/$PACKAGE_VERSION" --all >/dev/null 2>&1 || true
	dkms install "$SRC_DIR" || { echo "DKMS install failed"; exit 1; }
else
	if [ -n "$SB" ] && echo "$SB" | grep -qi 'enabled'; then
		make -j"$(nproc)" sign || exit 1
	else
		make -j"$(nproc)" || exit 1
	fi
	make install || exit 1
fi

# ---- 6. autoload policy (off by default) -----------------------------------
if [ "$ENABLE_AUTOLOAD" -eq 1 ]; then
	rm -f "$BLACKLIST"
	echo
	echo "autoload enabled: the module loads at boot and when the adapter is plugged in."
else
	printf 'blacklist %s\n' "$DRV_NAME" > "$BLACKLIST"
	echo
	echo "wrote $BLACKLIST: the module is NOT loaded automatically."
	echo "load it by hand: sudo modprobe $DRV_NAME"
	echo "rerun with --enable-autoload to load it automatically."
fi

# ---- 7. load once and show the log -----------------------------------------
echo
echo "--------------------------------------------------------------"
echo "loading the module once (about 7 s; MM_START alone takes about 6.5 s) ..."
dmesg -C
if modprobe "$DRV_NAME" 2>/dev/null || insmod "$MODDESTDIR/$DRV_NAME.ko"; then
	sleep 8
	dmesg | tail -30
	echo
	IFACE=
	for n in /sys/class/net/*; do
		[ "$(basename "$(readlink -f "$n/device/driver" 2>/dev/null)")" = "$DRV_NAME" ] || continue
		IFACE=$(basename "$n")
		break
	done
	echo "interface: ${IFACE:-none (see dmesg above)}"
else
	echo "load failed; please attach the dmesg above to an issue"
fi

echo
echo "done. Uninstall with: sudo ./uninstall-driver.sh"
