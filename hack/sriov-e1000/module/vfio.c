// SPDX-License-Identifier: GPL-2.0-only
/* VFIO endpoint and interrupt handling adapted from the GPL-2.0-only sample
 * Linux samples/vfio-mdev/mtty.c:
 * Copyright (c) 2016, NVIDIA CORPORATION. All rights reserved.
 * Authors: Neo Jia <cjia@nvidia.com>, Kirti Wankhede <kwankhede@nvidia.com>.
 */
/* Software VFIO PCI endpoint. MMIO is trapped, never mapped to host memory.
 * vfio_dma_rw() validates accesses against QEMU's registered guest mappings.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "testnic.h"

void tn_irq(struct tn_vf *vf)
{
	lockdep_assert_held(&tn_lock);
	if (vf->opened && vf->intx && !vf->intx_masked &&
	    !(get_unaligned_le16(vf->config + PCI_COMMAND) & PCI_COMMAND_INTX_DISABLE) &&
	    (vf->regs[0xc0 / 4] & vf->regs[0xd0 / 4])) {
		vf->intx_masked = true;
		eventfd_signal(vf->intx);
	}
}

static void unmask_thread(void *opaque, void *unused)
{
	struct tn_vf *vf = opaque;

	mutex_lock(&tn_lock);
	vf->intx_masked = false;
	tn_irq(vf);
	mutex_unlock(&tn_lock);
}

static int init_vf(struct vfio_device *vdev)
{
	struct tn_vf *vf = container_of(vdev, struct tn_vf, vdev);
	struct pci_dev *pdev = to_pci_dev(vdev->dev);

	vf->tn = tn_from_pci(pdev);
	vf->index = pci_iov_vf_id(pdev);
	if (vf->index >= tn_num_vfs)
		return -EINVAL;
	vf->tx = kvzalloc(TN_MAX_FRAME, GFP_KERNEL);
	if (!vf->tx)
		return -ENOMEM;
	INIT_WORK(&vf->work, tn_work);
	skb_queue_head_init(&vf->rxq);
	put_unaligned_le16(PCI_VENDOR_ID_INTEL, vf->config + PCI_VENDOR_ID);
	put_unaligned_le16(0x100e, vf->config + PCI_DEVICE_ID);
	put_unaligned_le16(PCI_CLASS_NETWORK_ETHERNET, vf->config + PCI_CLASS_DEVICE);
	put_unaligned_le16(PCI_VENDOR_ID_INTEL, vf->config + PCI_SUBSYSTEM_VENDOR_ID);
	put_unaligned_le16(0x001e, vf->config + PCI_SUBSYSTEM_ID);
	vf->config[PCI_REVISION_ID] = 3;
	vf->config[PCI_INTERRUPT_PIN] = 1;
	put_unaligned_le32(PCI_BASE_ADDRESS_SPACE_IO,
			   vf->config + PCI_BASE_ADDRESS_1);
	return 0;
}

static void release_vf(struct vfio_device *vdev)
{
	struct tn_vf *vf = container_of(vdev, struct tn_vf, vdev);

	kvfree(vf->tx);
}

static int open_vf(struct vfio_device *vdev)
{
	struct tn_vf *vf = container_of(vdev, struct tn_vf, vdev);

	if (!try_module_get(THIS_MODULE))
		return -ENODEV;
	mutex_lock(&tn_lock);
	tn_reset(vf);
	vf->opened = true;
	pci_set_dev_assigned(to_pci_dev(vdev->dev));
	mutex_unlock(&tn_lock);
	return 0;
}

static void close_vf(struct vfio_device *vdev)
{
	struct tn_vf *vf = container_of(vdev, struct tn_vf, vdev);

	/* Disable callbacks before releasing interrupt state or the module pin. */
	vfio_virqfd_disable(&vf->unmask);
	mutex_lock(&tn_lock);
	vf->opened = false;
	pci_clear_dev_assigned(to_pci_dev(vdev->dev));
	mutex_unlock(&tn_lock);
	cancel_work_sync(&vf->work);
	mutex_lock(&tn_lock);
	if (vf->intx) {
		eventfd_ctx_put(vf->intx);
		vf->intx = NULL;
	}
	skb_queue_purge(&vf->rxq);
	tn_reset(vf);
	put_unaligned_le16(0, vf->config + PCI_COMMAND);
	mutex_unlock(&tn_lock);
	module_put(THIS_MODULE);
}

static int set_irqs(struct tn_vf *vf, void __user *arg)
{
	struct vfio_irq_set hdr;
	struct eventfd_ctx *event = NULL;
	u32 action, data;
	u8 enabled = 1;
	int fd = -1;

	if (copy_from_user(&hdr, arg, sizeof(hdr)))
		return -EFAULT;
	if (hdr.argsz < sizeof(hdr) || hdr.index != VFIO_PCI_INTX_IRQ_INDEX ||
	    hdr.start || hdr.count > 1 ||
	    (hdr.flags & ~(VFIO_IRQ_SET_DATA_TYPE_MASK | VFIO_IRQ_SET_ACTION_TYPE_MASK)))
		return -EINVAL;
	action = hdr.flags & VFIO_IRQ_SET_ACTION_TYPE_MASK;
	data = hdr.flags & VFIO_IRQ_SET_DATA_TYPE_MASK;
	if (action != VFIO_IRQ_SET_ACTION_TRIGGER &&
	    action != VFIO_IRQ_SET_ACTION_MASK && action != VFIO_IRQ_SET_ACTION_UNMASK)
		return -EINVAL;
	if (data != VFIO_IRQ_SET_DATA_NONE && data != VFIO_IRQ_SET_DATA_BOOL &&
	    data != VFIO_IRQ_SET_DATA_EVENTFD)
		return -EINVAL;
	if (!hdr.count) {
		if (action != VFIO_IRQ_SET_ACTION_TRIGGER || data != VFIO_IRQ_SET_DATA_NONE)
			return -EINVAL;
		vfio_virqfd_disable(&vf->unmask);
		mutex_lock(&tn_lock);
		if (vf->intx)
			eventfd_ctx_put(vf->intx);
		vf->intx = NULL;
		vf->intx_masked = true;
		mutex_unlock(&tn_lock);
		return 0;
	}
	if (data == VFIO_IRQ_SET_DATA_EVENTFD) {
		if (hdr.argsz < sizeof(hdr) + sizeof(fd))
			return -EINVAL;
		if (copy_from_user(&fd, (u8 __user *)arg + sizeof(hdr), sizeof(fd)))
			return -EFAULT;
		if (action == VFIO_IRQ_SET_ACTION_UNMASK) {
			if (fd < 0) {
				vfio_virqfd_disable(&vf->unmask);
				return 0;
			}
			return vfio_virqfd_enable(vf, NULL, unmask_thread, NULL,
						 &vf->unmask, fd);
		}
		if (action != VFIO_IRQ_SET_ACTION_TRIGGER)
			return -ENOTTY;
		if (fd >= 0) {
			event = eventfd_ctx_fdget(fd);
			if (IS_ERR(event))
				return PTR_ERR(event);
		}
	}
	if (data == VFIO_IRQ_SET_DATA_BOOL) {
		if (hdr.argsz < sizeof(hdr) + 1)
			return -EINVAL;
		if (copy_from_user(&enabled, (u8 __user *)arg + sizeof(hdr), 1))
			return -EFAULT;
	}
	mutex_lock(&tn_lock);
	if (data == VFIO_IRQ_SET_DATA_EVENTFD) {
		if (vf->intx)
			eventfd_ctx_put(vf->intx);
		vf->intx = event;
		vf->intx_masked = false;
		tn_irq(vf);
	} else if (enabled) {
		if (action == VFIO_IRQ_SET_ACTION_MASK)
			vf->intx_masked = true;
		else if (action == VFIO_IRQ_SET_ACTION_UNMASK) {
			vf->intx_masked = false;
			tn_irq(vf);
		} else if (vf->intx && !vf->intx_masked) {
			vf->intx_masked = true;
			eventfd_signal(vf->intx);
		}
	}
	mutex_unlock(&tn_lock);
	return 0;
}

static int region_info(struct vfio_device *vdev, struct vfio_region_info *info,
		       struct vfio_info_cap *caps)
{
	u32 index = info->index;

	if (index >= VFIO_PCI_NUM_REGIONS)
		return -EINVAL;
	memset(info, 0, sizeof(*info));
	info->argsz = sizeof(*info);
	info->index = index;
	info->offset = (u64)index << TN_REGION_SHIFT;
	if (index == VFIO_PCI_BAR0_REGION_INDEX)
		info->size = TN_MMIO_SIZE;
	if (index == VFIO_PCI_BAR1_REGION_INDEX)
		info->size = 8;
	if (index == VFIO_PCI_CONFIG_REGION_INDEX)
		info->size = PCI_CFG_SPACE_SIZE;
	if (info->size)
		info->flags = VFIO_REGION_INFO_FLAG_READ | VFIO_REGION_INFO_FLAG_WRITE;
	return 0;
}

static long vf_ioctl(struct vfio_device *vdev, unsigned int cmd, unsigned long arg)
{
	struct tn_vf *vf = container_of(vdev, struct tn_vf, vdev);
	void __user *user = (void __user *)arg;

	switch (cmd) {
	case VFIO_DEVICE_GET_INFO: {
		struct vfio_device_info info;
		size_t size = offsetofend(struct vfio_device_info, num_irqs);

		if (copy_from_user(&info, user, size))
			return -EFAULT;
		if (info.argsz < size)
			return -EINVAL;
		memset(&info, 0, sizeof(info));
		info.argsz = size;
		info.flags = VFIO_DEVICE_FLAGS_PCI | VFIO_DEVICE_FLAGS_RESET;
		info.num_regions = VFIO_PCI_NUM_REGIONS;
		info.num_irqs = VFIO_PCI_NUM_IRQS;
		return copy_to_user(user, &info, size) ? -EFAULT : 0;
	}
	case VFIO_DEVICE_GET_REGION_INFO: {
		struct vfio_region_info info;
		int err;

		if (copy_from_user(&info, user, sizeof(info)))
			return -EFAULT;
		if (info.argsz < sizeof(info) || info.index >= VFIO_PCI_NUM_REGIONS)
			return -EINVAL;
		err = region_info(vdev, &info, NULL);
		if (err)
			return err;
		return copy_to_user(user, &info, sizeof(info)) ? -EFAULT : 0;
	}
	case VFIO_DEVICE_GET_IRQ_INFO: {
		struct vfio_irq_info info;

		if (copy_from_user(&info, user, sizeof(info)))
			return -EFAULT;
		if (info.argsz < sizeof(info) || info.index >= VFIO_PCI_NUM_IRQS)
			return -EINVAL;
		info.argsz = sizeof(info);
		info.flags = VFIO_IRQ_INFO_EVENTFD;
		info.count = 0;
		if (info.index == VFIO_PCI_INTX_IRQ_INDEX) {
			info.count = 1;
			info.flags |= VFIO_IRQ_INFO_MASKABLE | VFIO_IRQ_INFO_AUTOMASKED;
		}
		return copy_to_user(user, &info, sizeof(info)) ? -EFAULT : 0;
	}
	case VFIO_DEVICE_SET_IRQS:
		return set_irqs(vf, user);
	case VFIO_DEVICE_RESET:
		mutex_lock(&tn_lock);
		tn_reset(vf);
		mutex_unlock(&tn_lock);
		return 0;
	default:
		return -ENOTTY;
	}
}

static ssize_t access_vf(struct vfio_device *vdev, char __user *buf, size_t count,
			 loff_t *pos, bool write)
{
	struct tn_vf *vf = container_of(vdev, struct tn_vf, vdev);
	u64 region = (u64)*pos >> TN_REGION_SHIFT;
	u64 off = (u64)*pos & ((1ULL << TN_REGION_SHIFT) - 1);
	u8 bytes[PCI_CFG_SPACE_SIZE] = { };
	u32 value = 0, reg;
	unsigned int i;

	if (!count)
		return 0;
	if (*pos < 0 || count > sizeof(bytes))
		return -EINVAL;
	if (region == VFIO_PCI_CONFIG_REGION_INDEX) {
		if (off > PCI_CFG_SPACE_SIZE - count)
			return -EINVAL;
	} else if (region == VFIO_PCI_BAR0_REGION_INDEX) {
		if (count != 4 || off & 3 || off > TN_MMIO_SIZE - 4)
			return -EINVAL;
	} else if (region == VFIO_PCI_BAR1_REGION_INDEX) {
		if (count != 4 || (off != 0 && off != 4))
			return -EINVAL;
	} else {
		return -EINVAL;
	}
	if (write && copy_from_user(bytes, buf, count))
		return -EFAULT;
	value = get_unaligned_le32(bytes);
	mutex_lock(&tn_lock);
	if (region == VFIO_PCI_CONFIG_REGION_INDEX) {
		for (i = 0; i < count; i++) {
			unsigned int at = off + i;

			if (write && (at == PCI_COMMAND || at == PCI_COMMAND + 1 ||
				      (at >= PCI_BASE_ADDRESS_0 && at < PCI_BASE_ADDRESS_2) ||
				      at == PCI_INTERRUPT_LINE))
				vf->config[at] = bytes[i];
			bytes[i] = vf->config[at];
		}
		if (write) {
			put_unaligned_le32(get_unaligned_le32(vf->config + PCI_BASE_ADDRESS_0) &
					   ~(TN_MMIO_SIZE - 1), vf->config + PCI_BASE_ADDRESS_0);
			put_unaligned_le32((get_unaligned_le32(vf->config + PCI_BASE_ADDRESS_1) &
					    ~7U) | PCI_BASE_ADDRESS_SPACE_IO,
					   vf->config + PCI_BASE_ADDRESS_1);
			tn_irq(vf);
		}
	} else if (region == VFIO_PCI_BAR1_REGION_INDEX && !off) {
		if (write)
			vf->io_addr = value;
		else
			put_unaligned_le32(vf->io_addr, bytes);
	} else {
		reg = region == VFIO_PCI_BAR0_REGION_INDEX ? off : vf->io_addr;
		if (reg & 3 || reg >= TN_MMIO_SIZE) {
			mutex_unlock(&tn_lock);
			return -EINVAL;
		}
		if (write)
			tn_reg_write(vf, reg, value);
		else
			put_unaligned_le32(tn_reg_read(vf, reg), bytes);
	}
	mutex_unlock(&tn_lock);
	if (!write && copy_to_user(buf, bytes, count))
		return -EFAULT;
	*pos += count;
	return count;
}

static ssize_t read_vf(struct vfio_device *dev, char __user *buf,
		       size_t count, loff_t *pos)
{
	return access_vf(dev, buf, count, pos, false);
}

static ssize_t write_vf(struct vfio_device *dev, const char __user *buf,
			size_t count, loff_t *pos)
{
	return access_vf(dev, (char __user *)buf, count, pos, true);
}

static void dma_unmap(struct vfio_device *dev, u64 iova, u64 length)
{
	/* No pinned pages or cached translations: each access uses vfio_dma_rw. */
}

static const struct vfio_device_ops vf_ops = {
	.name = "kubevirtci-e1000", .init = init_vf, .release = release_vf,
	.open_device = open_vf, .close_device = close_vf,
	.read = read_vf, .write = write_vf, .ioctl = vf_ioctl,
#ifdef TN_HAS_REGION_CAPS
	.get_region_info_caps = region_info,
#endif
	.dma_unmap = dma_unmap,
	.bind_iommufd = vfio_iommufd_emulated_bind,
	.unbind_iommufd = vfio_iommufd_emulated_unbind,
	.attach_ioas = vfio_iommufd_emulated_attach_ioas,
	.detach_ioas = vfio_iommufd_emulated_detach_ioas,
};

static int probe_vf(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct tn_device *tn = tn_from_pci(pdev);
	struct tn_vf *vf;
	struct iommu_group *group;
	int err;

	if (!tn || !pdev->is_virtfn)
		return -ENODEV;
	set_dev_node(&pdev->dev, dev_to_node(&pdev->physfn->dev));
	vf = vfio_alloc_device(tn_vf, vdev, &pdev->dev, &vf_ops);
	if (IS_ERR(vf))
		return PTR_ERR(vf);
	err = vfio_register_emulated_iommu_dev(&vf->vdev);
	if (err) {
		vfio_put_device(&vf->vdev);
		return err;
	}
	/* VFIO's generic emulated-group allocator uses the name vfio-noiommu.
	 * The SR-IOV device plugin interprets that name as unsafe physical VFIO
	 * and invents /dev/vfio/noiommu-N, although emulated groups use /dev/vfio/N.
	 * Name the group accurately; VFIO's emulated-IOMMU type is unchanged.
	 */
	group = iommu_group_get(&pdev->dev);
	if (!group) {
		err = -ENODEV;
		goto err_unregister;
	}
	err = iommu_group_set_name(group, "kubevirtci-e1000");
	iommu_group_put(group);
	if (err)
		goto err_unregister;
	mutex_lock(&tn_lock);
	tn->vfs[vf->index] = vf;
	mutex_unlock(&tn_lock);
	pci_set_drvdata(pdev, vf);
	return 0;
err_unregister:
	vfio_unregister_group_dev(&vf->vdev);
	vfio_put_device(&vf->vdev);
	return err;
}

static void remove_vf(struct pci_dev *pdev)
{
	struct tn_device *tn = tn_from_pci(pdev);
	struct tn_vf *vf = pci_get_drvdata(pdev);

	vfio_unregister_group_dev(&vf->vdev);
	mutex_lock(&tn_lock);
	tn->vfs[vf->index] = NULL;
	mutex_unlock(&tn_lock);
	cancel_work_sync(&vf->work);
	skb_queue_purge(&vf->rxq);
	vfio_put_device(&vf->vdev);
}

static const struct pci_device_id vf_ids[] = {
	{ PCI_DEVICE(TN_VENDOR, TN_VF_ID) }, { }
};

/* CNI and device-plugin versions in the provider recognize this exact name.
 * Registration fails rather than replacing a loaded native vfio-pci driver.
 */
static struct pci_driver vf_driver = {
	.name = "vfio-pci", .id_table = vf_ids,
	.probe = probe_vf, .remove = remove_vf,
};

int tn_vfio_register(void)
{
	return pci_register_driver(&vf_driver);
}

void tn_vfio_unregister(void)
{
	pci_unregister_driver(&vf_driver);
}
