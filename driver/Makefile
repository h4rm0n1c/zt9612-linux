# SPDX-License-Identifier: GPL-2.0-only
#
# ZT9612U (ZTOP ACEV100) USB Wi-Fi driver - out-of-tree build
#
# This file is both the Kbuild file and the user entry point.
# Kernel tree: KERNEL_SRC / KSRC / KDIR, default /lib/modules/$(uname -r)/build.
#
#   make              build zt9612.ko
#   make DEBUG=1      also build the debug interfaces (/dev/zt9612-N, debugfs
#                     tx_raw / vmsg / rx_filter_or / desc_dump / bcn_kick);
#                     they can crash the firmware, never use them in production
#   make sign         build and sign with a MOK key (Secure Boot)
#   make sign-install sign + install
#   make install      install to /lib/modules/$(uname -r)/extra/ and depmod
#   make uninstall    remove the installed module
#   make checkpatch   run the kernel's checkpatch.pl on the source
#   make clean        remove build products
#   make help         list the targets

obj-m += zt9612.o

ifneq ($(filter 1 y,$(DEBUG)),)
ccflags-y += -DZT9612_DEBUG
endif

KVER ?= $(if $(KERNELRELEASE),$(KERNELRELEASE),$(shell uname -r))
KSRC ?= $(if $(KERNEL_SRC),$(KERNEL_SRC),$(if $(KDIR),$(KDIR),/lib/modules/$(KVER)/build))
JOBS ?= $(shell nproc --ignore=1 2>/dev/null || echo 2)

MODNAME    := zt9612
MODDESTDIR := /lib/modules/$(KVER)/extra

# signing keys stay on this machine; never commit them (see .gitignore)
MOK_PRIV ?= MOK.priv
MOK_PEM  ?= MOK.pem

all: modules

modules:
	$(MAKE) -j$(JOBS) -C $(KSRC) M=$(CURDIR) modules

sign: modules
	@if [ ! -f $(MOK_PRIV) ] || [ ! -f $(MOK_PEM) ]; then \
		echo "error: signing key $(MOK_PRIV) / $(MOK_PEM) not found"; \
		echo "see 'Secure Boot' in INSTALL.md for creating and enrolling a MOK"; \
		exit 1; \
	fi
	$(KSRC)/scripts/sign-file sha256 $(MOK_PRIV) $(MOK_PEM) $(MODNAME).ko
	@modinfo $(MODNAME).ko | grep -E "^(name|signer|sig_id)" || true

sign-install: sign install

install: modules
	install -d $(MODDESTDIR)
	install -p -m 644 $(MODNAME).ko $(MODDESTDIR)/
	/sbin/depmod -a $(KVER)
	@echo "installed $(MODDESTDIR)/$(MODNAME).ko"

uninstall:
	rm -f $(MODDESTDIR)/$(MODNAME).ko
	/sbin/depmod -a $(KVER)
	@echo "removed $(MODDESTDIR)/$(MODNAME).ko (a loaded module stays until unloaded)"

checkpatch:
	@test -f $(KSRC)/scripts/checkpatch.pl || { \
		echo "error: $(KSRC)/scripts/checkpatch.pl not found (needs linux-headers-$(KVER))"; exit 1; }
	$(KSRC)/scripts/checkpatch.pl --no-tree --strict --file $(MODNAME).c

clean:
	$(MAKE) -C $(KSRC) M=$(CURDIR) clean
	rm -f *.o *.ko *.mod *.mod.c *.cmd .*.cmd modules.order Module.symvers

help:
	@echo "targets:"
	@grep -E '^[a-zA-Z_-]+:' $(lastword $(MAKEFILE_LIST)) | cut -d: -f1 | sort -u | sed 's/^/  /'
	@echo
	@echo "variables: KVER=$(KVER)  KSRC=$(KSRC)  JOBS=$(JOBS)  DEBUG=$(DEBUG)"

.PHONY: all modules sign sign-install install uninstall checkpatch clean help
