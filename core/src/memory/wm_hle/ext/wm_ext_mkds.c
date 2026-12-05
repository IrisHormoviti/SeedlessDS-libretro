#include "memory/wm_hle/wm_hle_ext.h"
#include "cart/cart.h"

static int mkds_match_game(uint32_t code) {
    /* AMCE (USA), AMCP (EUR), AMCJ (JPN), AMCK (KOR) */
    return code == 0x45434d41u || code == 0x50434d41u ||
           code == 0x4a434d41u || code == 0x4b434d41u;
}

static void port12_reset_staging(wm_hle_state_t *s) {
    if (s->port12_session_active && !s->port12_session_stalled &&
        (s->frame_counter - s->port12_session_start_frame) >= 600u &&
        s->auto_backoff_frames > 0u) {
        s->auto_backoff_frames--;
    }
    s->port12_session_active = 0;
    s->port12_session_start_frame = 0;
    s->port12_session_stalled = 0;
    s->port12_send_count = 0;
    s->port12_credits = 0;
    memset(s->port12_delivered, 0, sizeof(s->port12_delivered));
    memset(s->port12_q, 0, sizeof(s->port12_q));
    memset(s->port12_q_head, 0, sizeof(s->port12_q_head));
    memset(s->port12_q_tail, 0, sizeof(s->port12_q_tail));
    memset(s->port12_q_count, 0, sizeof(s->port12_q_count));
    s->port12_cli_delivered = 0;
    memset(s->port12_cli_q, 0, sizeof(s->port12_cli_q));
    s->port12_cli_q_head = 0;
    s->port12_cli_q_tail = 0;
    s->port12_cli_q_count = 0;
}

static void port12_begin_session(wm_hle_state_t *s) {
    if (!s->port12_session_active) {
        s->port12_session_active = 1;
        s->port12_session_start_frame = s->frame_counter;
        s->port12_session_stalled = 0;
    }
}

static void port12_enqueue_rx(wm_hle_state_t *s, uint16_t aid, uint16_t seq_no,
                              const uint8_t *data, uint16_t data_len) {
    if (aid < 1u || aid > WM_MAX_CHILDREN || data_len > 64u)
        return;
    uint16_t idx = (uint16_t)(aid - 1u);
    if (s->port12_q_count[idx] >= PORT12_STAGING_CAP) {
        if (s->drop_log_count < 32u) {
            s->drop_log_count++;
            wm_hle_diag_log("SeedlessDS: WM_HLE DROP port12_enqueue_rx aid=%u seq=%u q_count=%u",
                            aid, seq_no, s->port12_q_count[idx]);
        }
        return;
    }
    port12_staged_pkt_t *slot = &s->port12_q[idx][s->port12_q_tail[idx]];
    slot->seq_no = seq_no;
    slot->data_len = data_len;
    if (data_len && data)
        memcpy(slot->data, data, data_len);
    s->port12_q_tail[idx] = (uint8_t)((s->port12_q_tail[idx] + 1u) % PORT12_STAGING_CAP);
    s->port12_q_count[idx]++;
}

static void port12_drain_credits(wm_hle_state_t *s) {
    if (s->aid != 0 || !s->port12_session_active)
        return;
    for (uint16_t aid = 1u; aid <= WM_MAX_CHILDREN; aid++) {
        if (!(s->child_bitmap & (1u << aid)))
            continue;
        uint16_t idx = (uint16_t)(aid - 1u);
        while (s->port12_q_count[idx] > 0u &&
               s->port12_delivered[idx] < s->port12_credits &&
               s->cb_count < PWM_CB_QUEUE_CAP) {
            const port12_staged_pkt_t *pkt = &s->port12_q[idx][s->port12_q_head[idx]];
            wm_hle_queue_port_recv(WM_PORT_DS, aid, s->child_mac[idx],
                                   pkt->seq_no, pkt->data, pkt->data_len);
            s->port12_q_head[idx] = (uint8_t)((s->port12_q_head[idx] + 1u) % PORT12_STAGING_CAP);
            s->port12_q_count[idx]--;
            s->port12_delivered[idx]++;
        }
    }
}

static void port12_cli_enqueue_rx(wm_hle_state_t *s, uint16_t src_aid,
                                  const uint8_t *src_mac, uint16_t seq_no,
                                  const uint8_t *data, uint16_t data_len) {
    if (data_len > WM_PORT_DATA_MAX)
        return;
    if (s->port12_cli_q_count >= PORT12_STAGING_CAP) {
        if (s->drop_log_count < 32u) {
            s->drop_log_count++;
            wm_hle_diag_log("SeedlessDS: WM_HLE DROP port12_cli_enqueue_rx aid=%u seq=%u q_count=%u",
                            src_aid, seq_no, s->port12_cli_q_count);
        }
        return;
    }
    port12_cli_staged_pkt_t *slot = &s->port12_cli_q[s->port12_cli_q_tail];
    slot->src_aid = src_aid;
    slot->seq_no = seq_no;
    slot->data_len = data_len;
    if (src_mac)
        memcpy(slot->src_mac, src_mac, 6);
    else
        memset(slot->src_mac, 0, 6);
    if (data_len && data)
        memcpy(slot->data, data, data_len);
    s->port12_cli_q_tail = (uint8_t)((s->port12_cli_q_tail + 1u) % PORT12_STAGING_CAP);
    s->port12_cli_q_count++;
}

static int port12_cli_ready(bus_t *bus) {
    if (!bus || !bus->cart ||
        (bus->cart->game_code != 0x45434d41u && bus->cart->game_code != 0x50434d41u)) {
        return 1;
    }
    uint8_t ptr_buf[4];
    if (!wm_hle_guest_read(bus, 0x0217a9e0u, ptr_buf, 4))
        return 1;
    uint32_t gs_ptr = wm_hle_rd32(ptr_buf);
    if (gs_ptr < 0x02000000u || gs_ptr >= 0x023fe000u)
        return 1; /* Unit tests / pre-multiplayer */
    uint8_t ds_ptr_buf[4];
    if (!wm_hle_guest_read(bus, gs_ptr + 0x15BCu, ds_ptr_buf, 4))
        return 0;
    uint32_t ds_ptr = wm_hle_rd32(ds_ptr_buf);
    if (ds_ptr < 0x02000000u || ds_ptr >= 0x023fe000u)
        return 0;
    uint8_t tail[22];
    if (wm_hle_guest_read(bus, ds_ptr + 0x808u, tail, sizeof(tail)) &&
        wm_hle_rd16(tail + 14) == 12u) {
        return (wm_hle_rd16(tail + 6) != 0u && wm_hle_rd16(tail + 20) == 1u) ? 1 : 0;
    }
    if (wm_hle_guest_read(bus, ds_ptr + 0x408u, tail, sizeof(tail)) &&
        wm_hle_rd16(tail + 14) == 12u) {
        return (wm_hle_rd16(tail + 6) != 0u && wm_hle_rd16(tail + 20) == 1u) ? 1 : 0;
    }
    return 0;
}

static void port12_drain_cli_credits(wm_hle_state_t *s, bus_t *bus) {
    if (s->aid == 0 || !s->port12_session_active)
        return;
    if (!port12_cli_ready(bus)) {
        s->port12_cli_delivered = 0;
        s->port12_send_count = 0;
        return;
    }
    /* NitroSDK client ds[0..3] holds at most 3 unread WMDataSets before
     * writeIndex wraps onto readIndex (making readIndex == writeIndex appear
     * empty). Cap ahead-of-send_count delivery at 2 so ds[] never wraps. */
    while (s->port12_cli_q_count > 0u &&
           s->port12_cli_delivered < s->port12_send_count + 2u &&
           s->cb_count < PWM_CB_QUEUE_CAP) {
        const port12_cli_staged_pkt_t *pkt = &s->port12_cli_q[s->port12_cli_q_head];
        wm_hle_queue_port_recv(WM_PORT_DS, pkt->src_aid, pkt->src_mac,
                               pkt->seq_no, pkt->data, pkt->data_len);
        s->port12_cli_q_head = (uint8_t)((s->port12_cli_q_head + 1u) % PORT12_STAGING_CAP);
        s->port12_cli_q_count--;
        s->port12_cli_delivered++;
    }
}

static void port12_prebuffer_neutral_inputs(wm_hle_state_t *s) {
    uint32_t target_delay_frames = 3u;
    if (g_wm_hle_delay_frames >= 2) {
        target_delay_frames = (uint32_t)g_wm_hle_delay_frames;
    } else {
        if (s->rtt_ms > 0u) {
            uint32_t budget_ms = s->rtt_ms + 2u * s->rtt_var_ms + 4u;
            target_delay_frames = (budget_ms + 16u) / 17u + 1u + s->auto_backoff_frames;
        } else {
            target_delay_frames = 3u + s->auto_backoff_frames;
        }
        if (target_delay_frames < 2u)
            target_delay_frames = 2u;
        if (target_delay_frames > 10u)
            target_delay_frames = 10u;
    }
    uint32_t d_extra = (target_delay_frames > 2u) ? (target_delay_frames - 2u) : 0u;
    wm_hle_diag_log("SeedlessDS: WM_HLE p12_prebuf cfg=%d rtt=%u var=%u bkoff=%u target=%u d_extra=%u cbmp=%04x",
                    g_wm_hle_delay_frames, s->rtt_ms, s->rtt_var_ms,
                    s->auto_backoff_frames, target_delay_frames, d_extra, s->child_bitmap);
    if (d_extra == 0u)
        return;

    int stations = wm_hle_popcount16((uint16_t)(s->child_bitmap | 1u));
    uint16_t child_data_len = 8u;
    if (s->parent_max_size > 4u && stations > 1 &&
        ((s->parent_max_size - 4u) % (uint16_t)stations) == 0u) {
        uint16_t inferred = (uint16_t)((s->parent_max_size - 4u) / (uint16_t)stations);
        if (inferred >= 2u && inferred <= 64u)
            child_data_len = inferred;
    }

    uint8_t zeros[64];
    memset(zeros, 0, sizeof(zeros));

    for (uint32_t f = 0; f < d_extra; f++) {
        for (uint16_t aid = 1u; aid <= WM_MAX_CHILDREN; aid++) {
            if (s->child_bitmap & (1u << aid)) {
                uint16_t seq = (uint16_t)((f & 0x7fffu) << 1);
                port12_enqueue_rx(s, aid, seq, zeros, child_data_len);
            }
        }
    }
}

static void mkds_on_reset(wm_hle_state_t *s) {
    port12_reset_staging(s);
}

static void mkds_on_start_mp(wm_hle_state_t *s, bus_t *bus) {
    (void)bus;
    port12_reset_staging(s);
}

static void mkds_on_end_mp(wm_hle_state_t *s) {
    port12_reset_staging(s);
}

static int mkds_on_tx_port_data(wm_hle_state_t *s, bus_t *bus,
                                uint16_t port, uint16_t dst_bmp,
                                const uint8_t *payload, uint16_t send_data_size,
                                int *out_suppress_wire, int *out_pace_send) {
    (void)dst_bmp;
    (void)payload;
    (void)send_data_size;
    (void)out_suppress_wire;
    (void)out_pace_send;

    if (port != WM_PORT_DS)
        return 0;

    s->last_port12_tx_frame = s->frame_counter;
    if (s->aid != 0) {
        port12_begin_session(s);
        s->port12_send_count++;
        port12_drain_cli_credits(s, bus);
    } else {
        if (!s->port12_session_active) {
            port12_reset_staging(s);
            port12_begin_session(s);
            s->port12_credits = 0u;
        } else if (s->port12_send_count == 1u) {
            s->port12_credits = 2u;
            port12_prebuffer_neutral_inputs(s);
            port12_drain_credits(s);
        } else if (s->port12_send_count >= 2u) {
            s->port12_credits++;
        }
        s->port12_send_count++;
        port12_drain_credits(s);
    }
    return 0;
}

static int mkds_on_rx_port_data(wm_hle_state_t *s, bus_t *bus,
                                const pwm_wire_hdr_t *h,
                                const uint8_t *payload, uint16_t data_len) {
    if (h->port != WM_PORT_DS)
        return 0;

    if (s->aid == 0 && s->port12_session_active &&
        h->src_aid >= 1u && h->src_aid <= WM_MAX_CHILDREN && data_len <= 64u) {
        port12_enqueue_rx(s, h->src_aid, h->seq, payload + 2, data_len);
        port12_drain_credits(s);
        return 1;
    }
    if (s->aid != 0 && h->src_aid == 0) {
        port12_begin_session(s);
        port12_cli_enqueue_rx(s, h->src_aid, h->src_mac, h->seq, payload + 2, data_len);
        port12_drain_cli_credits(s, bus);
        return 1;
    }
    return 0;
}

static void mkds_on_tick(wm_hle_state_t *s, bus_t *bus,
                         uint32_t sl, int is_midframe, int is_vblank) {
    (void)bus;
    (void)sl;
    (void)is_midframe;
    port12_drain_credits(s);

    if (is_vblank && s->aid == 0 && s->port12_session_active &&
        s->port12_send_count >= 2u && (s->frame_counter % 60u) == 0u) {
        int any_starved = 0;
        for (uint16_t aid = 1u; aid <= WM_MAX_CHILDREN; aid++) {
            if ((s->child_bitmap & (1u << aid)) && s->port12_q_count[aid - 1u] == 0u &&
                s->port12_delivered[aid - 1u] < s->port12_credits) {
                any_starved = 1;
                break;
            }
        }
        if (any_starved && (s->frame_counter - s->last_stall_log_frame) >= 60u) {
            s->last_stall_log_frame = s->frame_counter;
            if (!s->port12_session_stalled && g_wm_hle_delay_frames == 0 &&
                s->auto_backoff_frames < 5u) {
                s->auto_backoff_frames++;
                s->port12_session_stalled = 1;
            }
            wm_hle_diag_log("SeedlessDS: WM_HLE STALL p12 credits=%u deliv=%u q=%u tx_age=%u rx_age=%u rtt=%u var=%u bkoff=%u",
                            s->port12_credits, s->port12_delivered[0], s->port12_q_count[0],
                            s->frame_counter - s->last_port12_tx_frame,
                            s->frame_counter - s->last_port12_rx_frame,
                            s->rtt_ms, s->rtt_var_ms, s->auto_backoff_frames);
        }
    }
}

const wm_hle_game_ext_t wm_ext_mkds = {
    .name            = "mkds",
    .match_game      = mkds_match_game,
    .on_reset        = mkds_on_reset,
    .on_start_mp     = mkds_on_start_mp,
    .on_end_mp       = mkds_on_end_mp,
    .on_tx_port_data = mkds_on_tx_port_data,
    .on_rx_port_data = mkds_on_rx_port_data,
    .on_tick         = mkds_on_tick,
};
