// SPDX-License-Identifier: GPL-2.0-only
/* Host VF netdevices and a queued software datapath. No physical DMA. */
#include <linux/if_link.h>
#include <linux/if_vlan.h>
#include <linux/module.h>
#include "testnic.h"

struct tn_packet { int port; bool representor; };

void tn_inject(struct net_device *dev, struct sk_buff *skb)
{
	if (!dev || !netif_running(dev)) {
		kfree_skb(skb);
		return;
	}
	skb_scrub_packet(skb, true);
	skb->dev = dev;
	skb->ip_summed = CHECKSUM_NONE;
	skb->protocol = eth_type_trans(skb, dev);
	dev->stats.rx_packets++;
	dev->stats.rx_bytes += skb->len + ETH_HLEN;
	netif_rx(skb);
}

void tn_deliver(struct tn_device *tn, struct sk_buff *skb, int dest)
{
	struct net_device *dev = tn->netvfs[dest];

	lockdep_assert_held(&tn_lock);
	if (tn->policy[dest].link_state == IFLA_VF_LINK_STATE_DISABLE) {
		kfree_skb(skb);
		return;
	}
	if (dev)
		tn_inject(dev, skb);
	else
		tn_vfio_receive(tn, skb, dest);
}

static void legacy_receive(struct tn_device *tn, struct sk_buff *skb, int source, u16 vlan)
{
	unsigned int i;

	for (i = 0; i < tn_num_vfs; i++) {
		struct net_device *dev = tn->netvfs[i];
		struct sk_buff *copy;

		if (i == source || tn->policy[i].vlan != vlan)
			continue;
		if (dev && !is_multicast_ether_addr(skb->data) &&
		    !(dev->flags & IFF_PROMISC) &&
		    !ether_addr_equal(skb->data, dev->dev_addr))
			continue;
		copy = skb_copy(skb, GFP_KERNEL);
		if (copy)
			tn_deliver(tn, copy, i);
	}
}

void tn_switch(struct tn_device *tn, struct sk_buff *skb, int source, u16 vlan)
{
	lockdep_assert_held(&tn_lock);
	if (skb->len < ETH_HLEN)
		goto drop;
	if (source >= 0) {
		if (tn->policy[source].link_state == IFLA_VF_LINK_STATE_DISABLE ||
		    (tn->policy[source].spoofchk &&
		     !ether_addr_equal(skb->data + ETH_ALEN, tn->policy[source].mac)))
			goto drop;
	}
	if (tn->switchdev) {
		/* TC rules execute here; misses go through OVS on the representor. */
		if (tn_offload(tn, skb, source))
			return;
		tn_inject(source >= 0 ? tn->reps[source] : tn->pf, skb);
		return;
	}
	legacy_receive(tn, skb, source, vlan);
	if (source != TN_UPLINK) {
		u8 qos = source >= 0 ? tn->policy[source].qos : 0;
		__be16 proto = source >= 0 ? tn->policy[source].vlan_proto : htons(ETH_P_8021Q);

		if ((vlan || qos) && skb_vlan_push(skb, proto, vlan | (qos << VLAN_PRIO_SHIFT)))
			goto drop;
		tn_inject(tn->wire, skb);
		return;
	}
 drop:
	kfree_skb(skb);
}

static void process_tx(struct work_struct *work)
{
	struct tn_device *tn = container_of(work, struct tn_device, txwork);
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&tn->txq))) {
		struct tn_packet packet = *(struct tn_packet *)skb->cb;
		u16 vlan = 0;

		mutex_lock(&tn_lock);
		if (packet.representor) {
			if (packet.port >= 0)
				tn_deliver(tn, skb, packet.port);
			else
				tn_inject(tn->wire, skb);
			goto next;
		}
		if (packet.port >= 0) {
			vlan = tn->policy[packet.port].vlan;
			if (vlan && eth_type_vlan(eth_hdr(skb)->h_proto))
				goto drop;
		} else if (!tn->switchdev && eth_type_vlan(eth_hdr(skb)->h_proto)) {
			if (skb->len < VLAN_ETH_HLEN)
				goto drop;
			vlan = ntohs(vlan_eth_hdr(skb)->h_vlan_TCI) & VLAN_VID_MASK;
			if (skb_vlan_pop(skb))
				goto drop;
		}
		tn_switch(tn, skb, packet.port, vlan);
		goto next;
 drop:
		kfree_skb(skb);
 next:
		mutex_unlock(&tn_lock);
		cond_resched();
	}
}

netdev_tx_t tn_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct tn_device *tn = tn_from_netdev(dev);
	struct tn_netdev *priv = netdev_priv(dev);
	struct tn_packet *packet = (void *)skb->cb;

	if (skb_queue_len(&tn->txq) >= 1024 || skb->len > TN_MAX_FRAME ||
	    skb_linearize(skb) ||
	    (skb->ip_summed == CHECKSUM_PARTIAL && skb_checksum_help(skb))) {
		dev->stats.tx_dropped++;
		dev_kfree_skb(skb);
		return NETDEV_TX_OK;
	}
	skb_reset_mac_header(skb);
	packet->port = priv->port;
	packet->representor = dev == tn->pf ||
		(priv->port >= 0 && dev == READ_ONCE(tn->reps[priv->port]));
	if (dev == tn->wire)
		packet->port = TN_UPLINK;
	dev->stats.tx_packets++;
	dev->stats.tx_bytes += skb->len;
	skb_queue_tail(&tn->txq, skb);
	schedule_work(&tn->txwork);
	return NETDEV_TX_OK;
}

static int open_netdev(struct net_device *dev)
{
	struct tn_device *tn = tn_from_netdev(dev);
	struct tn_netdev *priv = netdev_priv(dev);

	if (priv->port < 0 ||
	    READ_ONCE(tn->policy[priv->port].link_state) != IFLA_VF_LINK_STATE_DISABLE)
		netif_carrier_on(dev);
	netif_start_queue(dev);
	return 0;
}

static int stop_netdev(struct net_device *dev)
{
	netif_stop_queue(dev);
	netif_carrier_off(dev);
	return 0;
}

static const struct net_device_ops native_ops = {
	.ndo_open = open_netdev, .ndo_stop = stop_netdev,
	.ndo_start_xmit = tn_xmit, .ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static int probe_netvf(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct tn_device *tn = tn_from_pci(pdev);
	struct net_device *dev;
	struct tn_netdev *priv;
	int index = pci_iov_vf_id(pdev), err;

	if (!tn || !pdev->is_virtfn ||
	    index < 0 || index >= tn_num_vfs)
		return -ENODEV;
	dev = alloc_etherdev(sizeof(*priv));
	if (!dev)
		return -ENOMEM;
	priv = netdev_priv(dev);
	priv->tn = tn;
	priv->port = index;
	SET_NETDEV_DEV(dev, &pdev->dev);
	set_dev_node(&pdev->dev, dev_to_node(&pdev->physfn->dev));
	dev->netdev_ops = &native_ops;
	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = 9000;
	mutex_lock(&tn_lock);
	eth_hw_addr_set(dev, tn->policy[index].mac);
	mutex_unlock(&tn_lock);
	err = register_netdev(dev);
	if (err) {
		free_netdev(dev);
		return err;
	}
	mutex_lock(&tn_lock);
	tn->netvfs[index] = dev;
	mutex_unlock(&tn_lock);
	pci_set_drvdata(pdev, dev);
	return 0;
}

static void remove_netvf(struct pci_dev *pdev)
{
	struct tn_device *tn = tn_from_pci(pdev);
	struct net_device *dev = pci_get_drvdata(pdev);
	struct tn_netdev *priv = netdev_priv(dev);

	mutex_lock(&tn_lock);
	tn->netvfs[priv->port] = NULL;
	mutex_unlock(&tn_lock);
	unregister_netdev(dev);
	tn_datapath_flush(tn);
	free_netdev(dev);
}

static const struct pci_device_id netvf_ids[] = {
	{ PCI_DEVICE(TN_VENDOR, TN_VF_ID) }, { }
};
MODULE_DEVICE_TABLE(pci, netvf_ids);
static struct pci_driver netvf_driver = {
	.name = "kubevirtci-e1000-vf", .id_table = netvf_ids,
	.probe = probe_netvf, .remove = remove_netvf,
};

int tn_netdev_register(void) { return pci_register_driver(&netvf_driver); }
void tn_netdev_unregister(void) { pci_unregister_driver(&netvf_driver); }

int tn_wire_register(struct tn_device *tn, struct pci_dev *pdev)
{
	struct net_device *dev;
	struct tn_netdev *priv;
	int err;

	dev = alloc_netdev(sizeof(*priv), "sriovwire%d", NET_NAME_USER, ether_setup);
	if (!dev)
		return -ENOMEM;
	priv = netdev_priv(dev);
	priv->tn = tn;
	priv->port = TN_WIRE;
	snprintf(dev->name, IFNAMSIZ, "sriovwire%u", tn->index);
	tn_pin_netns(dev);
	/* Do not parent this transport netdev to the PCI PF: discovery must see
	 * exactly one PF netdev under the PCI device's net/ directory.
	 */
	dev->netdev_ops = &native_ops;
	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = 9000;
	eth_hw_addr_random(dev);
	err = register_netdev(dev);
	if (err) {
		free_netdev(dev);
		return err;
	}
	tn->wire = dev;
	return 0;
}

void tn_wire_unregister(struct tn_device *tn)
{
	struct net_device *dev;

	mutex_lock(&tn_lock);
	dev = tn->wire;
	tn->wire = NULL;
	mutex_unlock(&tn_lock);
	unregister_netdev(dev);
	tn_datapath_flush(tn);
	free_netdev(dev);
}

void tn_datapath_init(struct tn_device *tn)
{
	skb_queue_head_init(&tn->txq);
	INIT_WORK(&tn->txwork, process_tx);
}
void tn_datapath_flush(struct tn_device *tn) { flush_work(&tn->txwork); }
void tn_datapath_cleanup(struct tn_device *tn)
{
	cancel_work_sync(&tn->txwork);
	skb_queue_purge(&tn->txq);
}
