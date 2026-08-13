# SPDX-License-Identifier: GPL-2.0
#
# Build the spaghettify out-of-tree kernel module against the running
# kernel by default. Override KDIR to build against another tree.
#
#   make                    # build spaghettify.ko
#   make clean              # remove build artefacts
#   make KDIR=/path/to/src  # build against a specific kernel tree

obj-m := spaghettify.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(CURDIR)

.PHONY: all clean help

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

help:
	@echo "Targets:"
	@echo "  all     build spaghettify.ko (default)"
	@echo "  clean   remove build artefacts"
	@echo "Variables:"
	@echo "  KDIR    kernel build tree (default: $(KDIR))"
