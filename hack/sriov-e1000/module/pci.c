// SPDX-License-Identifier: GPL-2.0-only
/* Private software PCI domain, using normal PCI core SR-IOV enumeration.
 * PCI host bridge operations follow Linux drivers/pci/host-bridge.c.
 * No physical MMIO ranges or host hardware are exposed.
 */
#include <linux/module.h>
#include <linux/numa.h>
#include "testnic.h"
#include <asm/pci.h>

unsigned int tn_num_vfs = TN_MAX_VFS;
module_param_named(num_vfs, tn_num_vfs, uint, 0444);
MODULE_PARM_DESC(num_vfs, "Maximum synthetic VFs (1..7)");

static int tn_node;
module_param_named(numa_node, tn_node, int, 0444);
MODULE_PARM_DESC(numa_node, "Online NUMA node for the synthetic PCI devices");

/* Unspecified pf_nodes retains the original single-PF numa_node interface. */
static int pf_nodes[TN_MAX_PFS];
static unsigned int pf_count;
module_param_array(pf_nodes, int, &pf_count, 0444);
MODULE_PARM_DESC(pf_nodes, "NUMA nodes for up to three independent software PFs");
struct tn_device tn_devices[TN_MAX_PFS];
unsigned int tn_num_pfs = 1;

static u8 config[TN_MAX_PFS][TN_MAX_VFS + 1][PCI_CFG_SPACE_EXP_SIZE];
static struct pci_bus *tn_bus;
static DEFINE_SPINLOCK(config_lock);
#ifndef CONFIG_PCI_DOMAINS_GENERIC
static struct pci_sysdata sysdata;
#endif
static struct resource busn = {
	.name = "kubevirtci-e1000-bus", .start = 0, .end = 0,
	.flags = IORESOURCE_BUS,
};

static bool present(struct pci_bus *bus, unsigned int devfn)
{
	unsigned int pf = PCI_SLOT(devfn), fn = PCI_FUNC(devfn);

	return bus->number == 0 && pf < tn_num_pfs && fn <= tn_num_vfs &&
		(!fn || ((get_unaligned_le16(config[pf][0] + 0x108) &
			  PCI_SRIOV_CTRL_VFE) &&
			 fn <= get_unaligned_le16(config[pf][0] + 0x110)));
}

static int config_read(struct pci_bus *bus, unsigned int fn, int off,
		       int size, u32 *value)
{
	unsigned long flags;

	*value = ~0U;
	if (off < 0 || off + size > PCI_CFG_SPACE_EXP_SIZE ||
	    (size != 1 && size != 2 && size != 4))
		return PCIBIOS_BAD_REGISTER_NUMBER;
	spin_lock_irqsave(&config_lock, flags);
	if (present(bus, fn)) {
		*value = config[PCI_SLOT(fn)][PCI_FUNC(fn)][off];
		if (size == 2)
			*value = get_unaligned_le16(config[PCI_SLOT(fn)][PCI_FUNC(fn)] + off);
		if (size == 4)
			*value = get_unaligned_le32(config[PCI_SLOT(fn)][PCI_FUNC(fn)] + off);
	}
	spin_unlock_irqrestore(&config_lock, flags);
	return PCIBIOS_SUCCESSFUL;
}

static int config_write(struct pci_bus *bus, unsigned int fn, int off,
			int size, u32 value)
{
	unsigned long flags;
	u8 *c;

	if (off < 0 || off + size > PCI_CFG_SPACE_EXP_SIZE ||
	    (size != 1 && size != 2 && size != 4))
		return PCIBIOS_BAD_REGISTER_NUMBER;
	spin_lock_irqsave(&config_lock, flags);
	if (!present(bus, fn))
		goto out;
	c = config[PCI_SLOT(fn)][PCI_FUNC(fn)];
	/* Host BARs are absent: register emulation is through VFIO, not ioremap. */
	if ((off == PCI_COMMAND || off == 0x64 ||
	     (!PCI_FUNC(fn) && (off == 0x108 || off == 0x110))) && size == 2)
		put_unaligned_le16(value, c + off);
	if (!PCI_FUNC(fn) && off == 0x120 && size == 4)
		put_unaligned_le32(value, c + off);
out:
	spin_unlock_irqrestore(&config_lock, flags);
	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops config_ops = {
	.read = config_read, .write = config_write,
};

static void init_config(unsigned int pf, unsigned int fn)
{
	u8 *c = config[pf][fn];

	put_unaligned_le16(TN_VENDOR, c + PCI_VENDOR_ID);
	put_unaligned_le16(fn ? TN_VF_ID : TN_PF_ID, c + PCI_DEVICE_ID);
	put_unaligned_le16(PCI_CLASS_NETWORK_ETHERNET, c + PCI_CLASS_DEVICE);
	put_unaligned_le16(TN_VENDOR, c + PCI_SUBSYSTEM_VENDOR_ID);
	put_unaligned_le16(fn ? TN_VF_ID : TN_PF_ID, c + PCI_SUBSYSTEM_ID);
	c[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_NORMAL;
	put_unaligned_le16(PCI_STATUS_CAP_LIST, c + PCI_STATUS);
	c[PCI_CAPABILITY_LIST] = 0x60;
	c[0x60] = PCI_CAP_ID_PM;
	c[0x61] = 0x78;
	put_unaligned_le16(3, c + 0x62);
	c[0x78] = PCI_CAP_ID_EXP;
	put_unaligned_le16(2 | (PCI_EXP_TYPE_ENDPOINT << 4), c + 0x7a);
	if (fn)
		return;
	put_unaligned_le32(PCI_EXT_CAP_ID_SRIOV | (1 << 16), c + 0x100);
	put_unaligned_le16(tn_num_vfs, c + 0x10c);
	put_unaligned_le16(tn_num_vfs, c + 0x10e);
	put_unaligned_le16(1, c + 0x114);
	put_unaligned_le16(1, c + 0x116);
	put_unaligned_le16(TN_VF_ID, c + 0x11a);
	put_unaligned_le32(1, c + 0x11c);
	put_unaligned_le32(1, c + 0x120);
}

static int pf_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct tn_device *tn = tn_from_pci(pdev);

	if (!tn)
		return -ENODEV;
	set_dev_node(&pdev->dev, tn->node);
	return tn_pf_attach(tn, pdev);
}

static int configure_sriov(struct pci_dev *pdev, int count)
{
	struct tn_device *tn = tn_from_pci(pdev);
	int err;

	if (pci_vfs_assigned(pdev))
		return -EBUSY;
	if (!count) {
		tn_eswitch_resize(tn, 0);
		pci_disable_sriov(pdev);
		return 0;
	}
	err = pci_enable_sriov(pdev, count);
	if (err)
		return err;
	err = tn_eswitch_resize(tn, count);
	if (err) {
		pci_disable_sriov(pdev);
		return err;
	}
	return count;
}

static const struct pci_device_id pf_ids[] = {
	{ PCI_DEVICE(TN_VENDOR, TN_PF_ID) }, { }
};
static struct pci_driver pf_driver = {
	.name = "kubevirtci-e1000-pf", .id_table = pf_ids,
	.probe = pf_probe, .remove = tn_pf_detach,
	.sriov_configure = configure_sriov,
};

static int __init tn_init(void)
{
	struct pci_host_bridge *bridge;
	struct pci_dev *existing;
	unsigned int i, pf;
	int err;

	if (!tn_num_vfs || tn_num_vfs > TN_MAX_VFS)
		return -EINVAL;
	tn_num_pfs = pf_count ? pf_count : 1;
	for (pf = 0; pf < tn_num_pfs; pf++) {
		struct tn_device *tn = &tn_devices[pf];

		tn->index = pf;
		tn->node = pf_count ? pf_nodes[pf] : tn_node;
		if (tn->node < 0 || tn->node >= MAX_NUMNODES || !node_online(tn->node))
			return -EINVAL;
		existing = pci_get_domain_bus_and_slot(TN_DOMAIN, 0, PCI_DEVFN(pf, 0));
		if (existing) {
			pci_dev_put(existing);
			return -EBUSY;
		}
	}
	for (pf = 0; pf < tn_num_pfs; pf++)
		tn_pf_register(&tn_devices[pf]);
	/* Native netdevices must be the default binding; driver_override selects
	 * the emulated vfio-pci endpoint only when a policy requests VFIO. */
	err = tn_netdev_register();
	if (err)
		goto err_pf;
	err = tn_vfio_register();
	if (err)
		goto err_netdev;
	err = pci_register_driver(&pf_driver);
	if (err)
		goto err_vfio;
	bridge = pci_alloc_host_bridge(0);
	if (!bridge) {
		err = -ENOMEM;
		goto err_driver;
	}
	for (pf = 0; pf < tn_num_pfs; pf++)
		for (i = 0; i <= tn_num_vfs; i++)
			init_config(pf, i);
	bridge->ops = &config_ops;
	bridge->busnr = 0;
#ifndef CONFIG_PCI_DOMAINS_GENERIC
	sysdata.domain = TN_DOMAIN;
	sysdata.node = tn_devices[0].node;
	bridge->sysdata = &sysdata;
#else
	bridge->domain_nr = TN_DOMAIN;
#endif
	set_dev_node(&bridge->dev, tn_devices[0].node);
	pci_add_resource(&bridge->windows, &busn);
	err = pci_host_probe(bridge);
	if (err) {
		pci_free_host_bridge(bridge);
		goto err_driver;
	}
	tn_bus = bridge->bus;
	for (pf = 0; pf < tn_num_pfs; pf++)
		if (!tn_devices[pf].pf)
			break;
	if (pf == tn_num_pfs)
		return 0;
	err = -ENODEV;
	pci_stop_root_bus(tn_bus);
	pci_remove_root_bus(tn_bus);
err_driver:
	pci_unregister_driver(&pf_driver);
err_vfio:
	tn_vfio_unregister();
err_netdev:
	tn_netdev_unregister();
err_pf:
	for (pf = 0; pf < tn_num_pfs; pf++)
		tn_pf_unregister(&tn_devices[pf]);
	return err;
}

static void __exit tn_exit(void)
{
	unsigned int pf;

	pci_lock_rescan_remove();
	pci_stop_root_bus(tn_bus);
	pci_remove_root_bus(tn_bus);
	pci_unlock_rescan_remove();
	pci_unregister_driver(&pf_driver);
	tn_vfio_unregister();
	tn_netdev_unregister();
	for (pf = 0; pf < tn_num_pfs; pf++)
		tn_pf_unregister(&tn_devices[pf]);
}

module_init(tn_init);
module_exit(tn_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KubeVirtCI software SR-IOV Ethernet test device (x86_64)");
