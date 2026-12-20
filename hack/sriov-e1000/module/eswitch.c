// SPDX-License-Identifier: GPL-2.0-only
/* Software eswitch: real representor traffic and a bounded TC flower table. */
#include <linux/if_link.h>
#include <linux/rtnetlink.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>
#include "testnic.h"

struct devlink *tn_devlink;
struct net_device *tn_reps[TN_MAX_VFS];
bool tn_switchdev;
static LIST_HEAD(blocks);
static LIST_HEAD(flows);
static unsigned int flow_count;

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
static struct flow_dissector dissector;
struct tn_flow {
	struct list_head list;
	unsigned long cookie;
	int source, dest;
	u32 priority;
	bool drop;
	struct tn_keys key, mask;
	u64 packets, bytes, lastused;
};

void tn_flows_flush(void)
{
	struct tn_flow *flow, *next;

	lockdep_assert_held(&tn_lock);
	list_for_each_entry_safe(flow, next, &flows, list) {
		list_del(&flow->list);
		kfree(flow);
	}
	flow_count = 0;
}

bool tn_offload(struct sk_buff *skb, int source)
{
	struct tn_keys packet = {};
	struct tn_flow *flow;
	unsigned int i;
	u8 *p = (u8 *)&packet;

	lockdep_assert_held(&tn_lock);
	if (list_empty(&flows))
		return false;
	skb_reset_mac_header(skb);
	skb->protocol = eth_hdr(skb)->h_proto;
	skb_pull(skb, ETH_HLEN);
	skb_reset_network_header(skb);
	skb_flow_dissect(skb, &dissector, &packet, 0);
	skb_push(skb, ETH_HLEN);
	list_for_each_entry(flow, &flows, list) {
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
			tn_deliver(skb, flow->dest);
		else
			tn_inject(tn_wire, skb);
		return true;
	}
	return false;
}

static struct tn_flow *find_flow(unsigned long cookie, int source)
{
	struct tn_flow *flow;

	list_for_each_entry(flow, &flows, list)
		if (flow->cookie == cookie && flow->source == source)
			return flow;
	return NULL;
}

static int flower(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	struct net_device *dev = cb_priv;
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
	old = find_flow(cls->cookie, priv->port);
	switch (cls->command) {
	case FLOW_CLS_DESTROY:
		if (old) {
			list_del(&old->list);
			kfree(old);
			flow_count--;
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
	if (!tn_switchdev || (!old && flow_count >= 1024)) {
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
		if (action->dev == tn_pf) {
			found = true;
		} else {
			for (i = 0; i < tn_num_vfs; i++)
				if (action->dev == tn_reps[i]) {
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
		flow_count--;
	}
	/* Lower classifier priorities must win regardless of installation order. */
	list_for_each_entry(cursor, &flows, list)
		if (flow->priority < cursor->priority) {
			list_add_tail(&flow->list, &cursor->list);
			goto added;
		}
	list_add_tail(&flow->list, &flows);
 added:
	flow_count++;
 out:
	mutex_unlock(&tn_lock);
	return err;
}

int tn_setup_tc(struct net_device *dev, enum tc_setup_type type, void *data)
{
	if (type != TC_SETUP_BLOCK)
		return -EOPNOTSUPP;
	return flow_block_cb_setup_simple(data, &blocks, flower, dev, dev, true);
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
static int resize_reps(unsigned int count)
{
	unsigned int i;
	int err = 0;

	for (i = 0; i < TN_MAX_VFS; i++) {
		struct net_device *dev = tn_reps[i];
		struct tn_netdev *priv;

		if (dev && i >= count) {
			priv = netdev_priv(dev);
			mutex_lock(&tn_lock);
			tn_flows_flush();
			tn_reps[i] = NULL;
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
			priv->port = i;
			snprintf(dev->name, IFNAMSIZ, "sriovrep%u", i);
			dev->netdev_ops = &rep_ops;
			dev->min_mtu = ETH_MIN_MTU;
			dev->max_mtu = 9000;
			tn_pin_netns(dev);
			dev->features |= NETIF_F_HW_TC;
			dev->hw_features |= NETIF_F_HW_TC;
			eth_hw_addr_random(dev);
			SET_NETDEV_DEV(dev, tn_pf->dev.parent);
			devlink_port_init(tn_devlink, &priv->dlport);
			devlink_port_attrs_pci_vf_set(&priv->dlport, 0, 0, i, false);
			err = devl_port_register(tn_devlink, &priv->dlport, i + 1);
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
			tn_reps[i] = dev;
			mutex_unlock(&tn_lock);
		}
	}
	return err;
}

int tn_eswitch_resize(unsigned int count)
{
	int err;

	devl_lock(tn_devlink);
	err = resize_reps(tn_switchdev ? count : 0);
	if (err)
		resize_reps(0);
	devl_unlock(tn_devlink);
	return err;
}

static int mode_get(struct devlink *devlink, u16 *mode)
{
	*mode = READ_ONCE(tn_switchdev) ? DEVLINK_ESWITCH_MODE_SWITCHDEV : DEVLINK_ESWITCH_MODE_LEGACY;
	return 0;
}
static int mode_set(struct devlink *devlink, u16 mode, struct netlink_ext_ack *extack)
{
	bool enable = mode == DEVLINK_ESWITCH_MODE_SWITCHDEV;
	int err;

	if (!enable && mode != DEVLINK_ESWITCH_MODE_LEGACY)
		return -EOPNOTSUPP;
	if (enable == tn_switchdev)
		return 0;
	err = resize_reps(enable ? pci_num_vf(to_pci_dev(tn_pf->dev.parent)) : 0);
	if (err) {
		resize_reps(0);
		return err;
	}
	mutex_lock(&tn_lock);
	tn_flows_flush();
	tn_switchdev = enable;
	mutex_unlock(&tn_lock);
	return 0;
}
static const struct devlink_ops dl_ops = {
	.eswitch_mode_get = mode_get, .eswitch_mode_set = mode_set,
};

int tn_eswitch_attach(struct pci_dev *pdev)
{
	struct tn_netdev *priv = netdev_priv(tn_pf);
	struct devlink_port_attrs attrs = { .flavour = DEVLINK_PORT_FLAVOUR_PHYSICAL };
	int err;

	skb_flow_dissector_init(&dissector, keymap, ARRAY_SIZE(keymap));
	tn_devlink = devlink_alloc(&dl_ops, 0, &pdev->dev);
	if (!tn_devlink)
		return -ENOMEM;
	devlink_register(tn_devlink);
	devl_lock(tn_devlink);
	devlink_port_init(tn_devlink, &priv->dlport);
	attrs.switch_id.id_len = 4;
	memcpy(attrs.switch_id.id, "snic", 4);
	devlink_port_attrs_set(&priv->dlport, &attrs);
	err = devl_port_register(tn_devlink, &priv->dlport, 0);
	devl_unlock(tn_devlink);
	if (err) {
		devlink_port_fini(&priv->dlport);
		devlink_unregister(tn_devlink);
		devlink_free(tn_devlink);
		tn_devlink = NULL;
		return err;
	}
	SET_NETDEV_DEVLINK_PORT(tn_pf, &priv->dlport);
	return 0;
}

void tn_eswitch_detach(void)
{
	struct tn_netdev *priv = netdev_priv(tn_pf);

	devl_lock(tn_devlink);
	resize_reps(0);
	devlink_port_type_clear(&priv->dlport);
	devl_port_unregister(&priv->dlport);
	devlink_port_fini(&priv->dlport);
	devl_unlock(tn_devlink);
	devlink_unregister(tn_devlink);
	devlink_free(tn_devlink);
	tn_devlink = NULL;
}
