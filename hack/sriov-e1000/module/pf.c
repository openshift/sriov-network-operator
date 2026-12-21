// SPDX-License-Identifier: (Apache-2.0 OR GPL-2.0-only)
#include <linux/if_link.h>
#include <linux/if_vlan.h>
#include "testnic.h"

DEFINE_MUTEX(tn_lock);

static bool valid_vf(struct tn_device *tn, int vf)
{
	return vf >= 0 && vf < pci_num_vf(to_pci_dev(tn->pf->dev.parent));
}

static int get_vf(struct net_device *dev, int vf, struct ifla_vf_info *info)
{
	struct tn_device *tn = tn_from_netdev(dev);

	if (!valid_vf(tn, vf))
		return -EINVAL;
	mutex_lock(&tn_lock);
	info->vf = vf;
	ether_addr_copy(info->mac, tn->policy[vf].mac);
	info->vlan = tn->policy[vf].vlan;
	info->qos = tn->policy[vf].qos;
	info->spoofchk = tn->policy[vf].spoofchk;
	info->trusted = tn->policy[vf].trusted;
	info->vlan_proto = tn->policy[vf].vlan_proto;
	info->linkstate = tn->policy[vf].link_state;
	mutex_unlock(&tn_lock);
	return 0;
}

static int set_mac(struct net_device *dev, int vf, u8 *mac)
{
	struct tn_device *tn = tn_from_netdev(dev);

	if (!valid_vf(tn, vf) || (!is_valid_ether_addr(mac) && !is_zero_ether_addr(mac)))
		return -EINVAL;
	mutex_lock(&tn_lock);
	ether_addr_copy(tn->policy[vf].mac, mac);
	if (tn->netvfs[vf] && is_valid_ether_addr(mac))
		eth_hw_addr_set(tn->netvfs[vf], mac);
	mutex_unlock(&tn_lock);
	return 0;
}

static int set_vlan(struct net_device *dev, int vf, u16 vlan, u8 qos, __be16 proto)
{
	struct tn_device *tn = tn_from_netdev(dev);

	if (!valid_vf(tn, vf))
		return -EINVAL;
	if (vlan >= VLAN_VID_MASK || qos > 7 ||
	    (proto != htons(ETH_P_8021Q) && proto != htons(ETH_P_8021AD)))
		return -EOPNOTSUPP;
	mutex_lock(&tn_lock);
	tn->policy[vf].vlan = vlan;
	tn->policy[vf].qos = qos;
	tn->policy[vf].vlan_proto = proto;
	mutex_unlock(&tn_lock);
	return 0;
}

static int set_link(struct net_device *dev, int vf, int state)
{
	struct tn_device *tn = tn_from_netdev(dev);

	if (!valid_vf(tn, vf) || state < IFLA_VF_LINK_STATE_AUTO ||
	    state > IFLA_VF_LINK_STATE_DISABLE)
		return -EINVAL;
	mutex_lock(&tn_lock);
	tn->policy[vf].link_state = state;
	if (tn->netvfs[vf]) {
		if (state == IFLA_VF_LINK_STATE_DISABLE)
			netif_carrier_off(tn->netvfs[vf]);
		else
			netif_carrier_on(tn->netvfs[vf]);
	}
	mutex_unlock(&tn_lock);
	return 0;
}

static int set_spoof(struct net_device *dev, int vf, bool value)
{
	struct tn_device *tn = tn_from_netdev(dev);

	if (!valid_vf(tn, vf))
		return -EINVAL;
	mutex_lock(&tn_lock);
	tn->policy[vf].spoofchk = value;
	mutex_unlock(&tn_lock);
	return 0;
}

static int set_trust(struct net_device *dev, int vf, bool value)
{
	struct tn_device *tn = tn_from_netdev(dev);

	if (!valid_vf(tn, vf))
		return -EINVAL;
	mutex_lock(&tn_lock);
	tn->policy[vf].trusted = value;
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

int tn_pf_attach(struct tn_device *tn, struct pci_dev *pdev)
{
	struct net_device *dev;
	int err;

	dev = alloc_netdev(sizeof(struct tn_netdev), "sriov%d", NET_NAME_USER, ether_setup);
	if (!dev)
		return -ENOMEM;
	snprintf(dev->name, IFNAMSIZ, "sriov%u", tn->index);
	((struct tn_netdev *)netdev_priv(dev))->tn = tn;
	SET_NETDEV_DEV(dev, &pdev->dev);
	dev->netdev_ops = &pf_ops;
	((struct tn_netdev *)netdev_priv(dev))->port = TN_UPLINK;
	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = 9000;
	tn_pin_netns(dev);
	dev->features |= NETIF_F_HW_TC;
	dev->hw_features |= NETIF_F_HW_TC;
	eth_hw_addr_random(dev);
	tn->pf = dev;
	err = tn_eswitch_attach(tn, pdev);
	if (err)
		goto err_free;
	err = register_netdev(dev);
	if (err)
		goto err_eswitch;
	err = tn_wire_register(tn, pdev);
	if (err) {
		unregister_netdev(dev);
		goto err_eswitch;
	}
	pci_set_drvdata(pdev, dev);
	return 0;
err_eswitch:
	tn_eswitch_detach(tn);
err_free:
	tn->pf = NULL;
	free_netdev(dev);
	return err;
}

void tn_pf_detach(struct pci_dev *pdev)
{
	struct tn_device *tn = tn_from_pci(pdev);
	tn_eswitch_resize(tn, 0);
	pci_disable_sriov(pdev);
	unregister_netdev(tn->pf);
	tn_eswitch_detach(tn);
	tn_wire_unregister(tn);
	free_netdev(tn->pf);
	tn->pf = NULL;
}

int tn_pf_register(struct tn_device *tn)
{
	unsigned int i;

	tn_datapath_init(tn);
	for (i = 0; i < TN_MAX_VFS; i++) {
		eth_random_addr(tn->policy[i].mac);
		tn->policy[i].vlan_proto = htons(ETH_P_8021Q);
	}
	return 0;
}

void tn_pf_unregister(struct tn_device *tn)
{
	tn_datapath_cleanup(tn);
}
