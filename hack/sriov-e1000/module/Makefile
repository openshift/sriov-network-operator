# SPDX-License-Identifier: Apache-2.0
obj-m += kubevirtci_e1000.o
kubevirtci_e1000-y := pci.o pf.o vfio.o e1000.o netdev.o eswitch.o
ccflags-y += $(shell grep -q 'get_region_info_caps' $(srctree)/include/linux/vfio.h && echo -DTN_HAS_REGION_CAPS)

ccflags-y += $(shell grep -q 'devlink_port_type_eth_set(struct devlink_port \*devlink_port);' $(srctree)/include/net/devlink.h && echo -DTN_DEVLINK_ETH_NO_DEV)

ccflags-y += $(shell grep -q 'netns_immutable:' $(srctree)/include/linux/netdevice.h && echo -DTN_NETNS_IMMUTABLE)

KDIR ?= /lib/modules/$(shell uname -r)/build

.PHONY: all clean
all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) W=1 modules
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
