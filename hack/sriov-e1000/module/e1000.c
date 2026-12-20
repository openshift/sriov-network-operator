// SPDX-License-Identifier: LGPL-2.1-or-later
/* Microwire EEPROM state handling adapted from QEMU hw/net/e1000.c
 * (LGPL-2.1-or-later), originally by Nir Peleg, Tutis Systems Ltd.:
 * Copyright (c) 2008 Qumranet
 * Copyright (c) 2007 Dan Aloni
 * Copyright (c) 2004 Antony T Curtis
 */
/* Minimal 82540EM programming interface for the stock Linux e1000 driver.
 * Register/descriptor layout: Intel 8254x software developer's manual.
 * The serial EEPROM interface follows the Microwire READ protocol. This
 * emulates the guest interface, not Intel SR-IOV hardware (82540 has no IOV).
 */
#include <linux/if_link.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/tcp.h>
#include <net/checksum.h>
#include <net/gso.h>
#include "testnic.h"

#define CTRL 0x0000
#define STATUS 0x0008
#define EECD 0x0010
#define EERD 0x0014
#define MDIC 0x0020
#define ICR 0x00c0
#define ICS 0x00c8
#define IMS 0x00d0
#define IMC 0x00d8
#define RCTL 0x0100
#define TCTL 0x0400
#define RDBAL 0x2800
#define RDLEN 0x2808
#define RDH 0x2810
#define RDT 0x2818
#define TDBAL 0x3800
#define TDLEN 0x3808
#define TDH 0x3810
#define TDT 0x3818
#define RAL 0x5400
#define RAH 0x5404
#define REG(vf, r) ((vf)->regs[(r) / 4])
#define IRQ_TXDW BIT(0)
#define IRQ_RXT0 BIT(7)
#define DESC_SIZE 16
#define WORK_BUDGET 256

static bool link_up(struct tn_vf *vf)
{
	return tn_policy[vf->index].link_state != IFLA_VF_LINK_STATE_DISABLE;
}

static void init_eeprom(struct tn_vf *vf)
{
	u8 *mac = tn_policy[vf->index].mac;
	u16 sum = 0;
	unsigned int i;

	memset(vf->eeprom, 0, sizeof(vf->eeprom));
	for (i = 0; i < 3; i++)
		vf->eeprom[i] = get_unaligned_le16(mac + i * 2);
	vf->eeprom[0xa] = 0x6403;
	vf->eeprom[0xb] = 0x100e;
	vf->eeprom[0xc] = PCI_VENDOR_ID_INTEL;
	vf->eeprom[0xd] = 0x100e;
	vf->eeprom[0xe] = PCI_VENDOR_ID_INTEL;
	vf->eeprom[0xf] = 0x3040;
	vf->eeprom[0x12] = 0x7e14;
	for (i = 0; i < 63; i++)
		sum += vf->eeprom[i];
	vf->eeprom[63] = 0xbaba - sum;
}

void tn_reset(struct tn_vf *vf)
{
	u8 *mac = tn_policy[vf->index].mac;

	lockdep_assert_held(&tn_lock);
	memset(vf->regs, 0, sizeof(vf->regs));
	memset(vf->phy, 0, sizeof(vf->phy));
	memset(vf->context, 0, sizeof(vf->context));
	REG(vf, CTRL) = 0x00140240;
	REG(vf, STATUS) = 0x80080783;
	REG(vf, 0x1000) = 0x00100030; /* PBA */
	REG(vf, 0x0e00) = 0x602; /* LEDCTL */
	REG(vf, RAL) = get_unaligned_le32(mac);
	REG(vf, RAH) = get_unaligned_le16(mac + 4) | BIT(31);
	vf->phy[0] = 0x1140; /* 1000/full/autoneg */
	vf->phy[1] = 0x796d; /* link up, autoneg complete */
	vf->phy[2] = 0x0141;
	vf->phy[3] = 0x0c20; /* M88E1011 */
	vf->phy[4] = 0x0de1;
	vf->phy[5] = 0x01e1;
	vf->phy[9] = 0x0e00;
	vf->phy[10] = 0x3c00;
	vf->phy[16] = 0x0360;
	vf->phy[17] = 0xac00;
	vf->phy[20] = 0x0d60;
	vf->ee_pins = 0;
	vf->ee_bits = 0;
	vf->ee_output = 0;
	vf->ee_reading = false;
	vf->tx_len = 0;
	vf->io_addr = 0;
	skb_queue_purge(&vf->rxq);
	init_eeprom(vf);
}

static void eecd_write(struct tn_vf *vf, u32 value)
{
	u32 old = vf->ee_pins;

	vf->ee_pins = value & (BIT(0) | BIT(1) | BIT(2) | BIT(6));
	if (!(value & BIT(1)))
		return;
	if (!(old & BIT(1))) {
		vf->ee_bits = 0;
		vf->ee_command = 0;
		vf->ee_reading = false;
	}
	if (!((old ^ value) & BIT(0)))
		return;
	if (!(value & BIT(0))) {
		if (vf->ee_reading)
			vf->ee_output = (vf->ee_output + 1) & 1023;
		return;
	}
	if (vf->ee_reading)
		return;
	vf->ee_command = (vf->ee_command << 1) | !!(value & BIT(2));
	if (++vf->ee_bits == 9) {
		vf->ee_reading = (vf->ee_command >> 6) == 6;
		vf->ee_output = ((vf->ee_command & 63) * 16 - 1) & 1023;
	}
}

u32 tn_reg_read(struct tn_vf *vf, u32 reg)
{
	u32 value;

	lockdep_assert_held(&tn_lock);
	switch (reg) {
	case STATUS:
		return (REG(vf, STATUS) & ~BIT(1)) | (link_up(vf) ? BIT(1) : 0);
	case EECD:
		value = vf->ee_pins | BIT(7) | BIT(8); /* grant, present */
		if (!vf->ee_reading || (vf->eeprom[vf->ee_output / 16] &
					BIT(15 - vf->ee_output % 16)))
			value |= BIT(3);
		return value;
	case ICR:
		value = REG(vf, ICR);
		REG(vf, ICR) = 0;
		return value;
	default:
		value = REG(vf, reg);
		/* Statistics registers are read-to-clear on 82540. */
		if (reg >= 0x4000 && reg <= 0x40fc)
			REG(vf, reg) = 0;
		return value;
	}
}

void tn_reg_write(struct tn_vf *vf, u32 reg, u32 value)
{
	unsigned int phy_reg;

	lockdep_assert_held(&tn_lock);
	switch (reg) {
	case CTRL:
		if (value & BIT(26))
			tn_reset(vf);
		REG(vf, CTRL) = value & ~(BIT(26) | BIT(31));
		break;
	case EECD:
		eecd_write(vf, value);
		break;
	case EERD:
		REG(vf, EERD) = (value & 0xff00) | BIT(4) |
			((u32)vf->eeprom[(value >> 8) & 63] << 16);
		break;
	case MDIC:
		phy_reg = (value >> 16) & 31;
		if (value & BIT(27)) { /* MDIC_OP_READ; bit 26 is OP_WRITE. */
			u16 data = vf->phy[phy_reg];

			if (phy_reg == 1 && !link_up(vf))
				data &= ~BIT(2);
			REG(vf, MDIC) = (value & ~0xffffU) | data | BIT(28);
		} else {
			if (phy_reg != 1 && phy_reg != 2 && phy_reg != 3 && phy_reg != 17)
				vf->phy[phy_reg] = value & (phy_reg ? 0xffff : ~BIT(15));
			REG(vf, MDIC) = value | BIT(28);
		}
		break;
	case ICR:
		REG(vf, ICR) &= ~value;
		break;
	case ICS:
		REG(vf, ICR) |= value;
		tn_irq(vf);
		break;
	case IMS:
		REG(vf, IMS) |= value;
		tn_irq(vf);
		break;
	case IMC:
		REG(vf, IMS) &= ~value;
		break;
	case STATUS:
		break;
	default:
		REG(vf, reg) = value;
		break;
	}
	if (vf->opened && (reg == TDT || reg == TCTL || reg == RDT || reg == RCTL))
		schedule_work(&vf->work);
}

static bool dma_enabled(struct tn_vf *vf)
{
	return vf->opened && link_up(vf) &&
		(get_unaligned_le16(vf->config + PCI_COMMAND) & PCI_COMMAND_MASTER);
}

static int dma(struct tn_vf *vf, u64 addr, void *data, size_t length, bool write)
{
	if (!dma_enabled(vf) || !length || addr + length < addr)
		return -EINVAL;
	{
		int err = vfio_dma_rw(&vf->vdev, addr, data, length, write);

		if (err)
			pr_debug("testnic VF%u DMA %s %#llx len=%zu err=%d\n",
				 vf->index, write ? "write" : "read", addr, length, err);
		return err;
	}
}

/* Both rings use 16-byte descriptors, with a maximum of 4096 entries. */
static unsigned int ring_count(struct tn_vf *vf, u32 base)
{
	u32 length = REG(vf, base + 8);

	if (length < 128 || length > 65536 || length & 127 || REG(vf, base) & 15)
		return 0;
	return length / DESC_SIZE;
}

static u64 ring_addr(struct tn_vf *vf, u32 base, u32 head)
{
	return ((u64)REG(vf, base + 4) << 32 | REG(vf, base)) + head * DESC_SIZE;
}

/* Caller holds tn_lock. Incoming frames here have no administrative tag. */
void tn_switch(struct sk_buff *skb, int source, u16 vlan)
{
	unsigned int i;

	lockdep_assert_held(&tn_lock);
	for (i = 0; i < tn_num_vfs; i++) {
		struct tn_vf *peer = tn_vfs[i];
		struct sk_buff *copy;
		u8 mac[ETH_ALEN];

		if (!peer || i == source || !dma_enabled(peer) ||
		    tn_policy[i].vlan != vlan || !(REG(peer, RCTL) & BIT(1)) ||
		    skb_queue_len(&peer->rxq) >= 256)
			continue;
		put_unaligned_le32(REG(peer, RAL), mac);
		put_unaligned_le16(REG(peer, RAH), mac + 4);
		if (!is_multicast_ether_addr(skb->data) &&
		    !(REG(peer, RCTL) & BIT(3)) &&
		    !ether_addr_equal(skb->data, mac))
			continue;
		copy = skb_copy(skb, GFP_KERNEL);
		if (!copy)
			continue;
		skb_queue_tail(&peer->rxq, copy);
		schedule_work(&peer->work);
	}
	kfree_skb(skb);
}

static bool insert_checksum(struct sk_buff *skb, u8 start, u8 offset, u16 end)
{
	__sum16 sum;

	if (!end)
		end = skb->len - 1;
	if (start > end || end >= skb->len || offset + 2 > skb->len)
		return false;
	sum = csum_fold(csum_partial(skb->data + start, end + 1 - start, 0));
	put_unaligned(sum, (__sum16 *)(skb->data + offset));
	return true;
}

static void send_frame(struct tn_vf *vf, u32 lower, u32 upper)
{
	struct sk_buff *skb, *segments, *next;
	u8 *ctx = vf->context;
	u16 vlan = tn_policy[vf->index].vlan;
	bool extended = lower & BIT(29);

	if (vf->tx_len < ETH_HLEN)
		return;
	pr_debug("testnic VF%u TX len=%zu flags=%#x/%#x\n",
		 vf->index, vf->tx_len, lower, upper);
	skb = alloc_skb(vf->tx_len + VLAN_HLEN + NET_IP_ALIGN, GFP_KERNEL);
	if (!skb)
		return;
	skb_reserve(skb, NET_IP_ALIGN);
	skb_put_data(skb, vf->tx, vf->tx_len);
	skb_reset_mac_header(skb);
	skb->dev = tn_pf;
	skb->protocol = get_unaligned((__be16 *)(skb->data + 12));
	/* Administrative VLANs are access ports; guest tag injection is rejected. */
	if (vlan && (skb->protocol == htons(ETH_P_8021Q) ||
		     skb->protocol == htons(ETH_P_8021AD) || (lower & BIT(30))))
		goto drop;
	if (extended && (lower & BIT(26))) { /* TCP segmentation offload */
		u16 mss = get_unaligned_le16(ctx + 14);
		u8 hdr_len = ctx[13];
		u32 command = get_unaligned_le32(ctx + 8);

		if (!mss || hdr_len >= skb->len || ctx[0] < ETH_HLEN ||
		    ctx[4] < ctx[0] || ctx[5] < ctx[4] || ctx[5] + 2 > hdr_len ||
		    ctx[4] + sizeof(struct tcphdr) > hdr_len || !(command & BIT(24)))
			goto drop;
		skb_set_network_header(skb, ctx[0]);
		skb_set_transport_header(skb, ctx[4]);
		skb->ip_summed = CHECKSUM_PARTIAL;
		skb->csum_start = skb_headroom(skb) + ctx[4];
		skb->csum_offset = ctx[5] - ctx[4];
		skb_shinfo(skb)->gso_size = mss;
		skb_shinfo(skb)->gso_type = command & BIT(25) ? SKB_GSO_TCPV4 : SKB_GSO_TCPV6;
		skb_shinfo(skb)->gso_segs = DIV_ROUND_UP(skb->len - hdr_len, mss);
		segments = skb_gso_segment(skb, 0);
		if (IS_ERR_OR_NULL(segments))
			goto drop;
		consume_skb(skb);
		while (segments) {
			next = segments->next;
			skb_mark_not_on_list(segments);
			tn_switch(segments, vf->index, vlan);
			segments = next;
		}
		return;
	}
	if (extended && (upper & BIT(8)) &&
	    !insert_checksum(skb, ctx[0], ctx[1], get_unaligned_le16(ctx + 2)))
		goto drop;
	if (extended && (upper & BIT(9)) &&
	    !insert_checksum(skb, ctx[4], ctx[5], get_unaligned_le16(ctx + 6)))
		goto drop;
	if (lower & BIT(30)) {
		u16 tag = upper >> 16;

		skb = vlan_insert_tag_set_proto(skb, htons(ETH_P_8021Q), tag);
		if (!skb)
			return;
	}
	REG(vf, 0x4080)++; /* GPTC */
	tn_switch(skb, vf->index, vlan);
	return;
drop:
	kfree_skb(skb);
}

static bool transmit(struct tn_vf *vf)
{
	unsigned int count = ring_count(vf, TDBAL), budget = WORK_BUDGET;
	u32 head = REG(vf, TDH), tail = REG(vf, TDT);

	if (!(REG(vf, TCTL) & BIT(1)) || !count || head >= count || tail >= count)
		return false;
	while (head != tail && budget--) {
		u8 desc[16];
		u32 lower, upper;
		size_t length;
		u64 addr = ring_addr(vf, TDBAL, head);

		if (dma(vf, addr, desc, sizeof(desc), false))
			break;
		lower = get_unaligned_le32(desc + 8);
		upper = get_unaligned_le32(desc + 12);
		if ((lower & BIT(29)) && !(lower & BIT(20))) {
			memcpy(vf->context, desc, sizeof(desc));
		} else {
			length = lower & 0xffff;
			if (length > TN_MAX_FRAME - vf->tx_len ||
			    (length && dma(vf, get_unaligned_le64(desc), vf->tx + vf->tx_len,
					   length, false))) {
				vf->tx_len = 0;
				break;
			}
			vf->tx_len += length;
			if (lower & BIT(24)) { /* EOP */
				send_frame(vf, lower, upper);
				vf->tx_len = 0;
			}
		}
		if (lower & BIT(27)) { /* RS: publish DD only after reading the buffers. */
			u8 status = desc[12] | 1;

			if (dma(vf, addr + 12, &status, 1, true))
				break;
			REG(vf, ICR) |= IRQ_TXDW;
		}
		head = (head + 1) % count;
		REG(vf, TDH) = head;
	}
	tn_irq(vf);
	return head != tail && budget == (unsigned int)-1;
}

static void receive(struct tn_vf *vf)
{
	unsigned int count = ring_count(vf, RDBAL), budget = WORK_BUDGET;
	unsigned int size_code = (REG(vf, RCTL) >> 16) & 3;
	unsigned int buffer_size = 2048 >> size_code;
	struct sk_buff *skb;

	if (!count || !(REG(vf, RCTL) & BIT(1)))
		return;
	if (REG(vf, RCTL) & BIT(25))
		buffer_size = size_code ? 32768 >> size_code : 2048;
	while (budget-- && (skb = skb_dequeue(&vf->rxq))) {
		u32 head = REG(vf, RDH), tail = REG(vf, RDT);
		u8 desc[16], crc[4] = { };
		unsigned int length = skb->len;
		u64 addr;

		if (!(REG(vf, RCTL) & BIT(26)))
			length += 4; /* Driver strips the emulated FCS unless SECRC is set. */
		if (head >= count || tail >= count || head == tail) {
			skb_queue_head(&vf->rxq, skb);
			break;
		}
		addr = ring_addr(vf, RDBAL, head);
		if (length > buffer_size || dma(vf, addr, desc, sizeof(desc), false) ||
		    dma(vf, get_unaligned_le64(desc), skb->data, skb->len, true) ||
		    (length != skb->len && dma(vf, get_unaligned_le64(desc) + skb->len,
					       crc, 4, true))) {
			kfree_skb(skb);
			REG(vf, 0x40a0)++; /* RNBC */
			continue;
		}
		put_unaligned_le16(length, desc + 8);
		put_unaligned_le16(0, desc + 10);
		desc[12] = BIT(0) | BIT(1) | BIT(2); /* DD, EOP, IXSM */
		desc[13] = 0;
		put_unaligned_le16(0, desc + 14);
		if (!dma(vf, addr + 8, desc + 8, 8, true)) {
			REG(vf, RDH) = (head + 1) % count;
			REG(vf, ICR) |= IRQ_RXT0;
			REG(vf, 0x4074)++; /* GPRC */
		}
		kfree_skb(skb);
	}
	tn_irq(vf);
}

void tn_work(struct work_struct *work)
{
	struct tn_vf *vf = container_of(work, struct tn_vf, work);
	bool more = false;

	mutex_lock(&tn_lock);
	pr_debug("testnic VF%u work cmd=%#x tx=%#x %u/%u len=%u rx=%#x %u/%u len=%u\n",
		 vf->index, get_unaligned_le16(vf->config + PCI_COMMAND),
		 REG(vf, TCTL), REG(vf, TDH), REG(vf, TDT), REG(vf, TDLEN),
		 REG(vf, RCTL), REG(vf, RDH), REG(vf, RDT), REG(vf, RDLEN));
	if (dma_enabled(vf)) {
		more = transmit(vf);
		receive(vf);
	}
	if (more && vf->opened)
		schedule_work(&vf->work);
	mutex_unlock(&tn_lock);
}
