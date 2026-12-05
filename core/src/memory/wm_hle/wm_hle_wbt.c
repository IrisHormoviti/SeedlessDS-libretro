#include "memory/wm_hle/wm_hle_internal.h"

void wm_hle_wbt_reset(void) {
    wm.wbt_prefetch_active = 0;
    wm.wbt_prefetch_inflight = 0;
    wm.wbt_prefetch_aid = 0;
    wm.wbt_prefetch_bmp = 0;
    wm.wbt_prefetch_counter = 0;
    wm.wbt_prefetch_block_id = 0;
    wm.wbt_prefetch_next_seq = 0;
    memset(wm.wbt_binfo, 0, sizeof(wm.wbt_binfo));
    wm.wbt_binfo_wr = 0;
    wm.wbt_data_pkt_size = 0;
    wm.wbt_batch_len = 0;
    wm.wbt_batch_count = 0;
    wm.wbt_batch_seq = 0;
    wm.wbt_batch_dst_bmp = 0;
    memset(wm.port4_cli_q, 0, sizeof(wm.port4_cli_q));
    wm.port4_cli_q_head = 0;
    wm.port4_cli_q_tail = 0;
    wm.port4_cli_q_count = 0;
}

static void wbt_record_block_size(uint32_t id, uint32_t size) {
    for (size_t i = 0; i < 256u; i++) {
        if (wm.wbt_binfo[i].valid && wm.wbt_binfo[i].id == id) {
            wm.wbt_binfo[i].size = size;
            return;
        }
    }
    wm.wbt_binfo[wm.wbt_binfo_wr].id = id;
    wm.wbt_binfo[wm.wbt_binfo_wr].size = size;
    wm.wbt_binfo[wm.wbt_binfo_wr].valid = 1u;
    wm.wbt_binfo_wr = (uint16_t)((wm.wbt_binfo_wr + 1u) & 255u);
}

static int wbt_lookup_block_size(uint32_t id, uint32_t *out_size) {
    for (size_t i = 0; i < 256u; i++) {
        if (wm.wbt_binfo[i].valid && wm.wbt_binfo[i].id == id) {
            *out_size = wm.wbt_binfo[i].size;
            return 1;
        }
    }
    return 0;
}

static void wbt_flush_batch(void) {
    if (wm.wbt_batch_count == 0u || wm.wbt_batch_len == 0u)
        return;
    wm_hle_send_pwm_bulk(DLP_BULK_KIND_WBT_BATCH, 0u, wm.wbt_batch_len,
                         wm.wbt_batch_seq++, wm.wbt_batch_count,
                         wm.wbt_batch_dst_bmp, NULL, wm.wbt_batch_buf);
    wm.wbt_batch_len = 0u;
    wm.wbt_batch_count = 0u;
}

static void port4_cli_enqueue_rx(uint16_t src_aid, const uint8_t *src_mac,
                                 uint16_t seq_no, const uint8_t *data,
                                 uint16_t data_len) {
    if (data_len > WM_PORT_DATA_MAX || wm.port4_cli_q_count >= 2048u)
        return;
    port12_cli_staged_pkt_t *slot = &wm.port4_cli_q[wm.port4_cli_q_tail];
    slot->src_aid = src_aid;
    slot->seq_no = seq_no;
    slot->data_len = data_len;
    if (src_mac)
        memcpy(slot->src_mac, src_mac, 6);
    else
        memset(slot->src_mac, 0, 6);
    if (data_len && data)
        memcpy(slot->data, data, data_len);
    wm.port4_cli_q_tail = (uint16_t)((wm.port4_cli_q_tail + 1u) % 2048u);
    wm.port4_cli_q_count++;
}

void wm_hle_wbt_drain_cli_rx(void) {
    while (wm.port4_cli_q_count > 0u && wm.cb_count < PWM_CB_QUEUE_CAP / 2u) {
        const port12_cli_staged_pkt_t *pkt = &wm.port4_cli_q[wm.port4_cli_q_head];
        wm_hle_queue_port_recv(4u, pkt->src_aid, pkt->src_mac,
                               pkt->seq_no, pkt->data, pkt->data_len);
        wm.port4_cli_q_head = (uint16_t)((wm.port4_cli_q_head + 1u) % 2048u);
        wm.port4_cli_q_count--;
    }
}

int wm_hle_wbt_is_fast_cmd(uint16_t port, uint16_t send_data_size, const uint8_t *payload) {
    if (port != 4u || wm.child_max_size <= 16u || send_data_size < 4u)
        return 0;
    uint8_t wbt_cmd = payload[2];
    /* Complete Host WBT metadata/sync/completion responses immediately, plus
     * Client REQ_SYNC / REQ_GET_BLOCKINFO; pace REQ_GET_BLOCK_DONE / REQ_USER_DATA
     * on Client so it does not spin-flood while waiting for Host responses. */
    return (wbt_cmd == 2u /* REQ_SYNC */ || wbt_cmd == 3u /* RES_SYNC */ ||
            wbt_cmd == 6u /* REQ_GET_BLOCKINFO */ || wbt_cmd == 7u /* RES_GET_BLOCKINFO */ ||
            wbt_cmd == 9u /* RES_GET_BLOCK_DONE */ || wbt_cmd == 11u /* RES_USER_DATA */ ||
            (wm.aid == 0 && (wbt_cmd == 8u /* REQ_GET_BLOCK_DONE */ ||
                             wbt_cmd == 10u /* REQ_USER_DATA */)));
}

int wm_hle_wbt_on_tx_port4(uint16_t dest_bitmap, const uint8_t *payload, uint16_t send_data_size) {
    if (wm.aid != 0 || wm.child_max_size <= 16u || send_data_size < 4u)
        return 0;

    uint8_t wbt_cmd = payload[2];
    if (wbt_cmd == 1u /* WBT_CMD_REQ_WAIT */) {
        if (wm.wbt_prefetch_active)
            wm.wbt_prefetch_inflight = 0u;
    } else if (wbt_cmd == 7u /* WBT_CMD_RES_GET_BLOCKINFO */ && send_data_size >= 20u) {
        uint32_t bseq = wm_hle_rd32(payload + 10u);
        if (bseq == 0u) {
            wbt_record_block_size(wm_hle_rd32(payload + 14u),
                                  wm_hle_rd32(payload + 18u));
        }
    } else if (wbt_cmd == 5u /* WBT_CMD_RES_GET_BLOCK */ && send_data_size >= 14u) {
        uint32_t blk_id = wm_hle_rd32(payload + 6u);
        uint32_t bseq = wm_hle_rd32(payload + 10u);
        uint16_t dsz = (uint16_t)(send_data_size - 12u);
        if (dsz > 0u)
            wm.wbt_data_pkt_size = dsz;
        if (wm.wbt_prefetch_active && blk_id == wm.wbt_prefetch_block_id) {
            wm.wbt_prefetch_inflight = 0u;
            if (bseq + 1u > wm.wbt_prefetch_next_seq)
                wm.wbt_prefetch_next_seq = bseq + 1u;
            uint32_t blk_size = 0u;
            if (wbt_lookup_block_size(blk_id, &blk_size) &&
                blk_size > 0u && wm.wbt_data_pkt_size > 0u) {
                uint32_t total_seqs =
                    (blk_size + wm.wbt_data_pkt_size - 1u) / wm.wbt_data_pkt_size;
                if (wm.wbt_prefetch_next_seq >= total_seqs)
                    wm.wbt_prefetch_active = 0u;
            }
        }
        if (wm.wbt_batch_count > 0u &&
            (wm.wbt_batch_len + 2u + send_data_size > DLP_BULK_RAW_MAX ||
             dest_bitmap != wm.wbt_batch_dst_bmp)) {
            wbt_flush_batch();
        }
        wm_hle_wr16(wm.wbt_batch_buf + wm.wbt_batch_len, send_data_size);
        memcpy(wm.wbt_batch_buf + wm.wbt_batch_len + 2u, payload + 2u, send_data_size);
        wm.wbt_batch_len += (uint16_t)(2u + send_data_size);
        wm.wbt_batch_count++;
        wm.wbt_batch_dst_bmp = dest_bitmap;
        return 1;
    }
    return 0;
}

int wm_hle_wbt_on_rx_port4(const pwm_wire_hdr_t *h, const uint8_t *payload, uint16_t data_len) {
    if (wm.aid != 0 || h->port != 4u || wm.child_max_size <= 16u || data_len < 1u)
        return 0;

    uint8_t wbt_cmd = payload[2];
    if (wbt_cmd == 4u /* WBT_CMD_REQ_GET_BLOCK */ && data_len >= 12u) {
        uint32_t req_blk = wm_hle_rd32(payload + 6u);
        uint32_t req_seq = wm_hle_rd32(payload + 10u);
        if (wm.wbt_prefetch_active &&
            wm.wbt_prefetch_aid == h->src_aid &&
            wm.wbt_prefetch_block_id == req_blk &&
            (req_seq < wm.wbt_prefetch_next_seq ||
             (req_seq == wm.wbt_prefetch_next_seq && wm.wbt_prefetch_inflight))) {
            /* Stale or duplicate in-flight request from client while host is
             * already processing/ahead; drop it so Host WBT does not rewind. */
            return 1;
        }
        uint32_t blk_size = 0u;
        if (wbt_lookup_block_size(req_blk, &blk_size) && blk_size > 0u) {
            wm.wbt_prefetch_active = 1u;
            wm.wbt_prefetch_inflight = 1u;
            wm.wbt_prefetch_aid = h->src_aid;
            wm.wbt_prefetch_bmp = wm_hle_rd16(payload + 3u);
            wm.wbt_prefetch_counter = payload[5];
            wm.wbt_prefetch_block_id = req_blk;
            wm.wbt_prefetch_next_seq = req_seq;
        } else {
            wm.wbt_prefetch_active = 0u;
            wm.wbt_prefetch_inflight = 0u;
        }
    } else if (wbt_cmd == 8u /* WBT_CMD_REQ_GET_BLOCK_DONE */) {
        if (data_len >= 10u && wm_hle_rd32(payload + 6u) == wm.wbt_prefetch_block_id) {
            wm.wbt_prefetch_active = 0u;
            wm.wbt_prefetch_inflight = 0u;
            wbt_flush_batch();
        }
    } else if (wbt_cmd == 2u /* WBT_CMD_REQ_SYNC */ ||
               wbt_cmd == 16u /* WBT_CMD_CANCEL */) {
        wm.wbt_prefetch_active = 0u;
        wm.wbt_prefetch_inflight = 0u;
        wbt_flush_batch();
    }
    return 0;
}

void wm_hle_wbt_on_rx_batch(const pwm_wire_hdr_t *h, const dlp_bulk_hdr_t *bh, const uint8_t *src) {
    if (wm.aid == 0 || !(bh->fid & (1u << wm.aid)))
        return;
    size_t pos = 0u;
    while (pos + 2u <= bh->raw_len) {
        uint16_t plen = wm_hle_rd16(src + pos);
        pos += 2u;
        if (plen == 0u || plen > WM_PORT_DATA_MAX || pos + plen > bh->raw_len)
            break;
        port4_cli_enqueue_rx(h->src_aid, h->src_mac, 0u, src + pos, plen);
        pos += plen;
    }
    wm_hle_wbt_drain_cli_rx();
}

void wm_hle_wbt_tick(uint32_t sl, int is_midframe, int is_vblank) {
    (void)sl;
    if (wm.pxi_cooldown == 0u && wm.wbt_prefetch_active && !wm.wbt_prefetch_inflight &&
        wm.aid == 0 && wm.wbt_prefetch_aid >= 1u &&
        wm.wbt_prefetch_aid <= WM_MAX_CHILDREN &&
        (wm.port_send_pending_mask & (1u << 4u)) &&
        wm.cb_count < PWM_CB_QUEUE_CAP / 2u) {
        uint32_t blk_size = 0u;
        if (!wbt_lookup_block_size(wm.wbt_prefetch_block_id, &blk_size) ||
            blk_size == 0u ||
            (wm.wbt_data_pkt_size > 0u &&
             wm.wbt_prefetch_next_seq >=
                 (blk_size + wm.wbt_data_pkt_size - 1u) / wm.wbt_data_pkt_size)) {
            wm.wbt_prefetch_active = 0u;
            wm.wbt_prefetch_inflight = 0u;
        } else {
            uint8_t req[12];
            req[0] = 4u; /* WBT_CMD_REQ_GET_BLOCK */
            wm_hle_wr16(req + 1u, wm.wbt_prefetch_bmp);
            req[3] = wm.wbt_prefetch_counter;
            wm_hle_wr32(req + 4u, wm.wbt_prefetch_block_id);
            wm_hle_wr32(req + 8u, wm.wbt_prefetch_next_seq);
            /* Queue PORT_RECV before PORT_SEND so Host WBT sees req_bitmap != 0
             * when its PORT_SEND hook runs instead of emitting WBT_CMD_REQ_WAIT. */
            wm_hle_queue_port_recv(4u, wm.wbt_prefetch_aid,
                                   wm.child_mac[wm.wbt_prefetch_aid - 1u],
                                   0u, req, sizeof(req));
            wm.wbt_prefetch_inflight = 1u;
            wm.port_send_pending_mask &= (uint16_t)~(1u << 4u);
            wm_hle_queue_cb(wm.port_send_cb[4], 40);
        }
    }

    if ((is_vblank || is_midframe || !wm.wbt_prefetch_active) && wm.wbt_batch_count > 0u)
        wbt_flush_batch();
}
