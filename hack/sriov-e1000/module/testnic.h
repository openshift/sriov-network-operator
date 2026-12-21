/* SPDX-License-Identifier: (Apache-2.0 OR GPL-2.0-only) */
#ifndef KUBEVIRTCI_TESTNIC_H
#define KUBEVIRTCI_TESTNIC_H

#include <linux/etherdevice.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#if __has_include(<linux/unaligned.h>)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif
#include <linux/eventfd.h>
#include <linux/vfio.h>
#include <linux/workqueue.h>
#include <net/devlink.h>
#include <net/flow_dissector.h>

#if !defined(CONFIG_X86_64) || !defined(CONFIG_PCI_IOV)
#error "kubevirtci_e1000 requires x86_64 and CONFIG_PCI_IOV"
#endif

/* Host IDs are synthetic. The VFIO backend supplies the guest's Intel IDs. */
#define TN_VENDOR 0xe1a5
#define TN_PF_ID 0x1000
#define TN_VF_ID 0x100e
#define TN_DOMAIN 0xfacb
#define TN_MAX_PFS 3
#define TN_MAX_VFS 7
#define TN_MMIO_SIZE 0x20000
#define TN_REGION_SHIFT 40
#define TN_MAX_FRAME 65536

struct tn_device;

struct tn_vf {
	struct vfio_device vdev;
	struct tn_device *tn;
	unsigned int index;
	bool opened;
	bool intx_masked;
	struct eventfd_ctx *intx;
	struct virqfd *unmask;
	struct work_struct work;
	struct sk_buff_head rxq;
	u8 config[PCI_CFG_SPACE_SIZE];
	u32 regs[TN_MMIO_SIZE / 4];
	u16 phy[32];
	u16 eeprom[64];
	u32 ee_pins, ee_command;
	int ee_bits, ee_output;
	bool ee_reading;
	u32 io_addr;
	u8 context[16];
	u8 *tx;
	size_t tx_len;
};

struct tn_policy {
	u8 mac[ETH_ALEN];
	u16 vlan;
	u8 qos;
	__be16 vlan_proto;
	u32 link_state;
	bool spoofchk;
	bool trusted;
};

/* Negative port numbers identify the external wire and the PF uplink. */
#define TN_UPLINK (-1)
#define TN_WIRE (-2)
#define TN_HOST (-3)
struct tn_netdev {
	struct tn_device *tn;
	int port;
	struct devlink_port dlport;
};

extern struct mutex tn_lock;
extern unsigned int tn_num_vfs;

struct tn_device {
	unsigned int index;
	int node;
	struct tn_policy policy[TN_MAX_VFS];
	struct net_device *pf, *wire;
	struct tn_vf *vfs[TN_MAX_VFS];
	struct net_device *netvfs[TN_MAX_VFS], *reps[TN_MAX_VFS];
	struct devlink *devlink;
	bool switchdev;
	struct sk_buff_head txq;
	struct work_struct txwork;
	struct list_head blocks, flows;
	struct flow_dissector dissector;
	unsigned int flow_count;
};
extern struct tn_device tn_devices[TN_MAX_PFS];
extern unsigned int tn_num_pfs;

static inline struct tn_device *tn_from_pci(struct pci_dev *pdev)
{
	unsigned int index;

	if (pci_domain_nr(pdev->bus) != TN_DOMAIN)
		return NULL;
	index = PCI_SLOT(pdev->is_virtfn ? pdev->physfn->devfn : pdev->devfn);
	return index < tn_num_pfs ? &tn_devices[index] : NULL;
}

static inline struct tn_device *tn_from_netdev(struct net_device *dev)
{
	return ((struct tn_netdev *)netdev_priv(dev))->tn;
}

static inline void tn_pin_netns(struct net_device *dev)
{
#ifdef TN_NETNS_IMMUTABLE
	dev->netns_immutable = true;
#else
	dev->features |= NETIF_F_NETNS_LOCAL;
#endif
}

int tn_pf_register(struct tn_device *tn);
void tn_pf_unregister(struct tn_device *tn);
int tn_pf_attach(struct tn_device *tn, struct pci_dev *pdev);
void tn_pf_detach(struct pci_dev *pdev);
int tn_vfio_register(void);
void tn_vfio_unregister(void);
void tn_irq(struct tn_vf *vf);
void tn_reset(struct tn_vf *vf);
u32 tn_reg_read(struct tn_vf *vf, u32 reg);
void tn_reg_write(struct tn_vf *vf, u32 reg, u32 value);
void tn_work(struct work_struct *work);
void tn_switch(struct tn_device *tn, struct sk_buff *skb, int source, u16 vlan);
void tn_vfio_receive(struct tn_device *tn, struct sk_buff *skb, int dest);
void tn_deliver(struct tn_device *tn, struct sk_buff *skb, int dest);
void tn_inject(struct net_device *dev, struct sk_buff *skb);
netdev_tx_t tn_xmit(struct sk_buff *skb, struct net_device *dev);
void tn_datapath_init(struct tn_device *tn);
void tn_datapath_flush(struct tn_device *tn);
void tn_datapath_cleanup(struct tn_device *tn);
int tn_netdev_register(void);
void tn_netdev_unregister(void);
int tn_wire_register(struct tn_device *tn, struct pci_dev *pdev);
void tn_wire_unregister(struct tn_device *tn);
int tn_eswitch_attach(struct tn_device *tn, struct pci_dev *pdev);
void tn_eswitch_detach(struct tn_device *tn);
int tn_eswitch_resize(struct tn_device *tn, unsigned int count);
int tn_setup_tc(struct net_device *dev, enum tc_setup_type type, void *data);
bool tn_offload(struct tn_device *tn, struct sk_buff *skb, int source);
void tn_flows_flush(struct tn_device *tn);

#endif
