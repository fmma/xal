# SPDX-License-Identifier: GPL-2.0
#
# Out-of-tree build of the layout_lease module.
#
#   make                              # against the running kernel
#   make KDIR=/path/to/kernel/build   # or against a specific kernel tree
#   make clean

obj-m += layout_lease.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

.PHONY: all clean
