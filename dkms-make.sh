#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Called from dkms.conf: limits the number of parallel compile jobs by the
# available memory so small machines do not run out of memory.
# (Not meant to be run by hand; it is for DKMS.)
#
# Modelled on the dkms-make.sh in the morrownr driver repositories (GPL-2.0).

SMEM=$(LC_ALL=C free | awk '/Mem:/ { print $2 }')
sproc=$(nproc)

if [ "$sproc" -gt 1 ]; then
	if [ "$SMEM" -lt 1400000 ]; then sproc=2; fi
	if [ "$SMEM" -lt 700000 ];  then sproc=1; fi
fi

kernelver=${kernelver:-$(uname -r)}

exec make -j"$sproc" -C driver KVER="$kernelver" KDIR="/lib/modules/$kernelver/build" modules
