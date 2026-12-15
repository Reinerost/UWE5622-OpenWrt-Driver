/*
 * Copyright (C) 2016 Spreadtrum Communications Inc.
 *
 * Authors	:
 * star.liu <star.liu@spreadtrum.com>
 * yifei.li <yifei.li@spreadtrum.com>
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include "defrag.h"
#include "rx_msg.h"

static struct rx_defrag_node
*find_defrag_node(struct sprdwl_rx_defrag_entry *defrag_entry,
                  struct rx_msdu_desc *msdu_desc)
{
        struct rx_defrag_node *node;

        list_for_each_entry(node, &defrag_entry->list, list) {
                if (skb_queue_empty(&node->skb_list))
                        continue;

                if (node->desc.ctx_id != msdu_desc->ctx_id ||
                    node->desc.sta_lut_index != msdu_desc->sta_lut_index ||
                    node->desc.tid != msdu_desc->tid)
                        continue;

                if (node->desc.seq_num == msdu_desc->seq_num &&
                    node->last_frag_num + 1 == msdu_desc->frag_num) {
                        node->last_frag_num = msdu_desc->frag_num;
                        return node;
                }

                break;
        }

        return NULL;
}

static inline void __init_first_frag_node(struct rx_defrag_node *node,
					  struct rx_msdu_desc *msdu_desc)
{
	node->desc.ctx_id = msdu_desc->ctx_id;
	node->desc.sta_lut_index = msdu_desc->sta_lut_index;
	node->desc.tid = msdu_desc->tid;
	node->desc.frag_num = msdu_desc->frag_num;
	node->desc.seq_num = msdu_desc->seq_num;

	if (!skb_queue_empty(&node->skb_list))
		skb_queue_purge(&node->skb_list);

	if (likely(msdu_desc->snap_hdr_present))
		node->msdu_len = ETH_HLEN + msdu_desc->msdu_offset;
	else
		node->msdu_len = 2*ETH_ALEN + msdu_desc->msdu_offset;

	node->last_frag_num = msdu_desc->frag_num;
}

static struct rx_defrag_node
*init_first_defrag_node(struct sprdwl_rx_defrag_entry *defrag_entry,
                        struct rx_msdu_desc *msdu_desc)
{
        struct rx_defrag_node *node = NULL;
        struct rx_defrag_node *pos_node;
        struct rx_defrag_node *empty_node = NULL;

        if (list_empty(&defrag_entry->list))
                return NULL;

        list_for_each_entry(pos_node, &defrag_entry->list, list) {
                if (skb_queue_empty(&pos_node->skb_list)) {
                        if (!empty_node)
                                empty_node = pos_node;
                        continue;
                }

                if (pos_node->desc.ctx_id != msdu_desc->ctx_id ||
                    pos_node->desc.sta_lut_index != msdu_desc->sta_lut_index ||
                    pos_node->desc.tid != msdu_desc->tid)
                        continue;

                if (seqno_leq(msdu_desc->seq_num,
                             pos_node->desc.seq_num)) {
                        wl_debug("%s: fragment not avail: %d, %d\n",
                                 __func__, msdu_desc->seq_num,
                                 pos_node->desc.seq_num);
                        return NULL;
                }

                node = pos_node;
                break;
        }

        if (!node)
                node = empty_node;

        if (!node)
                node = list_last_entry(&defrag_entry->list,
                                       struct rx_defrag_node, list);

        __init_first_frag_node(node, msdu_desc);
        list_move(&node->list, &defrag_entry->list);

        return node;
}

static struct rx_defrag_node
*get_defrag_node(struct sprdwl_rx_defrag_entry *defrag_entry,
		 struct rx_msdu_desc *msdu_desc)
{
	struct rx_defrag_node *node = NULL;

	wl_debug("%s: frag_num: %d\n", __func__, msdu_desc->frag_num);

	/* HW do not record entry time when HW suspend
	 * So we need to judge whether this entry is alive
	 */
	if (msdu_desc->frag_num) {
		/* Check whether this entry alive or this fragment avail */
		node = find_defrag_node(defrag_entry, msdu_desc);
	} else {
		node = init_first_defrag_node(defrag_entry, msdu_desc);
	}

	return node;
}

static bool defrag_frag_valid(struct sk_buff *skb)
{
		struct rx_msdu_desc *desc;
		unsigned int hdr_len;

		if (!skb || skb->len || skb_is_nonlinear(skb))
				return false;

		desc = (struct rx_msdu_desc *)skb->data;

		if (!msdu_len_valid(desc, skb_tailroom(skb)))
				return false;

		hdr_len = desc->snap_hdr_present ? ETH_HLEN : 2 * ETH_ALEN;

		return desc->msdu_len >= hdr_len;
}

static struct sk_buff
*defrag_single_data_process(struct sprdwl_rx_defrag_entry *defrag_entry,
							struct sk_buff *pskb)
{
	struct rx_defrag_node *node;
	struct rx_msdu_desc *msdu_desc;
	struct rx_msdu_desc *first_desc;
	struct sk_buff *skb = NULL;
	struct sk_buff *pos_skb;
	struct sk_buff *first_skb;
	unsigned int offset;
	unsigned int frag_len;
	unsigned int frag_offset;
	unsigned int hdr_len;
	unsigned int total_len;
	unsigned int max_len;
	unsigned int first_offset;

	if (!defrag_frag_valid(pskb))
		goto drop;

	msdu_desc = (struct rx_msdu_desc *)pskb->data;

	node = get_defrag_node(defrag_entry, msdu_desc);
	if (!node)
		goto drop;

	hdr_len = msdu_desc->snap_hdr_present ?
	ETH_HLEN : 2 * ETH_ALEN;

	frag_len = msdu_desc->msdu_len - hdr_len;

	first_skb = skb_peek(&node->skb_list);
	if (!first_skb)
		first_skb = pskb;

	if (!defrag_frag_valid(first_skb))
		goto abort_frag;

	first_desc = (struct rx_msdu_desc *)first_skb->data;
	first_offset = first_desc->msdu_offset;
	max_len = first_offset + U16_MAX;

	if (node->msdu_len > max_len ||
		frag_len > max_len - node->msdu_len)
		goto abort_frag;

	node->msdu_len += frag_len;
	skb_queue_tail(&node->skb_list, pskb);

	if (msdu_desc->more_frag_bit)
		return NULL;

	total_len = node->msdu_len;

	skb = dev_alloc_skb(total_len);
	if (!skb)
		goto abort_queue;

	pos_skb = skb_dequeue(&node->skb_list);
	if (!pos_skb)
		goto abort_queue;

	if (!defrag_frag_valid(pos_skb))
		goto abort_copy;

	msdu_desc = (struct rx_msdu_desc *)pos_skb->data;
	offset = msdu_total_len(msdu_desc);

	if (offset > total_len ||
		offset > skb_tailroom(skb))
		goto abort_copy;

	memcpy(skb->data, pos_skb->data, offset);
	dev_kfree_skb(pos_skb);

	while ((pos_skb = skb_dequeue(&node->skb_list))) {
		if (!defrag_frag_valid(pos_skb))
			goto abort_copy;

		msdu_desc = (struct rx_msdu_desc *)pos_skb->data;

		hdr_len = msdu_desc->snap_hdr_present ?
		ETH_HLEN : 2 * ETH_ALEN;

		frag_len = msdu_desc->msdu_len - hdr_len;
		frag_offset = msdu_desc->msdu_offset + hdr_len;

		if (frag_offset > skb_tailroom(pos_skb) ||
			frag_len > skb_tailroom(pos_skb) - frag_offset)
			goto abort_copy;

		if (offset > total_len ||
			frag_len > total_len - offset)
			goto abort_copy;

		if (offset > skb_tailroom(skb) ||
			frag_len > skb_tailroom(skb) - offset)
			goto abort_copy;

		memcpy(skb->data + offset,
			   pos_skb->data + frag_offset,
		 frag_len);

		offset += frag_len;
		dev_kfree_skb(pos_skb);
	}

	if (offset != total_len ||
		total_len < first_offset ||
		total_len - first_offset > U16_MAX)
		goto abort_queue;

	msdu_desc = (struct rx_msdu_desc *)skb->data;
	msdu_desc->msdu_len = total_len - first_offset;

	fill_skb_csum(skb, 0);
	skb->next = NULL;

	goto exit;

	abort_copy:
	dev_kfree_skb(pos_skb);
	goto abort_queue;

	abort_frag:
	dev_kfree_skb(pskb);

	abort_queue:
	wl_debug("%s: fragment reassembly failed\n", __func__);

	skb_queue_purge(&node->skb_list);

	if (skb)
		dev_kfree_skb(skb);

	skb = NULL;

	exit:
	node->msdu_len = 0;

	if (!list_is_last(&node->list, &defrag_entry->list))
		list_move_tail(&node->list, &defrag_entry->list);

	return skb;

	drop:
	dev_kfree_skb(pskb);
	return NULL;
}

struct sk_buff
*defrag_data_process(struct sprdwl_rx_defrag_entry *defrag_entry,
					 struct sk_buff *pskb)
{
		struct rx_msdu_desc *msdu_desc;

		if (!defrag_frag_valid(pskb)) {
				dev_kfree_skb(pskb);
				return NULL;
		}

		msdu_desc = (struct rx_msdu_desc *)pskb->data;

		if (!msdu_desc->frag_num && !msdu_desc->more_frag_bit)
				return pskb;

		return defrag_single_data_process(defrag_entry, pskb);
}

int sprdwl_defrag_init(struct sprdwl_rx_defrag_entry *defrag_entry)
{
		struct rx_defrag_node *node;
		int i;

		INIT_LIST_HEAD(&defrag_entry->list);

		for (i = 0; i < MAX_DEFRAG_NUM; i++) {
				node = kzalloc(sizeof(*node), GFP_KERNEL);
				if (!node) {
						wl_err("%s: fail to alloc rx_defrag_node\n",
								__func__);

						sprdwl_defrag_deinit(defrag_entry);
						return -ENOMEM;
				}

			skb_queue_head_init(&node->skb_list);
			list_add(&node->list, &defrag_entry->list);
		}

		return 0;
}

void sprdwl_defrag_deinit(struct sprdwl_rx_defrag_entry *defrag_entry)
{
	struct rx_defrag_node *node = NULL, *pos_node = NULL;

	list_for_each_entry_safe(node, pos_node, &defrag_entry->list, list) {
		list_del(&node->list);
		if (!skb_queue_empty(&node->skb_list))
			skb_queue_purge(&node->skb_list);
		kfree(node);
	}
}
