// SPDX-License-Identifier: GPL-2.0-only
/* Software eswitch: real representor traffic and a bounded TC flower table. */
#include <linux/if_link.h>
#include <linux/rtnetlink.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>
#include "testnic.h"

struct tn_keys {
	struct flow_dissector_key_control control;
	struct flow_dissector_key_basic basic;
	struct flow_dissector_key_eth_addrs eth;
	struct flow_dissector_key_ipv4_addrs ipv4;
	struct flow_dissector_key_ipv6_addrs ipv6;
	struct flow_dissector_key_ports ports;
	struct flow_dissector_key_icmp icmp;
	struct flow_dissector_key_vlan vlan;
	struct flow_dissector_key_tcp tcp;
	struct flow_dissector_key_ip ip;
};
#define TN_KEY(id, member) { FLOW_DISSECTOR_KEY_##id, offsetof(struct tn_keys, member) }
static const struct flow_dissector_key keymap[] = {
	TN_KEY(CONTROL, control), TN_KEY(BASIC, basic), TN_KEY(ETH_ADDRS, eth),
	TN_KEY(IPV4_ADDRS, ipv4), TN_KEY(IPV6_ADDRS, ipv6), TN_KEY(PORTS, ports),
	TN_KEY(ICMP, icmp), TN_KEY(VLAN, vlan), TN_KEY(TCP, tcp), TN_KEY(IP, ip),
};
static const unsigned int keysizes[] = {
	sizeof_field(struct tn_keys, control), sizeof_field(struct tn_keys, basic),
	sizeof_field(struct tn_keys, eth), sizeof_field(struct tn_keys, ipv4),
	sizeof_field(struct tn_keys, ipv6), sizeof_field(struct tn_keys, ports),
	sizeof_field(struct tn_keys, icmp), sizeof_field(struct tn_keys, vlan),
	sizeof_field(struct tn_keys, tcp), sizeof_field(struct tn_keys, ip),
};
struct tn_flow {
	struct list_head list;
	unsigned long cookie;
	int source, dest;
	u32 priority;
	bool drop;
	struct tn_keys key, mask;
	u64 packets, bytes, lastused;
};

void tn_flows_flush(struct tn_device *tn)
{
	struct tn_flow *flow, *next;

	lockdep_assert_held(&tn_lock);
	list_for_each_entry_safe(flow, next, &tn->flows, list) {
		list_del(&flow->list);
		kfree(flow);
	}
	tn->flow_count = 0;
}

bool tn_offload(struct tn_device *tn, struct sk_buff *skb, int source)
{
	struct tn_keys packet = {};
	struct tn_flow *flow;
	unsigned int i;
	u8 *p = (u8 *)&packet;

	lockdep_assert_held(&tn_lock);
	if (list_empty(&tn->flows))
		return false;
	skb_reset_mac_header(skb);
	skb->protocol = eth_hdr(skb)->h_proto;
	skb_pull(skb, ETH_HLEN);
	skb_reset_network_header(skb);
	skb_flow_dissect(skb, &tn->dissector, &packet, 0);
	skb_push(skb, ETH_HLEN);
	list_for_each_entry(flow, &tn->flows, list) {
		u8 *key = (u8 *)&flow->key, *mask = (u8 *)&flow->mask;

		if (flow->source != source)
			continue;
		for (i = 0; i < sizeof(packet); i++)
			if ((p[i] ^ key[i]) & mask[i])
				break;
		if (i != sizeof(packet))
			continue;
		flow->packets++;
		flow->bytes += skb->len;
		flow->lastused = jiffies;
		if (flow->drop)
			kfree_skb(skb);
		else if (flow->dest >= 0)
			tn_deliver(tn, skb, flow->dest);
		else
			tn_inject(tn->wire, skb);
		return true;
	}
	return false;
}

static struct tn_flow *find_flow(struct tn_device *tn, unsigned long cookie, int source)
{
	struct tn_flow *flow;

	list_for_each_entry(flow, &tn->flows, list)
		if (flow->cookie == cookie && flow->source == source)
			return flow;
	return NULL;
}

static int flower(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	struct net_device *dev = cb_priv;
	struct tn_device *tn = tn_from_netdev(dev);
	struct tn_netdev *priv = netdev_priv(dev);
	struct flow_cls_offload *cls = type_data;
	struct flow_action_entry *action;
	struct tn_flow *flow, *old, *cursor;
	struct flow_rule *rule;
	unsigned long allowed = 0;
	unsigned int i;
	int err = 0, dest = TN_UPLINK;
	bool drop = false, found = false;

	if (type != TC_SETUP_CLSFLOWER || cls->common.chain_index)
		return -EOPNOTSUPP;
	mutex_lock(&tn_lock);
	old = find_flow(tn, cls->cookie, priv->port);
	switch (cls->command) {
	case FLOW_CLS_DESTROY:
		if (old) {
			list_del(&old->list);
			kfree(old);
			tn->flow_count--;
		}
		goto out;
	case FLOW_CLS_STATS:
		if (old) {
			flow_stats_update(&cls->stats, old->bytes, old->packets, 0,
					  old->lastused, FLOW_ACTION_HW_STATS_DELAYED);
			old->bytes = old->packets = 0;
		}
		goto out;
	case FLOW_CLS_REPLACE:
		break;
	default:
		err = -EOPNOTSUPP;
		goto out;
	}
	if (!tn->switchdev || (!old && tn->flow_count >= 1024)) {
		err = -ENOSPC;
		goto out;
	}
	rule = flow_cls_offload_flow_rule(cls);
	for (i = 0; i < ARRAY_SIZE(keymap); i++)
		allowed |= BIT(keymap[i].key_id);
	if (rule->match.dissector->used_keys & ~allowed ||
	    rule->action.num_entries != 1) {
		err = -EOPNOTSUPP;
		goto out;
	}
	action = &rule->action.entries[0];
	if (action->id == FLOW_ACTION_DROP) {
		drop = true;
	} else if (action->id == FLOW_ACTION_REDIRECT) {
		if (action->dev == tn->pf) {
			found = true;
		} else {
			for (i = 0; i < tn_num_vfs; i++)
				if (action->dev == tn->reps[i]) {
					dest = i;
					found = true;
					break;
				}
		}
		if (!found) {
			err = -EOPNOTSUPP;
			goto out;
		}
	} else {
		err = -EOPNOTSUPP;
		goto out;
	}
	flow = kzalloc(sizeof(*flow), GFP_KERNEL);
	if (!flow) {
		err = -ENOMEM;
		goto out;
	}
	flow->cookie = cls->cookie;
	flow->source = priv->port;
	flow->dest = dest;
	flow->drop = drop;
	flow->priority = cls->common.prio;
	for (i = 0; i < ARRAY_SIZE(keymap); i++) {
		unsigned int id = keymap[i].key_id, offset = keymap[i].offset;

		if (!flow_rule_match_key(rule, id))
			continue;
		memcpy((u8 *)&flow->key + offset,
		       skb_flow_dissector_target(rule->match.dissector, id, rule->match.key),
		       keysizes[i]);
		memcpy((u8 *)&flow->mask + offset,
		       skb_flow_dissector_target(rule->match.dissector, id, rule->match.mask),
		       keysizes[i]);
	}
	if (old) {
		list_del(&old->list);
		kfree(old);
		tn->flow_count--;
	}
	/* Lower classifier priorities must win regardless of installation order. */
	list_for_each_entry(cursor, &tn->flows, list)
		if (flow->priority < cursor->priority) {
			list_add_tail(&flow->list, &cursor->list);
			goto added;
		}
	list_add_tail(&flow->list, &tn->flows);
 added:
	tn->flow_count++;
 out:
	mutex_unlock(&tn_lock);
	return err;
}

int tn_setup_tc(struct net_device *dev, enum tc_setup_type type, void *data)
{
	struct tn_device *tn = tn_from_netdev(dev);
	if (type != TC_SETUP_BLOCK)
		return -EOPNOTSUPP;
	return flow_block_cb_setup_simple(data, &tn->blocks, flower, dev, dev, true);
}

static int rep_open(struct net_device *dev)
{
	netif_carrier_on(dev);
	netif_start_queue(dev);
	return 0;
}
static int rep_stop(struct net_device *dev)
{
	netif_stop_queue(dev);
	netif_carrier_off(dev);
	return 0;
}
static const struct net_device_ops rep_ops = {
	.ndo_open = rep_open, .ndo_stop = rep_stop, .ndo_start_xmit = tn_xmit,
	.ndo_set_mac_address = eth_mac_addr, .ndo_setup_tc = tn_setup_tc,
};

static void port_eth_set(struct devlink_port *port, struct net_device *dev)
{
#ifdef TN_DEVLINK_ETH_NO_DEV
	devlink_port_type_eth_set(port);
#else
	devlink_port_type_eth_set(port, dev);
#endif
}

/* Caller holds devlink instance lock, never tn_lock across netdev operations. */
static int resize_reps(struct tn_device *tn, unsigned int count)
{
	unsigned int i;
	int err = 0;

	for (i = 0; i < TN_MAX_VFS; i++) {
		struct net_device *dev = tn->reps[i];
		struct tn_netdev *priv;

		if (dev && i >= count) {
			priv = netdev_priv(dev);
			mutex_lock(&tn_lock);
			tn_flows_flush(tn);
			tn->reps[i] = NULL;
			mutex_unlock(&tn_lock);
			unregister_netdev(dev);
			devlink_port_type_clear(&priv->dlport);
			devl_port_unregister(&priv->dlport);
			devlink_port_fini(&priv->dlport);
			free_netdev(dev);
		} else if (!dev && i < count) {
			dev = alloc_etherdev(sizeof(*priv));
			if (!dev) {
				err = -ENOMEM;
				break;
			}
			priv = netdev_priv(dev);
			priv->tn = tn;
			priv->port = i;
			if (tn->index)
				snprintf(dev->name, IFNAMSIZ, "sriov%crep%u", '0' + tn->index, i);
			else
				snprintf(dev->name, IFNAMSIZ, "sriovrep%u", i);
			dev->netdev_ops = &rep_ops;
			dev->min_mtu = ETH_MIN_MTU;
			dev->max_mtu = 9000;
			tn_pin_netns(dev);
			dev->features |= NETIF_F_HW_TC;
			dev->hw_features |= NETIF_F_HW_TC;
			eth_hw_addr_random(dev);
			SET_NETDEV_DEV(dev, tn->pf->dev.parent);
			devlink_port_init(tn->devlink, &priv->dlport);
			devlink_port_attrs_pci_vf_set(&priv->dlport, 0, 0, i, false);
			err = devl_port_register(tn->devlink, &priv->dlport, i + 1);
			if (err) {
				devlink_port_fini(&priv->dlport);
				free_netdev(dev);
				break;
			}
			SET_NETDEV_DEVLINK_PORT(dev, &priv->dlport);
			err = register_netdev(dev);
			if (err) {
				devl_port_unregister(&priv->dlport);
				devlink_port_fini(&priv->dlport);
				free_netdev(dev);
				break;
			}
			port_eth_set(&priv->dlport, dev);
			mutex_lock(&tn_lock);
			tn->reps[i] = dev;
			mutex_unlock(&tn_lock);
		}
	}
	return err;
}

int tn_eswitch_resize(struct tn_device *tn, unsigned int count)
{
	int err;

	devl_lock(tn->devlink);
	err = resize_reps(tn, tn->switchdev ? count : 0);
	if (err)
		resize_reps(tn, 0);
	devl_unlock(tn->devlink);
	return err;
}

static int mode_get(struct devlink *devlink, u16 *mode)
{
	struct tn_device *tn = *(struct tn_device **)devlink_priv(devlink);

	*mode = READ_ONCE(tn->switchdev) ? DEVLINK_ESWITCH_MODE_SWITCHDEV : DEVLINK_ESWITCH_MODE_LEGACY;
	return 0;
}
static int mode_set(struct devlink *devlink, u16 mode, struct netlink_ext_ack *extack)
{
	struct tn_device *tn = *(struct tn_device **)devlink_priv(devlink);
	bool enable = mode == DEVLINK_ESWITCH_MODE_SWITCHDEV;
	int err;

	if (!enable && mode != DEVLINK_ESWITCH_MODE_LEGACY)
		return -EOPNOTSUPP;
	if (enable == tn->switchdev)
		return 0;
	err = resize_reps(tn, enable ? pci_num_vf(to_pci_dev(tn->pf->dev.parent)) : 0);
	if (err) {
		resize_reps(tn, 0);
		return err;
	}
	mutex_lock(&tn_lock);
	tn_flows_flush(tn);
	tn->switchdev = enable;
	mutex_unlock(&tn_lock);
	return 0;
}
static const struct devlink_ops dl_ops = {
	.eswitch_mode_get = mode_get, .eswitch_mode_set = mode_set,
};

int tn_eswitch_attach(struct tn_device *tn, struct pci_dev *pdev)
{
	struct tn_netdev *priv = netdev_priv(tn->pf);
	struct devlink_port_attrs attrs = { .flavour = DEVLINK_PORT_FLAVOUR_PHYSICAL };
	int err;

	skb_flow_dissector_init(&tn->dissector, keymap, ARRAY_SIZE(keymap));
	tn->devlink = devlink_alloc(&dl_ops, sizeof(struct tn_device *), &pdev->dev);
	if (!tn->devlink)
		return -ENOMEM;
	*(struct tn_device **)devlink_priv(tn->devlink) = tn;
	INIT_LIST_HEAD(&tn->blocks);
	INIT_LIST_HEAD(&tn->flows);
	devlink_register(tn->devlink);
	devl_lock(tn->devlink);
	devlink_port_init(tn->devlink, &priv->dlport);
	attrs.switch_id.id_len = 4;
	memcpy(attrs.switch_id.id, "snic", 4);
	attrs.switch_id.id[3] += tn->index;
	devlink_port_attrs_set(&priv->dlport, &attrs);
	err = devl_port_register(tn->devlink, &priv->dlport, 0);
	devl_unlock(tn->devlink);
	if (err) {
		devlink_port_fini(&priv->dlport);
		devlink_unregister(tn->devlink);
		devlink_free(tn->devlink);
		tn->devlink = NULL;
		return err;
	}
	SET_NETDEV_DEVLINK_PORT(tn->pf, &priv->dlport);
	return 0;
}

void tn_eswitch_detach(struct tn_device *tn)
{
	struct tn_netdev *priv = netdev_priv(tn->pf);

	devl_lock(tn->devlink);
	resize_reps(tn, 0);
	devlink_port_type_clear(&priv->dlport);
	devl_port_unregister(&priv->dlport);
	devlink_port_fini(&priv->dlport);
	devl_unlock(tn->devlink);
	devlink_unregister(tn->devlink);
	devlink_free(tn->devlink);
	tn->devlink = NULL;
}
