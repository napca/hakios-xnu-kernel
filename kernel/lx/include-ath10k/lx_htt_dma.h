/* SPDX-License-Identifier: MIT */
#ifndef LX_HTT_DMA_H
#define LX_HTT_DMA_H

/* The CE reads a word-rounded prefix. The HTT descriptor and the stack
 * still use the frame length. Keep the exact lease in the driver-private
 * tail of ieee80211_tx_info until the MSDU is completed or discarded. */
struct lx_htt_tx_cb {
	struct ath10k_skb_cb cb;
	u32 dma_len;
} __packed;

static inline struct lx_htt_tx_cb *lx_htt_tx_cb(struct sk_buff *skb)
{
	BUILD_BUG_ON(sizeof(struct lx_htt_tx_cb) > IEEE80211_TX_INFO_DRIVER_DATA_SIZE);
	return (void *)ATH10K_SKB_CB(skb);
}

static inline void lx_htt_unmap_tx(struct device *dev, struct sk_buff *skb)
{
	struct lx_htt_tx_cb *tx = lx_htt_tx_cb(skb);

	dma_unmap_single(dev, tx->cb.paddr, tx->dma_len, DMA_TO_DEVICE);
}

static inline int lx_htt_map_tx(struct device *dev, struct sk_buff *skb,
				unsigned int prefetch, dma_addr_t limit)
{
	struct lx_htt_tx_cb *tx = lx_htt_tx_cb(skb);
	unsigned int pad = prefetch > skb->len ? prefetch - skb->len : 0;

	if (!skb->len || skb_is_nonlinear(skb) || pad > skb_tailroom(skb))
		return -EINVAL;
	if (pad)
		memset(skb_tail_pointer(skb), 0, pad);
	tx->dma_len = skb->len + pad;
	tx->cb.paddr = dma_map_single(dev, skb->data, tx->dma_len, DMA_TO_DEVICE);
	if (dma_mapping_error(dev, tx->cb.paddr))
		return -EIO;
	if (tx->cb.paddr > limit - (tx->dma_len - 1)) {
		lx_htt_unmap_tx(dev, skb);
		return -ERANGE;
	}
	return 0;
}

/* TID selection reads frame_control before the MSDU ID is allocated.
 * Management TX uses the frame address directly, so it also has no
 * extended fragment descriptor in which to request checksum offload. */
static inline bool lx_htt_valid_frame(struct sk_buff *skb, enum ath10k_hw_txrx_mode mode)
{
	return !skb_is_nonlinear(skb) && skb->len &&
		(mode == ATH10K_HW_TXRX_ETHERNET || skb->len >= sizeof(__le16)) &&
		(mode != ATH10K_HW_TXRX_MGMT || skb->ip_summed != CHECKSUM_PARTIAL);
}

static inline int lx_htt_map_frame(struct device *dev, struct sk_buff *skb,
				   enum ath10k_hw_txrx_mode mode,
				   unsigned int prefetch, dma_addr_t limit)
{
	if (mode != ATH10K_HW_TXRX_ETHERNET) {
		struct ieee80211_hdr *hdr = (void *)skb->data;
		bool raw_crypto = mode == ATH10K_HW_TXRX_RAW &&
			!(ATH10K_SKB_CB(skb)->flags & ATH10K_SKB_F_NO_HWCRYPT);

		if (ieee80211_has_protected(hdr->frame_control) &&
		    (raw_crypto || ieee80211_is_action(hdr->frame_control) ||
		     ieee80211_is_deauth(hdr->frame_control) ||
		     ieee80211_is_disassoc(hdr->frame_control))) {
			if (skb_tailroom(skb) < IEEE80211_CCMP_MIC_LEN)
				return -EINVAL;
			skb_put_zero(skb, IEEE80211_CCMP_MIC_LEN);
		}
	}
	return lx_htt_map_tx(dev, skb, prefetch, limit);
}

#endif
