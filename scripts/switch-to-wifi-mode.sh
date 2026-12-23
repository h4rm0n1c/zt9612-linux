#!/bin/bash
# ZT9612U (ZTOP ACEV100) Wi-Fi adapter: switch from driver-disc mode to Wi-Fi mode.
# Tested: the mechanism is the same as the vendor's Auto_eject.exe on Windows,
# a standard SCSI media eject:
#   Windows: IOCTL_STORAGE_EJECT_MEDIA
#   Linux  : STANDARD SCSI EJECT (eject / sg_start --eject / usb_modeswitch -K)
set -e

found=""
for d in /dev/sr*; do
    [ -e "$d" ] || continue
    vid=$(udevadm info -q property -n "$d" 2>/dev/null | sed -n 's/^ID_VENDOR_ID=//p')
    pid=$(udevadm info -q property -n "$d" 2>/dev/null | sed -n 's/^ID_MODEL_ID=//p')
    if [ "$vid" = "350b" ] && [ "$pid" = "f179" ]; then
        found="$d"
        break
    fi
done

if [ -z "$found" ]; then
    echo "no 350b:f179 device in disc mode found (not plugged in, already switched, or held by usb-storage)"
    echo "350b devices on USB now:"
    lsusb | grep -i '350b' || true
    exit 0
fi

echo "found $found, sending eject to switch it to Wi-Fi mode ..."
eject "$found" || usb_modeswitch -K -W -v 350b -p f179
sleep 3
echo "after the switch the ID should be 350b:9612:"
lsusb | grep -i '350b' || true
