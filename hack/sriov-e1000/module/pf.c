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
	info->qos = tn_policy[vf].qos;
	info->spoofchk = tn_policy[vf].spoofchk;
	info->trusted = tn_policy[vf].trusted;
	info->vlan_proto = tn_policy[vf].vlan_proto;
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
	if (tn_netvfs[vf] && is_valid_ether_addr(mac))
		eth_hw_addr_set(tn_netvfs[vf], mac);
	mutex_unlock(&tn_lock);
	return 0;
}

static int set_vlan(struct net_device *dev, int vf, u16 vlan, u8 qos, __be16 proto)
{
	if (!valid_vf(vf))
		return -EINVAL;
	if (vlan >= VLAN_VID_MASK || qos > 7 ||
	    (proto != htons(ETH_P_8021Q) && proto != htons(ETH_P_8021AD)))
		return -EOPNOTSUPP;
	mutex_lock(&tn_lock);
	tn_policy[vf].vlan = vlan;
	tn_policy[vf].qos = qos;
	tn_policy[vf].vlan_proto = proto;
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
	if (tn_netvfs[vf]) {
		if (state == IFLA_VF_LINK_STATE_DISABLE)
			netif_carrier_off(tn_netvfs[vf]);
		else
			netif_carrier_on(tn_netvfs[vf]);
	}
	mutex_unlock(&tn_lock);
	return 0;
}

static int set_spoof(struct net_device *dev, int vf, bool value)
{
	if (!valid_vf(vf))
		return -EINVAL;
	mutex_lock(&tn_lock);
	tn_policy[vf].spoofchk = value;
	mutex_unlock(&tn_lock);
	return 0;
}

static int set_trust(struct net_device *dev, int vf, bool value)
{
	if (!valid_vf(vf))
		return -EINVAL;
	mutex_lock(&tn_lock);
	tn_policy[vf].trusted = value;
	mutex_unlock(&tn_lock);
	return 0;
}

static int pf_open(struct net_device *dev)
{
	netif_carrier_on(dev);
	netif_start_queue(dev);
	return 0;
}
static int pf_stop(struct net_device *dev)
{
	netif_stop_queue(dev);
	netif_carrier_off(dev);
	return 0;
}

static const struct net_device_ops pf_ops = {
	.ndo_start_xmit = tn_xmit, .ndo_open = pf_open, .ndo_stop = pf_stop,
	.ndo_setup_tc = tn_setup_tc, .ndo_set_mac_address = eth_mac_addr,
	.ndo_set_vf_spoofchk = set_spoof, .ndo_set_vf_trust = set_trust,
	.ndo_get_vf_config = get_vf, .ndo_set_vf_mac = set_mac,
	.ndo_set_vf_vlan = set_vlan, .ndo_set_vf_link_state = set_link,
};

int tn_pf_attach(struct pci_dev *pdev)
{
	struct net_device *dev;
	int err;

	dev = alloc_netdev(sizeof(struct tn_netdev), "sriov0", NET_NAME_USER, ether_setup);
	if (!dev)
		return -ENOMEM;
	SET_NETDEV_DEV(dev, &pdev->dev);
	dev->netdev_ops = &pf_ops;
	((struct tn_netdev *)netdev_priv(dev))->port = TN_UPLINK;
	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = 9000;
	tn_pin_netns(dev);
	dev->features |= NETIF_F_HW_TC;
	dev->hw_features |= NETIF_F_HW_TC;
	eth_hw_addr_random(dev);
	tn_pf = dev;
	err = tn_eswitch_attach(pdev);
	if (err)
		goto err_free;
	err = register_netdev(dev);
	if (err)
		goto err_eswitch;
	err = tn_wire_register(pdev);
	if (err) {
		unregister_netdev(dev);
		goto err_eswitch;
	}
	pci_set_drvdata(pdev, dev);
	return 0;
err_eswitch:
	tn_eswitch_detach();
err_free:
	tn_pf = NULL;
	free_netdev(dev);
	return err;
}

void tn_pf_detach(struct pci_dev *pdev)
{
	tn_eswitch_resize(0);
	pci_disable_sriov(pdev);
	unregister_netdev(tn_pf);
	tn_eswitch_detach();
	tn_wire_unregister();
	free_netdev(tn_pf);
	tn_pf = NULL;
}

int tn_pf_register(void)
{
	unsigned int i;

	tn_datapath_init();
	for (i = 0; i < TN_MAX_VFS; i++) {
		eth_random_addr(tn_policy[i].mac);
		tn_policy[i].vlan_proto = htons(ETH_P_8021Q);
	}
	return 0;
}

void tn_pf_unregister(void)
{
	tn_datapath_cleanup();
}
