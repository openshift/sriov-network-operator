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

#if !defined(CONFIG_X86_64) || !defined(CONFIG_PCI_IOV)
#error "kubevirtci_e1000 requires x86_64 and CONFIG_PCI_IOV"
#endif

/* Host IDs are synthetic. The VFIO backend supplies the guest's Intel IDs. */
#define TN_VENDOR 0xe1a5
#define TN_PF_ID 0x1000
#define TN_VF_ID 0x100e
#define TN_DOMAIN 0xfacb
#define TN_MAX_VFS 7
#define TN_MMIO_SIZE 0x20000
#define TN_REGION_SHIFT 40
#define TN_MAX_FRAME 65536

struct tn_vf {
	struct vfio_device vdev;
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
	int port;
	struct devlink_port dlport;
};

extern struct mutex tn_lock;
extern struct tn_policy tn_policy[TN_MAX_VFS];
extern struct net_device *tn_pf;
extern unsigned int tn_num_vfs;
extern struct tn_vf *tn_vfs[TN_MAX_VFS];
extern struct net_device *tn_netvfs[TN_MAX_VFS];
extern struct net_device *tn_reps[TN_MAX_VFS];
extern struct net_device *tn_wire;
extern struct devlink *tn_devlink;
extern bool tn_switchdev;

static inline void tn_pin_netns(struct net_device *dev)
{
#ifdef TN_NETNS_IMMUTABLE
	dev->netns_immutable = true;
#else
	dev->features |= NETIF_F_NETNS_LOCAL;
#endif
}

int tn_pf_register(void);
void tn_pf_unregister(void);
int tn_pf_attach(struct pci_dev *pdev);
void tn_pf_detach(struct pci_dev *pdev);
int tn_vfio_register(void);
void tn_vfio_unregister(void);
void tn_irq(struct tn_vf *vf);
void tn_reset(struct tn_vf *vf);
u32 tn_reg_read(struct tn_vf *vf, u32 reg);
void tn_reg_write(struct tn_vf *vf, u32 reg, u32 value);
void tn_work(struct work_struct *work);
void tn_switch(struct sk_buff *skb, int source, u16 vlan);
void tn_vfio_receive(struct sk_buff *skb, int dest);
void tn_deliver(struct sk_buff *skb, int dest);
void tn_inject(struct net_device *dev, struct sk_buff *skb);
netdev_tx_t tn_xmit(struct sk_buff *skb, struct net_device *dev);
void tn_datapath_init(void);
void tn_datapath_flush(void);
void tn_datapath_cleanup(void);
int tn_netdev_register(void);
void tn_netdev_unregister(void);
int tn_wire_register(struct pci_dev *pdev);
void tn_wire_unregister(void);
int tn_eswitch_attach(struct pci_dev *pdev);
void tn_eswitch_detach(void);
int tn_eswitch_resize(unsigned int count);
int tn_setup_tc(struct net_device *dev, enum tc_setup_type type, void *data);
bool tn_offload(struct sk_buff *skb, int source);
void tn_flows_flush(void);

#endif
