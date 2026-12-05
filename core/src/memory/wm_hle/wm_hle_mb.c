#include "memory/wm_hle/wm_hle_internal.h"
#include "cart/cart.h"

void wm_hle_mb_reset(void) {
    wm.dlp_dlinfo_valid = 0;
    wm.dlp_fid = 0;
    wm.dlp_arm9_entry = 0;
    wm.dlp_arm7_entry = 0;
    memset(wm.dlp_seg_size, 0, sizeof(wm.dlp_seg_size));
    wm.dlp_stream_active = 0;
    wm.dlp_stream_done = 0;
    wm.dlp_srl_searched = 0;
    memset(wm.dlp_seg_rom_off, 0, sizeof(wm.dlp_seg_rom_off));
    wm.dlp_stream_off = 0;
    wm.dlp_stream_total = 0;
}

static int dlp_match_srl_at(const uint8_t *rom, uint32_t rom_size, uint32_t off,
                            const uint8_t *hdr_blk) {
    if (off + 0x1000u > rom_size)
        return 0;
    const uint8_t *r = rom + off;
    if (memcmp(r + 0x0C, hdr_blk + 0x0C, 4) != 0)
        return 0;
    if (memcmp(r + 0x20, hdr_blk + 0x20, 0x20) != 0)
        return 0;
    uint32_t a9_off  = wm_hle_rd32(r + 0x20);
    uint32_t a9_size = wm_hle_rd32(r + 0x2C);
    uint32_t a7_off  = wm_hle_rd32(r + 0x30);
    uint32_t a7_size = wm_hle_rd32(r + 0x3C);
    if (a9_size != wm.dlp_seg_size[1] || a7_size != wm.dlp_seg_size[2])
        return 0;
    if ((uint64_t)off + a9_off + a9_size > rom_size)
        return 0;
    if ((uint64_t)off + a7_off + a7_size > rom_size)
        return 0;
    return 1;
}

static int dlp_find_srl_in_cart(bus_t *bus, const uint8_t *hdr_blk,
                                uint32_t *out_off) {
    if (!bus || !bus->cart || !bus->cart->rom ||
        !bus->cart->rom->data || bus->cart->rom->size < 0x1000u)
        return 0;
    const uint8_t *rom = bus->cart->rom->data;
    uint32_t rom_size = bus->cart->rom->size;

    for (uint32_t off = 0; off + 0x1000u <= rom_size; off += 0x200u) {
        if (dlp_match_srl_at(rom, rom_size, off, hdr_blk)) {
            *out_off = off;
            return 1;
        }
    }
    return 0;
}

static void dlp_pump_bulk_tx(bus_t *bus, int max_chunks) {
    if (!wm.dlp_stream_active || wm.aid != 0 ||
        !bus || !bus->cart || !bus->cart->rom || !bus->cart->rom->data) {
        return;
    }
    const uint8_t *rom = bus->cart->rom->data;
    uint32_t rom_size = bus->cart->rom->size;

    for (int c = 0; c < max_chunks && wm.dlp_stream_off < wm.dlp_stream_total; c++) {
        uint32_t remain = wm.dlp_stream_total - wm.dlp_stream_off;
        uint16_t chunk_len = (remain > DLP_BULK_RAW_MAX)
                                 ? (uint16_t)DLP_BULK_RAW_MAX
                                 : (uint16_t)remain;
        uint8_t raw[DLP_BULK_RAW_MAX];
        uint32_t copied = 0u;
        uint32_t cur = wm.dlp_stream_off;

        while (copied < chunk_len) {
            uint32_t seg_start = 0u;
            int seg_idx = 0;
            if (cur >= wm.dlp_seg_size[0] + wm.dlp_seg_size[1]) {
                seg_idx = 2;
                seg_start = wm.dlp_seg_size[0] + wm.dlp_seg_size[1];
            } else if (cur >= wm.dlp_seg_size[0]) {
                seg_idx = 1;
                seg_start = wm.dlp_seg_size[0];
            }
            uint32_t in_seg = cur - seg_start;
            uint32_t seg_rem = wm.dlp_seg_size[seg_idx] - in_seg;
            uint32_t take = chunk_len - copied;
            if (take > seg_rem)
                take = seg_rem;
            uint32_t rom_off = wm.dlp_seg_rom_off[seg_idx] + in_seg;
            if (rom_off + take > rom_size) {
                wm.dlp_stream_active = 0;
                return;
            }
            memcpy(raw + copied, rom + rom_off, take);
            copied += take;
            cur += take;
        }

        uint8_t flags = (wm.dlp_stream_off + chunk_len >= wm.dlp_stream_total)
                            ? DLP_BULK_FLAG_END
                            : 0u;
        int sent = wm_hle_send_pwm_bulk(DLP_BULK_KIND_DLP_SEG, flags, chunk_len,
                                        wm.dlp_stream_off, wm.dlp_stream_total,
                                        wm.dlp_fid, NULL, raw);
        if (sent <= 0)
            break;
        wm.dlp_stream_off += chunk_len;
    }

    if (wm.dlp_stream_off >= wm.dlp_stream_total) {
        wm.dlp_stream_active = 0;
        wm.dlp_stream_done = 1;
        wm_hle_diag_log("SeedlessDS: WM_HLE dlp_bulk complete bytes=%u", wm.dlp_stream_total);
    }
}

int wm_hle_mb_on_tx_port1(bus_t *bus, const uint8_t *payload, uint16_t send_data_size) {
    if (wm.aid != 0 || wm.child_max_size > 16u || send_data_size < 1u)
        return 0;

    uint8_t mb_type = payload[2];
    if (mb_type == 3u /* MB_COMM_TYPE_PARENT_DL_FILEINFO */ && send_data_size >= 61u) {
        wm.dlp_arm9_entry = wm_hle_rd32(payload + 3u + 0u);
        wm.dlp_arm7_entry = wm_hle_rd32(payload + 3u + 4u);
        for (int i = 0; i < 3; i++)
            wm.dlp_seg_size[i] = wm_hle_rd32(payload + 3u + 12u + (size_t)i * 16u + 8u);
        wm.dlp_dlinfo_valid = 1u;
    } else if (mb_type == 4u /* MB_COMM_TYPE_PARENT_DATA */ &&
               send_data_size >= 5u + 0x40u &&
               wm.dlp_dlinfo_valid && !wm.dlp_stream_active &&
               !wm.dlp_stream_done && !wm.dlp_srl_searched) {
        uint16_t fid = wm_hle_rd16(payload + 3u);
        uint16_t bseq = wm_hle_rd16(payload + 5u);
        uint32_t srl_off = 0u;
        if (bseq == 0u) {
            wm.dlp_srl_searched = 1u;
            if (dlp_find_srl_in_cart(bus, payload + 7u, &srl_off)) {
                const uint8_t *r = bus->cart->rom->data + srl_off;
                wm.dlp_fid = fid;
                wm.dlp_seg_rom_off[0] = srl_off;
                wm.dlp_seg_rom_off[1] = srl_off + wm_hle_rd32(r + 0x20u);
                wm.dlp_seg_rom_off[2] = srl_off + wm_hle_rd32(r + 0x30u);
                wm.dlp_stream_total = wm.dlp_seg_size[0] + wm.dlp_seg_size[1] + wm.dlp_seg_size[2];
                wm.dlp_stream_off = 0u;
                wm.dlp_stream_active = (wm.dlp_stream_total > 0u) ? 1u : 0u;
                wm_hle_diag_log("SeedlessDS: WM_HLE dlp_bulk start fid=%u srl=%08x total=%u",
                                fid, srl_off, wm.dlp_stream_total);
            } else {
                wm_hle_diag_log("SeedlessDS: WM_HLE dlp_bulk miss fid=%u rom=%p sz=%u seg1=%u seg2=%u code=%02x%02x%02x%02x",
                                fid,
                                (bus && bus->cart && bus->cart->rom) ? (const void *)bus->cart->rom->data : NULL,
                                (bus && bus->cart && bus->cart->rom) ? bus->cart->rom->size : 0u,
                                wm.dlp_seg_size[1], wm.dlp_seg_size[2],
                                payload[7u + 0x0Cu], payload[7u + 0x0Du],
                                payload[7u + 0x0Eu], payload[7u + 0x0Fu]);
            }
        }
    }
    return (mb_type == 4u && wm.dlp_stream_active) ? 1 : 0;
}

int wm_hle_mb_on_rx_port1(bus_t *bus, const pwm_wire_hdr_t *h,
                          const uint8_t *payload, uint16_t data_len) {
    /* NitroSDK MB_Parent reads WM_PORT_BT (port 1) via WMMpRecvHeader in
     * WM_STATECODE_MPEND_IND (not WM_SetPortCallback), and uses childMaxSize <= 16 (8B). */
    if (wm.aid != 0 || h->port != 1u || h->src_aid < 1u ||
        h->src_aid > WM_MAX_CHILDREN || !wm.mp_recv_buf_addr ||
        data_len > 256u || wm.child_max_size > 16u) {
        return 0;
    }

    if (data_len >= 1u && payload[2] == 10u /* MB_COMM_TYPE_CHILD_STOPREQ */) {
        wm.dlp_stream_active = 0u;
        wm.dlp_stream_done = 1u;
    }
    uint8_t hdr[20u + 256u];
    memset(hdr, 0, 20u);
    wm_hle_wr16(hdr + 0x00, (uint16_t)(1u << h->src_aid)); /* bitmap */
    wm_hle_wr16(hdr + 0x02, 0u);                            /* errBitmap */
    wm_hle_wr16(hdr + 0x04, 1u);                            /* count */
    wm_hle_wr16(hdr + 0x06, (uint16_t)(10u + data_len));    /* length */
    wm_hle_wr16(hdr + 0x08, 1u);                            /* txCount */
    wm_hle_wr16(hdr + 0x0A, data_len);                      /* WMMpRecvData.length */
    wm_hle_wr16(hdr + 0x0C, 0x0010u);                       /* rate_rssi */
    wm_hle_wr16(hdr + 0x0E, h->src_aid);                    /* aid */
    wm_hle_wr16(hdr + 0x10, 0u);                            /* noResponse */
    wm_hle_wr16(hdr + 0x12, (uint16_t)(0x1000u | (h->port & 0x0fu))); /* wmHeader */
    memcpy(hdr + 0x14, payload + 2, data_len);
    wm_hle_guest_write(bus, wm.mp_recv_buf_addr, hdr, 20u + data_len);
    wm.mp_recv_buf_dirty = 1u;
    {
        static uint8_t last_mb_type;
        static uint32_t mb_rx_cnt;
        if (mb_rx_cnt < 6u || hdr[0x14] != last_mb_type) {
            last_mb_type = hdr[0x14];
            wm_hle_diag_log("SeedlessDS: WM_HLE mb_rx aid=%u buf=%08x cbmp=%04x st=%u b=%02x,%02x ggid=%08x",
                            h->src_aid, wm.mp_recv_buf_addr, wm.child_bitmap, wm.state,
                            hdr[0x14], hdr[0x15], data_len >= 6 ? wm_hle_rd32(hdr + 0x16) : 0u);
        }
        mb_rx_cnt++;
    }

    uint8_t cb[40];
    memset(cb, 0, sizeof(cb));
    wm_hle_wr16(cb + 0x00, WM_APIID_START_MP);
    wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
    wm_hle_wr16(cb + 0x04, WM_STATECODE_MPEND_IND);
    wm_hle_wr32(cb + 0x08, wm.mp_recv_buf_addr);
    wm_hle_queue_cb(cb, 40);
    return 1;
}

void wm_hle_mb_tick(bus_t *bus, uint32_t sl) {
    if ((sl & 7u) == 0u && wm.dlp_stream_active)
        dlp_pump_bulk_tx(bus, 8);
}
