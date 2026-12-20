// SPDX-License-Identifier: (Apache-2.0 OR GPL-2.0-only)
#include <linux/if_link.h>
#include <linux/if_vlan.h>
#include "testnic.h"

DEFINE_MUTEX(tn_lock);
struct tn_policy tn_policy[TN_MAX_VFS];
struct net_device *tn_pf;

static bool valid_vf(int vf)
{
	return vf >= 0 && vf < pci_num_vf(to_pci_dev(tn_pf->dev.parent));
}

static int get_vf(struct net_device *dev, int vf, struct ifla_vf_info *info)
{
	if (!valid_vf(vf))
		return -EINVAL;
	mutex_lock(&tn_lock);
	info->vf = vf;
	ether_addr_copy(info->mac, tn_policy[vf].mac);
	info->vlan = tn_policy[vf].vlan;
	info->qos = 0;
	info->vlan_proto = htons(ETH_P_8021Q);
	info->linkstate = tn_policy[vf].link_state;
	mutex_unlock(&tn_lock);
	return 0;
}

static int set_mac(struct net_device *dev, int vf, u8 *mac)
{
	if (!valid_vf(vf) || (!is_valid_ether_addr(mac) && !is_zero_ether_addr(mac)))
		return -EINVAL;
	mutex_lock(&tn_lock);
	ether_addr_copy(tn_policy[vf].mac, mac);
	mutex_unlock(&tn_lock);
	return 0;
}

static int set_vlan(struct net_device *dev, int vf, u16 vlan, u8 qos, __be16 proto)
{
	if (!valid_vf(vf))
		return -EINVAL;
	if (vlan >= VLAN_VID_MASK || qos || proto != htons(ETH_P_8021Q))
		return -EOPNOTSUPP;
	mutex_lock(&tn_lock);
	tn_policy[vf].vlan = vlan;
	mutex_unlock(&tn_lock);
	return 0;
}

static int set_link(struct net_device *dev, int vf, int state)
{
	if (!valid_vf(vf) || state < IFLA_VF_LINK_STATE_AUTO ||
	    state > IFLA_VF_LINK_STATE_DISABLE)
		return -EINVAL;
	mutex_lock(&tn_lock);
	tn_policy[vf].link_state = state;
	mutex_unlock(&tn_lock);
	return 0;
}

static netdev_tx_t pf_xmit(struct sk_buff *skb, struct net_device *dev)
{
	dev_kfree_skb(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops pf_ops = {
	.ndo_start_xmit = pf_xmit,
	.ndo_get_vf_config = get_vf, .ndo_set_vf_mac = set_mac,
	.ndo_set_vf_vlan = set_vlan, .ndo_set_vf_link_state = set_link,
};

int tn_pf_attach(struct pci_dev *pdev)
{
	struct net_device *dev;
	int err;

	dev = alloc_netdev(0, "sriov0", NET_NAME_USER, ether_setup);
	if (!dev)
		return -ENOMEM;
	SET_NETDEV_DEV(dev, &pdev->dev);
	dev->netdev_ops = &pf_ops;
	eth_hw_addr_random(dev);
	err = register_netdev(dev);
	if (err) {
		free_netdev(dev);
		return err;
	}
	pci_set_drvdata(pdev, dev);
	tn_pf = dev;
	return 0;
}

void tn_pf_detach(struct pci_dev *pdev)
{
	pci_disable_sriov(pdev);
	unregister_netdev(tn_pf);
	free_netdev(tn_pf);
	tn_pf = NULL;
}

int tn_pf_register(void)
{
	unsigned int i;

	for (i = 0; i < TN_MAX_VFS; i++)
		eth_random_addr(tn_policy[i].mac);
	return 0;
}

void tn_pf_unregister(void)
{
}
