#include <stdarg.h>
#include <stdio.h>
#include <time.h>

#include "memory/wm_hle/wm_hle_ext.h"
#include "core/sched.h"
#include "cart/cart.h"
#include "cpu/arm.h"
#include "ipc.h"
#include "seedlessds/platform.h"

int g_wm_hle_mode = WM_HLE_MODE_AUTO;
int g_wm_hle_delay_frames = 0; /* 0 = auto, 2..8 = fixed target frames */
wm_hle_state_t wm;

/* --------------------------------------------------------------------------
 * Guest Main RAM & Utility Helpers
 * -------------------------------------------------------------------------- */

static uint8_t *guest_ram_ptr(bus_t *bus, uint32_t addr, size_t len) {
    if (!bus || !bus->main_ram)
        return NULL;
    if ((addr & 0x0f000000u) != 0x02000000u)
        return NULL;
    uint32_t off = addr & 0x003fffffu;
    if (len > 0x00400000u || off > 0x00400000u - len)
        return NULL;
    return bus->main_ram + off;
}

int wm_hle_guest_read(bus_t *bus, uint32_t addr, void *dst, size_t len) {
    const uint8_t *src = guest_ram_ptr(bus, addr, len);
    if (!src)
        return 0;
    memcpy(dst, src, len);
    return 1;
}

int wm_hle_guest_write(bus_t *bus, uint32_t addr, const void *src, size_t len) {
    uint8_t *dst = guest_ram_ptr(bus, addr, len);
    if (!dst)
        return 0;
    memcpy(dst, src, len);
    return 1;
}

void wm_hle_guest_wr16(bus_t *bus, uint32_t addr, uint16_t v) {
    uint8_t buf[2];
    wm_hle_wr16(buf, v);
    wm_hle_guest_write(bus, addr, buf, 2);
}

void wm_hle_guest_wr32(bus_t *bus, uint32_t addr, uint32_t v) {
    uint8_t buf[4];
    wm_hle_wr32(buf, v);
    wm_hle_guest_write(bus, addr, buf, 4);
}

uint32_t wm_hle_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u));
}

int wm_hle_popcount16(uint16_t v) {
    int c = 0;
    while (v) {
        c += (int)(v & 1u);
        v >>= 1;
    }
    return c;
}

void wm_hle_diag_log(const char *fmt, ...) {
    const nds_platform_t *plat = nds_platform_default();
    if (!plat || !plat->log)
        return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    plat->log(plat->user, NDS_LOG_INFO, buf);
}

/* --------------------------------------------------------------------------
 * Gating & Per-Session Extension Selection
 * -------------------------------------------------------------------------- */

void wm_hle_set_mode(int mode) {
    if (mode < WM_HLE_MODE_AUTO || mode > WM_HLE_MODE_DISABLED)
        mode = WM_HLE_MODE_AUTO;
    g_wm_hle_mode = mode;
}

int wm_hle_get_mode(void) {
    return g_wm_hle_mode;
}

void wm_hle_set_delay_frames(int frames) {
    if (frames <= 0) {
        g_wm_hle_delay_frames = 0;
        return;
    }
    if (frames < 2)
        frames = 2;
    if (frames > 8)
        frames = 8;
    g_wm_hle_delay_frames = frames;
}

int wm_hle_get_delay_frames(void) {
    return g_wm_hle_delay_frames;
}

int wm_hle_is_active(const bus_t *bus) {
    if (g_wm_hle_mode == WM_HLE_MODE_DISABLED)
        return 0;
    if (g_wm_hle_mode == WM_HLE_MODE_ENABLED)
        return 1;
    if (!bus || !bus->cart)
        return 0;
    return wm_hle_is_game_supported_auto(bus->cart->game_code);
}

/* --------------------------------------------------------------------------
 * Sync Virtual WM State -> Guest WMStatus
 * -------------------------------------------------------------------------- */

void wm_hle_sync_guest_status(bus_t *bus) {
    if (!wm.status_addr)
        return;

    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_STATE, wm.state);
    wm_hle_guest_wr32(bus, wm.status_addr + WM_STATUS_OFF_MP_FLAG, wm.mp_flag ? 1u : 0u);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_PARENT_SIZE, wm.parent_max_size);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_CHILD_SIZE, wm.child_max_size);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_PARENT_MAX, wm.parent_max_size);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_CHILD_MAX, wm.child_max_size);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_SEND_SIZE,
                      wm.aid == 0 ? (uint16_t)(wm.parent_max_size + 4u) : (uint16_t)(wm.child_max_size + 2u));
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_RECV_SIZE,
                      wm.aid == 0 ? (uint16_t)(wm.child_max_size + 2u) : (uint16_t)(wm.parent_max_size + 4u));
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_MAX_SEND,
                      wm.aid == 0 ? (uint16_t)(wm.parent_max_size + 4u) : (uint16_t)(wm.child_max_size + 2u));
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_MAX_RECV,
                      wm.aid == 0 ? (uint16_t)(wm.child_max_size + 2u) : (uint16_t)(wm.parent_max_size + 4u));
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_MIN_FREQ, wm.mp_freq ? wm.mp_freq : 1u);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_FREQ, wm.mp_freq ? wm.mp_freq : 1u);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_MAX_FREQ, 16u);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_RECV_SIZE_B, wm.mp_recv_buf_size);
    wm_hle_guest_wr32(bus, wm.status_addr + WM_STATUS_OFF_MP_RECV_BUF0, wm.mp_recv_buf_addr);
    wm_hle_guest_wr32(bus, wm.status_addr + WM_STATUS_OFF_MP_RECV_BUF1, wm.mp_recv_buf_addr);
    wm_hle_guest_wr32(bus, wm.status_addr + WM_STATUS_OFF_MP_SEND_BUF, wm.mp_send_buf_addr);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_SEND_SIZE_B, wm.mp_send_buf_size);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_READY_BITMAP,
                      wm.aid == 0 ? wm.child_bitmap : 0x0001u);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_CURR_TGID, wm.curr_tgid);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_LINK_LEVEL, wm.link_level);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_BEACON_IND_FLAG, wm.beacon_ind_flag);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_PWR_MGT_MODE, wm.aid != 0 ? 1u : 0u);
    wm_hle_guest_write(bus, wm.status_addr + WM_STATUS_OFF_MAC_ADDRESS, wm.my_mac, 6);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MODE,
                      (wm.aid == 0 && (wm.state == WM_STATE_PARENT || wm.state == WM_STATE_MP_PARENT)) ? 1u : 2u);
    wm_hle_guest_write(bus, wm.status_addr + WM_STATUS_OFF_PPARAM, wm.pparam_raw, WM_PARENT_PARAM_SIZE);
    wm_hle_guest_write(bus, wm.status_addr + WM_STATUS_OFF_CHILD_MAC, wm.child_mac, sizeof(wm.child_mac));
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_CHILD_BITMAP, wm.child_bitmap);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_AID, wm.aid);
    wm_hle_guest_write(bus, wm.status_addr + WM_STATUS_OFF_PARENT_MAC, wm.parent_mac, 6);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_ENABLE_CHANNEL, 0x1041u);
    wm_hle_guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_ALLOWED_CHANNEL, 0x1041u);
}

/* --------------------------------------------------------------------------
 * PXI FIFO Reply Queue & ARM9 Interrupt Delivery
 * -------------------------------------------------------------------------- */

static void push_pxi_word_arm9(bus_t *bus, uint32_t word) {
    ipc_fifo_t *fifo0 = &bus->ipc_fifo[0];
    uint8_t *cnt7 = (uint8_t *)&bus->io_mirror[1].ipc.ipcfifocnt;
    uint8_t *cnt9_hi = (uint8_t *)&bus->io_mirror[0].ipc.ipcfifocnt + 1;

    if (fifo0->flags & IPC_FIFO_FULL) {
        if (wm.drop_log_count < 32u) {
            wm.drop_log_count++;
            wm_hle_diag_log("SeedlessDS: WM_HLE DROP push_pxi_word_arm9 IPC_FIFO_FULL word=%08x flags=%02x",
                            word, fifo0->flags);
        }
        return;
    }

    ipc_fifo_push(fifo0, word);

    cnt9_hi[0] = (uint8_t)(cnt9_hi[0] & ~1u);
    cnt7[0] = (uint8_t)(cnt7[0] & ~1u);

    if (fifo0->flags & 2u) {
        cnt7[0] |= 2u;
        cnt9_hi[0] |= 2u;
    }
    if (fifo0->flags & IPC_FIFO_EMPTY)
        return;
    if (!(cnt9_hi[0] & 4u))
        return;

    if (bus->arm7_pagetable && bus->arm7_pagetable->cpu) {
        arm_t *cpu7 = bus->arm7_pagetable->cpu;
        if (cpu7->is_arm9 == 1u)
            cpu7->wake_flags |= 4u;
    }
    if (bus->arm9_pagetable && bus->arm9_pagetable->cpu) {
        arm_t *cpu9 = bus->arm9_pagetable->cpu;
        io_mirror_t *mir9 = cpu9->io_mirror;
        if (mir9) {
            uint32_t v = mir9->irq.if_pending | 0x40000u;
            mir9->irq.if_pending = v;
            if ((cpu9->halt_flags & 6u) == 0u)
                cpu9->irq_pending = (mir9->irq.ie & v) & (0u - mir9->irq.ime);
        }
    }
}

void wm_hle_queue_pxi_word(uint8_t tag, uint32_t word_data) {
    if (wm.cb_count >= PWM_CB_QUEUE_CAP) {
        if (wm.drop_log_count < 32u) {
            wm.drop_log_count++;
            wm_hle_diag_log("SeedlessDS: WM_HLE DROP queue_pxi_raw cb_count=%u tag=%u data=%08x",
                            wm.cb_count, tag, word_data);
        }
        return;
    }
    pwm_cb_entry_t *e = &wm.cb_q[wm.cb_write];
    memset(e, 0, sizeof(*e));
    e->tag = tag;
    e->word_data = word_data;
    wm.cb_write = (wm.cb_write + 1u) % PWM_CB_QUEUE_CAP;
    wm.cb_count++;
}

void wm_hle_queue_cb(const void *cb, uint16_t len) {
    if (wm.cb_count >= PWM_CB_QUEUE_CAP || len > WM_FIFO_BUF_SIZE) {
        if (wm.drop_log_count < 32u) {
            wm.drop_log_count++;
            wm_hle_diag_log("SeedlessDS: WM_HLE DROP queue_wm_cb cb_count=%u len=%u",
                            wm.cb_count, (unsigned)len);
        }
        return;
    }
    pwm_cb_entry_t *e = &wm.cb_q[wm.cb_write];
    memset(e, 0, sizeof(*e));
    e->tag = PXI_FIFO_TAG_WM;
    e->has_payload = 1;
    e->payload_len = (uint16_t)len;
    memcpy(e->payload, cb, len);
    wm.cb_write = (wm.cb_write + 1u) % PWM_CB_QUEUE_CAP;
    wm.cb_count++;
}

void wm_hle_queue_simple_cb(uint16_t apiid, uint16_t errcode) {
    uint8_t cb[16];
    memset(cb, 0, sizeof(cb));
    wm_hle_wr16(cb + 0, apiid);
    wm_hle_wr16(cb + 2, errcode);
    wm_hle_queue_cb(cb, 8);
}

void wm_hle_queue_port_recv(uint16_t port, uint16_t src_aid, const uint8_t *src_mac,
                            uint16_t seq_no, const uint8_t *data, uint16_t data_len) {
    if (wm.cb_count >= PWM_CB_QUEUE_CAP || data_len > WM_PORT_DATA_MAX) {
        if (wm.drop_log_count < 32u) {
            wm.drop_log_count++;
            wm_hle_diag_log("SeedlessDS: WM_HLE DROP queue_wm_port_recv port=%u cb_count=%u len=%u",
                            port, wm.cb_count, data_len);
        }
        return;
    }
    pwm_cb_entry_t *e = &wm.cb_q[wm.cb_write];
    memset(e, 0, sizeof(*e));
    e->tag = PXI_FIFO_TAG_WM;
    e->has_payload = 1;
    e->is_port_recv = 1;
    e->payload_len = 0x44u;
    e->port_data_len = data_len;
    if (data_len && data)
        memcpy(e->port_data, data, data_len);

    uint8_t *p = e->payload;
    wm_hle_wr16(p + 0x00, WM_APIID_PORT_RECV);
    wm_hle_wr16(p + 0x02, WM_ERRCODE_SUCCESS);
    wm_hle_wr16(p + 0x04, WM_STATECODE_PORT_RECV);
    wm_hle_wr16(p + 0x06, port);
    wm_hle_wr16(p + 0x10, data_len);
    wm_hle_wr16(p + 0x12, src_aid);
    if (src_mac)
        memcpy(p + 0x14, src_mac, 6);
    wm_hle_wr16(p + 0x1A, seq_no);
    wm_hle_wr16(p + 0x20, wm.aid);
    wm_hle_wr16(p + 0x22, wm.aid == 0 ? wm.child_bitmap : (uint16_t)(1u << wm.aid));
    wm_hle_wr16(p + 0x40, wm.aid == 0 ? wm.parent_max_size : wm.child_max_size);
    wm_hle_wr16(p + 0x42, wm.aid == 0 ? wm.child_max_size : wm.parent_max_size);

    wm.cb_write = (wm.cb_write + 1u) % PWM_CB_QUEUE_CAP;
    wm.cb_count++;
}

void wm_hle_flush_pxi_queue(bus_t *bus) {
    if (!wm.cb_count)
        return;
    if (!(bus->ipc_fifo[0].flags & IPC_FIFO_EMPTY))
        return;
    if (!(bus->io_mirror[0].ipc.ipcfifocnt & 0x8000u))
        return;

    pwm_cb_entry_t *e = &wm.cb_q[wm.cb_read];
    uint32_t data = e->word_data;

    if (e->tag == PXI_FIFO_TAG_WM && e->has_payload) {
        wm_hle_sync_guest_status(bus);

        if (e->is_port_recv && wm.mp_recv_buf_addr && wm.mp_recv_buf_size >= 0x20u) {
            uint32_t recv_bytes = (uint32_t)wm.mp_recv_buf_size * 2u;
            uint32_t data_addr = wm.mp_recv_buf_addr + 0x40u;
            uint32_t avail = (recv_bytes > 0x40u) ? (recv_bytes - 0x40u) : 0u;
            if (e->port_data_len <= 128u && avail >= 4u * 128u) {
                data_addr += (uint32_t)(wm.mp_recv_slot & 3u) * 128u;
                wm.mp_recv_slot = (uint8_t)((wm.mp_recv_slot + 1u) & 3u);
            } else if (e->port_data_len <= avail / 2u && (avail / 2u) >= 64u) {
                data_addr += (uint32_t)(wm.mp_recv_slot & 1u) * (avail / 2u);
                wm.mp_recv_slot = (uint8_t)((wm.mp_recv_slot + 1u) & 1u);
            }
            if (e->port_data_len <= avail)
                wm_hle_guest_write(bus, data_addr, e->port_data, e->port_data_len);
            else
                wm_hle_diag_log("SeedlessDS: WM_HLE port_recv truncated len=%u avail=%u",
                                e->port_data_len, avail);
            wm_hle_wr32(e->payload + 0x08, wm.mp_recv_buf_addr);
            wm_hle_wr32(e->payload + 0x0C, data_addr);
        }

        if (wm.fifo7to9_addr) {
            uint16_t cb_apiid = (e->payload_len >= 2u) ? wm_hle_rd16(e->payload) : 0u;
            uint32_t dst_addr = wm.fifo7to9_addr;
            if (cb_apiid >= 128u) {
                dst_addr += 84u + (uint32_t)(wm.fifo7to9_slot & 1u) * 84u;
                wm.fifo7to9_slot = (uint8_t)((wm.fifo7to9_slot + 1u) & 1u);
            }
            wm_hle_guest_write(bus, dst_addr, e->payload, e->payload_len);
            data = dst_addr;
        }
    }

    uint32_t raw = ((uint32_t)e->tag & 0x1fu) |
                   (((uint32_t)e->err & 1u) << 5) |
                   ((data & 0x03ffffffu) << 6);

    wm.cb_read = (wm.cb_read + 1u) % PWM_CB_QUEUE_CAP;
    wm.cb_count--;
    wm.pxi_cooldown = (wm.wbt_prefetch_active || wm.port4_cli_q_count > 0u) ? 0u : 2u;

    push_pxi_word_arm9(bus, raw);
}

/* --------------------------------------------------------------------------
 * LAN Transport Helpers
 * -------------------------------------------------------------------------- */

static void ensure_wireless_started(void) {
    const nds_platform_network_t *net = &nds_platform_default()->network;
    void *user = nds_platform_default()->user;
    if (!wm.wireless_started) {
        if (net->wireless_start)
            net->wireless_start(user);
        wm.wireless_started = 1;
    }
    if (net->wireless_get_local_mac) {
        uint8_t mac[6];
        if (net->wireless_get_local_mac(user, mac))
            memcpy(wm.my_mac, mac, 6);
    }
}

static void stop_wireless_transport(void) {
    const nds_platform_network_t *net = &nds_platform_default()->network;
    void *user = nds_platform_default()->user;
    if (wm.wireless_started) {
        if (net->wireless_mp_host)
            net->wireless_mp_host(user, 0);
        if (net->wireless_stop)
            net->wireless_stop(user);
        wm.wireless_started = 0;
    }
}

int wm_hle_send_pwm_packet(uint8_t type, uint8_t port, uint8_t flags,
                           const uint8_t *dst_mac, uint16_t tgid, uint16_t seq,
                           uint32_t ggid, uint32_t echo_ts_ms,
                           const void *payload, uint16_t payload_len) {
    const nds_platform_network_t *net = &nds_platform_default()->network;
    void *user = nds_platform_default()->user;
    if (!net->wireless_send)
        return -1;
    if (payload_len > 6144u)
        return -1;

    uint8_t buf[sizeof(pwm_wire_hdr_t) + 6144u];
    pwm_wire_hdr_t *h = (pwm_wire_hdr_t *)buf;
    memset(h, 0, sizeof(*h));
    h->magic[0] = PWM_MAGIC_0;
    h->magic[1] = PWM_MAGIC_1;
    h->magic[2] = PWM_MAGIC_2;
    h->magic[3] = PWM_MAGIC_3;
    h->type = type;
    h->src_aid = (uint8_t)wm.aid;
    h->port = port;
    h->flags = flags;
    memcpy(h->src_mac, wm.my_mac, 6);
    if (dst_mac)
        memcpy(h->dst_mac, dst_mac, 6);
    else
        memset(h->dst_mac, 0xff, 6);
    h->tgid = tgid;
    h->seq = seq;
    h->ggid = ggid;
    h->tx_ts_ms = wm_hle_now_ms();
    h->echo_ts_ms = echo_ts_ms;
    h->payload_len = payload_len;

    if (payload_len && payload)
        memcpy(buf + sizeof(*h), payload, payload_len);

    return net->wireless_send(user, NDS_WIRELESS_TX_FRAME, buf,
                              sizeof(*h) + payload_len, (uint64_t)h->tx_ts_ms, wm.aid);
}

int wm_hle_send_pwm_bulk(uint8_t kind, uint8_t extra_flags, uint16_t raw_len,
                         uint32_t offset, uint32_t total_size, uint16_t fid,
                         const uint8_t *dst_mac, const uint8_t *raw_data) {
    if (!raw_data || raw_len == 0u || raw_len > DLP_BULK_RAW_MAX)
        return -1;

    uint8_t pkt[DLP_BULK_HDR_SIZE + DLP_BULK_RAW_MAX];
    size_t comp_len = dlp_stream_compress(raw_data, raw_len,
                                          pkt + DLP_BULK_HDR_SIZE, raw_len);
    dlp_bulk_hdr_t bh;
    bh.kind = kind;
    bh.flags = extra_flags;
    bh.raw_len = raw_len;
    bh.offset = offset;
    bh.total_size = total_size;
    bh.fid = fid;
    bh.reserved = 0u;

    size_t body_len;
    if (comp_len > 0u && comp_len < raw_len) {
        bh.flags |= DLP_BULK_FLAG_COMPRESSED;
        body_len = comp_len;
    } else {
        memcpy(pkt + DLP_BULK_HDR_SIZE, raw_data, raw_len);
        body_len = raw_len;
    }
    dlp_bulk_write_hdr(pkt, &bh);
    return wm_hle_send_pwm_packet(PWM_MSG_BULK_STREAM, 0, 0, dst_mac, wm.curr_tgid, 0,
                                  wm.ggid, 0, pkt, (uint16_t)(DLP_BULK_HDR_SIZE + body_len));
}

static void build_bss_desc(uint8_t *bss) {
    memset(bss, 0, WM_BSS_DESC_SIZE);
    wm_hle_wr16(bss + 0x00, WM_BSS_DESC_SIZE / 2u);
    wm_hle_wr16(bss + 0x02, 0x0010u);
    memcpy(bss + 0x04, wm.my_mac, 6);
    wm_hle_wr16(bss + 0x0A, 0u);
    wm_hle_wr16(bss + 0x2C, 0x0021u);
    wm_hle_wr16(bss + 0x2E, 0x0003u);
    wm_hle_wr16(bss + 0x30, 0x0003u);
    wm_hle_wr16(bss + 0x32, wm.beacon_period ? wm.beacon_period : 100u);
    wm_hle_wr16(bss + 0x34, 1u);
    wm_hle_wr16(bss + 0x36, wm.channel ? wm.channel : 7u);
    uint16_t gi_len = (uint16_t)(16u + wm.user_game_info_len);
    wm_hle_wr16(bss + 0x3C, gi_len);
    wm_hle_wr16(bss + 0x3E, 0u);

    wm_hle_wr16(bss + 0x40, 0x0001u);
    bss[0x42] = 1u;
    bss[0x43] = 0u;
    wm_hle_wr32(bss + 0x44, wm.ggid);
    wm_hle_wr16(bss + 0x48, wm.tgid);
    bss[0x4A] = (uint8_t)wm.user_game_info_len;
    bss[0x4B] = wm.entry_flag;
    wm_hle_wr16(bss + 0x4C, wm.parent_max_size);
    wm_hle_wr16(bss + 0x4E, wm.child_max_size);
    if (wm.user_game_info_len && wm.user_game_info_len <= WM_USER_GAME_INFO_MAX)
        memcpy(bss + 0x50, wm.user_game_info, wm.user_game_info_len);
}

static void broadcast_beacon(void) {
    uint8_t bss[WM_BSS_DESC_SIZE];
    build_bss_desc(bss);
    wm_hle_send_pwm_packet(PWM_MSG_BEACON, 0, 0, NULL, wm.tgid, 0, wm.ggid, 0,
                           bss, WM_BSS_DESC_SIZE);
}

static void send_disconnect_notice(uint16_t target_bitmap) {
    if (wm.state == WM_STATE_PARENT || wm.state == WM_STATE_MP_PARENT ||
        wm.state == WM_STATE_CHILD || wm.state == WM_STATE_MP_CHILD) {
        wm_hle_send_pwm_packet(PWM_MSG_DISCONNECT, 0, 0,
                               wm.aid == 0 ? NULL : wm.parent_mac,
                               wm.tgid, target_bitmap, wm.ggid, 0, NULL, 0);
    }
}

/* --------------------------------------------------------------------------
 * PXI Command Handlers (WVR & WM)
 * -------------------------------------------------------------------------- */

static void update_arm7_pxi_checker(bus_t *bus, uint32_t tag, int set) {
    uint8_t buf[4];
    if (!wm_hle_guest_read(bus, OS_SYSWORK_PXI_CHECKER_ARM7, buf, 4))
        return;
    uint32_t v = wm_hle_rd32(buf);
    if (set)
        v |= (1u << tag);
    else
        v &= ~(1u << tag);
    wm_hle_guest_wr32(bus, OS_SYSWORK_PXI_CHECKER_ARM7, v);
}

static void handle_wvr_command(bus_t *bus, uint32_t data) {
    uint32_t cmd = data & 0xffff0000u;
    wm_hle_diag_log("SeedlessDS: WM_HLE wvr cmd=0x%08x ext=%s",
                    data, wm.ext ? wm.ext->name : "none");
    if (cmd == WVR_PXI_COMMAND_STARTUP) {
        ensure_wireless_started();
        update_arm7_pxi_checker(bus, PXI_FIFO_TAG_WM, 1);
        update_arm7_pxi_checker(bus, PXI_FIFO_TAG_WVR, 1);
        wm_hle_queue_pxi_word(PXI_FIFO_TAG_WVR, WVR_PXI_COMMAND_STARTUP | WVR_RESULT_SUCCESS);
    } else if (cmd == WVR_PXI_COMMAND_TERMINATE) {
        stop_wireless_transport();
        update_arm7_pxi_checker(bus, PXI_FIFO_TAG_WM, 0);
        wm_hle_queue_pxi_word(PXI_FIFO_TAG_WVR, WVR_PXI_COMMAND_TERMINATE | WVR_RESULT_SUCCESS);
    } else {
        wm_hle_queue_pxi_word(PXI_FIFO_TAG_WVR, cmd | WVR_RESULT_SUCCESS);
    }
}

static void handle_wm_command(bus_t *bus, uint32_t cmd_addr) {
    uint8_t cmd_buf[WM_FIFO_BUF_SIZE];
    if (!wm_hle_guest_read(bus, cmd_addr, cmd_buf, sizeof(cmd_buf)))
        return;

    uint16_t apiid = (uint16_t)(wm_hle_rd16(cmd_buf + 0) & ~WM_API_REQUEST_ACCEPTED);
    if (apiid != WM_APIID_SET_MP_DATA)
        wm_hle_diag_log("SeedlessDS: WM_HLE cmd apiid=%u state=%u aid=%u", apiid, wm.state, wm.aid);
    wm_hle_guest_wr16(bus, cmd_addr, (uint16_t)(apiid | WM_API_REQUEST_ACCEPTED));

    switch (apiid) {
    case WM_APIID_INITIALIZE:
    case WM_APIID_ENABLE: {
        wm.ext = wm_hle_select_ext(bus);
        wm.wm7_addr = wm_hle_rd32(cmd_buf + 4);
        wm.status_addr = wm_hle_rd32(cmd_buf + 8);
        wm.fifo7to9_addr = wm_hle_rd32(cmd_buf + 12);
        wm.initialized = 1;
        wm.state = (apiid == WM_APIID_INITIALIZE) ? WM_STATE_IDLE : WM_STATE_STOP;
        wm.aid = 0;
        wm.child_bitmap = 0;
        wm.mp_flag = 0;
        wm.link_level = 0;
        if (wm.ext && wm.ext->on_reset)
            wm.ext->on_reset(&wm);
        ensure_wireless_started();
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;
    }

    case WM_APIID_POWER_ON:
        wm.state = WM_STATE_IDLE;
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_POWER_OFF:
    case WM_APIID_DISABLE:
        send_disconnect_notice(0xffffu);
        wm.mp_flag = 0;
        wm.port_send_pending_mask = 0;
        wm.mp_recv_buf_dirty = 0;
        wm.child_bitmap = 0;
        wm.aid = 0;
        if (wm.ext && wm.ext->on_end_mp)
            wm.ext->on_end_mp(&wm);
        wm.state = WM_STATE_STOP;
        stop_wireless_transport();
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_RESET:
        send_disconnect_notice(0xffffu);
        wm.mp_flag = 0;
        wm.port_send_pending_mask = 0;
        wm.mp_recv_buf_dirty = 0;
        wm.mp_recv_buf_addr = 0;
        wm.child_bitmap = 0;
        wm.aid = 0;
        wm.scan_active = 0;
        wm.connect_pending = 0;
        if (wm.ext && wm.ext->on_reset)
            wm.ext->on_reset(&wm);
        wm.link_level = 0;
        wm.state = WM_STATE_IDLE;
        if (nds_platform_default()->network.wireless_mp_host)
            nds_platform_default()->network.wireless_mp_host(nds_platform_default()->user, 0);
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_END:
        send_disconnect_notice(0xffffu);
        wm.mp_flag = 0;
        wm.port_send_pending_mask = 0;
        wm.mp_recv_buf_dirty = 0;
        wm.mp_recv_buf_addr = 0;
        wm.child_bitmap = 0;
        wm.aid = 0;
        wm.scan_active = 0;
        wm.connect_pending = 0;
        if (wm.ext && wm.ext->on_reset)
            wm.ext->on_reset(&wm);
        wm.link_level = 0;
        wm.state = WM_STATE_READY;
        stop_wireless_transport();
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_SET_P_PARAM: {
        uint32_t pparam_addr = wm_hle_rd32(cmd_buf + 4);
        if (wm_hle_guest_read(bus, pparam_addr, wm.pparam_raw, WM_PARENT_PARAM_SIZE)) {
            uint32_t ugi_addr = wm_hle_rd32(wm.pparam_raw + 0x00);
            wm.user_game_info_len = wm_hle_rd16(wm.pparam_raw + 0x04);
            if (wm.user_game_info_len > WM_USER_GAME_INFO_MAX)
                wm.user_game_info_len = WM_USER_GAME_INFO_MAX;
            if (ugi_addr && wm.user_game_info_len)
                wm_hle_guest_read(bus, ugi_addr, wm.user_game_info, wm.user_game_info_len);
            wm.ggid = wm_hle_rd32(wm.pparam_raw + 0x08);
            wm.tgid = wm_hle_rd16(wm.pparam_raw + 0x0C);
            wm.entry_flag = (uint8_t)(
                (wm_hle_rd16(wm.pparam_raw + 0x0E) ? 1u : 0u) |
                (wm_hle_rd16(wm.pparam_raw + 0x12) ? 2u : 0u) |
                (wm_hle_rd16(wm.pparam_raw + 0x14) ? 4u : 0u) |
                (wm_hle_rd16(wm.pparam_raw + 0x16) ? 8u : 0u));
            wm.max_entry = wm_hle_rd16(wm.pparam_raw + 0x10);
            wm.beacon_period = wm_hle_rd16(wm.pparam_raw + 0x18);
            wm.channel = wm_hle_rd16(wm.pparam_raw + 0x32);
            wm.parent_max_size = wm_hle_rd16(wm.pparam_raw + 0x34);
            wm.child_max_size = wm_hle_rd16(wm.pparam_raw + 0x36);
            wm.curr_tgid = wm.tgid;
            wm_hle_diag_log("SeedlessDS: WM_HLE set_pparam ggid=%08x tgid=%04x attr=%02x maxe=%u ch=%u pmax=%u cmax=%u",
                            wm.ggid, wm.tgid, wm.entry_flag, wm.max_entry, wm.channel,
                            wm.parent_max_size, wm.child_max_size);
        }
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;
    }

    case WM_APIID_SET_GAMEINFO: {
        uint32_t ugi_addr = wm_hle_rd32(cmd_buf + 4);
        uint16_t ugi_len = (uint16_t)wm_hle_rd32(cmd_buf + 8);
        uint32_t ggid = wm_hle_rd32(cmd_buf + 12);
        uint16_t tgid = (uint16_t)wm_hle_rd32(cmd_buf + 16);
        uint8_t attr = (uint8_t)wm_hle_rd32(cmd_buf + 20);
        if (ugi_len > WM_USER_GAME_INFO_MAX)
            ugi_len = WM_USER_GAME_INFO_MAX;
        wm.user_game_info_len = ugi_len;
        if (ugi_addr && ugi_len)
            wm_hle_guest_read(bus, ugi_addr, wm.user_game_info, ugi_len);
        wm.ggid = ggid;
        wm.tgid = tgid;
        wm.curr_tgid = tgid;
        wm.entry_flag = (uint8_t)(attr & 0x0fu);
        wm_hle_wr32(wm.pparam_raw + 0x08, ggid);
        wm_hle_wr16(wm.pparam_raw + 0x0C, tgid);
        wm_hle_wr16(wm.pparam_raw + 0x0E, wm.entry_flag);
        if (wm.state == WM_STATE_PARENT || wm.state == WM_STATE_MP_PARENT)
            broadcast_beacon();
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;
    }

    case WM_APIID_SET_ENTRY: {
        uint16_t enabled = (uint16_t)(wm_hle_rd32(cmd_buf + 4) & 1u);
        wm.entry_flag = (uint8_t)((wm.entry_flag & ~0x01u) | enabled);
        wm_hle_wr16(wm.pparam_raw + 0x0E, wm.entry_flag);
        if (wm.state == WM_STATE_PARENT || wm.state == WM_STATE_MP_PARENT)
            broadcast_beacon();
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;
    }

    case WM_APIID_SET_BEACON_PERIOD:
        wm.beacon_period = (uint16_t)(wm_hle_rd32(cmd_buf + 4) & 0xffffu);
        wm_hle_wr16(wm.pparam_raw + 0x18, wm.beacon_period);
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_SET_BEACON_IND:
        wm.beacon_ind_flag = (uint16_t)(wm_hle_rd32(cmd_buf + 4) & 0xffffu);
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_SET_LIFETIME:
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_SET_PS_MODE:
        wm.ps_mode = (uint8_t)(wm_hle_rd32(cmd_buf + 4) & 1u);
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_GET_W_COUNTER: {
        uint8_t cb[192];
        memset(cb, 0, sizeof(cb));
        wm_hle_wr16(cb + 0, WM_APIID_GET_W_COUNTER);
        wm_hle_wr16(cb + 2, WM_ERRCODE_SUCCESS);
        wm_hle_queue_cb(cb, 188);
        break;
    }

    case WM_APIID_INIT_W_COUNTER:
    case WM_APIID_SET_WEPKEY:
    case WM_APIID_SET_WEPKEY_EX:
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_MEASURE_CHANNEL: {
        uint16_t ch = wm_hle_rd16(cmd_buf + 6);
        uint8_t cb[16];
        memset(cb, 0, sizeof(cb));
        wm_hle_wr16(cb + 0, WM_APIID_MEASURE_CHANNEL);
        wm_hle_wr16(cb + 2, WM_ERRCODE_SUCCESS);
        wm_hle_wr16(cb + 8, ch ? ch : 7u);
        wm_hle_wr16(cb + 10, 0u);
        wm_hle_queue_cb(cb, 12);
        break;
    }

    case WM_APIID_START_PARENT: {
        wm.state = WM_STATE_PARENT;
        wm.aid = 0;
        wm.child_bitmap = 0;
        wm.beacon_timer = 0;
        if (nds_platform_default()->network.wireless_mp_host)
            nds_platform_default()->network.wireless_mp_host(nds_platform_default()->user, 1);
        broadcast_beacon();

        uint8_t cb[56];
        memset(cb, 0, sizeof(cb));
        wm_hle_wr16(cb + 0x00, WM_APIID_START_PARENT);
        wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wm_hle_wr16(cb + 0x08, WM_STATECODE_PARENT_START);
        memcpy(cb + 0x0A, wm.my_mac, 6);
        wm_hle_wr16(cb + 0x10, 0u);
        wm_hle_wr16(cb + 0x2C, wm.parent_max_size);
        wm_hle_wr16(cb + 0x2E, wm.child_max_size);
        wm_hle_queue_cb(cb, 48);
        break;
    }

    case WM_APIID_END_PARENT:
        send_disconnect_notice(0xffffu);
        wm.state = WM_STATE_IDLE;
        wm.child_bitmap = 0;
        wm.mp_flag = 0;
        wm.port_send_pending_mask = 0;
        wm.mp_recv_buf_dirty = 0;
        if (wm.ext && wm.ext->on_end_mp)
            wm.ext->on_end_mp(&wm);
        if (nds_platform_default()->network.wireless_mp_host)
            nds_platform_default()->network.wireless_mp_host(nds_platform_default()->user, 0);
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_START_SCAN:
        wm.state = WM_STATE_SCAN;
        wm.scan_active = 1;
        wm.scan_ex = 0;
        wm.scan_found = 0;
        wm.scan_channel = wm_hle_rd16(cmd_buf + 0x02);
        wm.scan_buf_addr = wm_hle_rd32(cmd_buf + 0x04);
        wm.scan_timeout_frames = 12u;
        memcpy(wm.scan_bssid, cmd_buf + 0x0A, 6);
        break;

    case WM_APIID_START_SCAN_EX:
        wm.state = WM_STATE_SCAN;
        wm.scan_active = 1;
        wm.scan_ex = 1;
        wm.scan_found = 0;
        wm.scan_channel = 0;
        wm.scan_buf_addr = wm_hle_rd32(cmd_buf + 0x04);
        wm.scan_buf_size = wm_hle_rd16(cmd_buf + 0x08);
        wm.scan_timeout_frames = 12u;
        memcpy(wm.scan_bssid, cmd_buf + 0x0C, 6);
        break;

    case WM_APIID_END_SCAN:
        wm.scan_active = 0;
        wm.state = WM_STATE_IDLE;
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_START_CONNECT: {
        uint32_t pinfo_addr = wm_hle_rd32(cmd_buf + 0x04);
        uint8_t bss[WM_BSS_DESC_SIZE];
        memset(bss, 0, sizeof(bss));
        wm_hle_guest_read(bus, pinfo_addr, bss, WM_BSS_DESC_SIZE);
        memcpy(wm.parent_mac, bss + 0x04, 6);
        wm.connect_ggid = wm_hle_rd32(bss + 0x44);
        wm.connect_tgid = wm_hle_rd16(bss + 0x48);
        wm.connect_parent_size = wm_hle_rd16(bss + 0x4C);
        wm.connect_child_size = wm_hle_rd16(bss + 0x4E);
        memcpy(wm.connect_ssid, cmd_buf + 0x08, 24);
        wm.state = WM_STATE_CONNECT;
        wm.connect_pending = 1;
        wm.connect_timeout_frames = 300u;

        wm_hle_send_pwm_packet(PWM_MSG_JOIN_REQ, 0, 0, wm.parent_mac,
                               wm.connect_tgid, 0, wm.connect_ggid, 0,
                               wm.connect_ssid, 24);
        break;
    }

    case WM_APIID_DISCONNECT: {
        uint16_t bmp = (uint16_t)(wm_hle_rd32(cmd_buf + 4) & 0xffffu);
        send_disconnect_notice(wm.aid == 0 ? bmp : 0xffffu);
        if (wm.aid == 0) {
            wm.child_bitmap &= (uint16_t)~bmp;
            if (wm.child_bitmap == 0)
                wm.port_send_pending_mask = 0;
        } else {
            wm.aid = 0;
            wm.state = WM_STATE_IDLE;
            wm.mp_flag = 0;
            wm.port_send_pending_mask = 0;
            wm.mp_recv_buf_dirty = 0;
            if (wm.ext && wm.ext->on_end_mp)
                wm.ext->on_end_mp(&wm);
        }
        uint8_t cb[16];
        memset(cb, 0, sizeof(cb));
        wm_hle_wr16(cb + 0x00, WM_APIID_DISCONNECT);
        wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wm_hle_wr16(cb + 0x08, bmp);
        wm_hle_wr16(cb + 0x0A, bmp);
        wm_hle_queue_cb(cb, 12);
        break;
    }

    case WM_APIID_START_MP: {
        wm.mp_recv_buf_addr = wm_hle_rd32(cmd_buf + 0x04);
        wm.mp_recv_buf_size = (uint16_t)wm_hle_rd32(cmd_buf + 0x08);
        wm.mp_send_buf_addr = wm_hle_rd32(cmd_buf + 0x0C);
        wm.mp_send_buf_size = (uint16_t)wm_hle_rd32(cmd_buf + 0x10);
        uint16_t freq = wm_hle_rd16(cmd_buf + 0x1A);
        wm.mp_freq = freq ? freq : 1u;
        wm.mp_flag = 1;
        wm.port_send_pending_mask = 0;
        wm.mp_recv_buf_dirty = 0;
        wm_hle_mb_reset();
        wm_hle_wbt_reset();
        if (wm.ext && wm.ext->on_start_mp)
            wm.ext->on_start_mp(&wm, bus);
        wm.state = (wm.aid == 0) ? WM_STATE_MP_PARENT : WM_STATE_MP_CHILD;

        uint8_t cb[40];
        memset(cb, 0, sizeof(cb));
        wm_hle_wr16(cb + 0x00, WM_APIID_START_MP);
        wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wm_hle_wr16(cb + 0x04, WM_STATECODE_MP_START);
        wm_hle_wr32(cb + 0x08, wm.mp_recv_buf_addr);
        wm_hle_queue_cb(cb, 40);
        break;
    }

    case WM_APIID_SET_MP_PARAMETER: {
        uint32_t mask = wm_hle_rd32(cmd_buf + 0x04);
        uint16_t freq = wm_hle_rd16(cmd_buf + 0x0A);
        if ((mask & 0x0002u) && freq)
            wm.mp_freq = freq;
        uint8_t cb[36];
        memset(cb, 0, sizeof(cb));
        wm_hle_wr16(cb + 0x00, WM_APIID_SET_MP_PARAMETER);
        wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wm_hle_wr32(cb + 0x04, mask);
        wm_hle_queue_cb(cb, 36);
        break;
    }

    case WM_APIID_SET_MP_DATA: {
        uint32_t send_data_addr = wm_hle_rd32(cmd_buf + 4);
        uint16_t send_data_size = (uint16_t)wm_hle_rd32(cmd_buf + 8);
        uint16_t dest_bitmap = (uint16_t)wm_hle_rd32(cmd_buf + 12);
        uint16_t port = (uint16_t)wm_hle_rd32(cmd_buf + 16);
        uint32_t user_cb = wm_hle_rd32(cmd_buf + 24);
        uint32_t user_arg = wm_hle_rd32(cmd_buf + 28);

        if (send_data_size > WM_PORT_DATA_MAX)
            send_data_size = WM_PORT_DATA_MAX;
        if (port != WM_PORT_DS)
            wm_hle_diag_log("SeedlessDS: WM_HLE tx port=%u dst=%04x len=%u aid=%u",
                            port, dest_bitmap, send_data_size, wm.aid);

        uint8_t payload[2 + WM_PORT_DATA_MAX];
        wm_hle_wr16(payload, dest_bitmap);
        if (send_data_size)
            wm_hle_guest_read(bus, send_data_addr, payload + 2, send_data_size);

        uint16_t seq_raw = wm.port_tx_seq[port & 0x0fu]++;
        uint16_t seq_no = (uint16_t)((seq_raw & 0x7fffu) << 1);

        int suppress_wire = 0;
        int pace_port_send = (port == 1u && wm.child_max_size <= 16u);
        if (port == 4u && !wm_hle_wbt_is_fast_cmd(port, send_data_size, payload))
            pace_port_send = 1;

        if (wm.ext && wm.ext->on_tx_port_data &&
            wm.ext->on_tx_port_data(&wm, bus, port, dest_bitmap,
                                     payload, send_data_size,
                                     &suppress_wire, &pace_port_send)) {
            /* Extension consumed TX completely */
        } else {
            if (port == 1u && wm_hle_mb_on_tx_port1(bus, payload, send_data_size))
                suppress_wire = 1;
            if (port == 4u && wm_hle_wbt_on_tx_port4(dest_bitmap, payload, send_data_size))
                suppress_wire = 1;
        }

        if (!suppress_wire) {
            wm_hle_send_pwm_packet(PWM_MSG_PORT_DATA, (uint8_t)(port & 0x0fu), 0,
                                   wm.aid == 0 ? NULL : wm.parent_mac,
                                   wm.curr_tgid, seq_no, wm.ggid, 0,
                                   payload, (uint16_t)(2u + send_data_size));
        }

        uint8_t cb[40];
        memset(cb, 0, sizeof(cb));
        wm_hle_wr16(cb + 0x00, WM_APIID_PORT_SEND);
        wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wm_hle_wr16(cb + 0x08, WM_STATECODE_PORT_SEND);
        wm_hle_wr16(cb + 0x0A, port);
        wm_hle_wr16(cb + 0x0C, dest_bitmap);
        wm_hle_wr16(cb + 0x0E, 0u);
        wm_hle_wr16(cb + 0x10, dest_bitmap);
        wm_hle_wr32(cb + 0x14, send_data_addr);
        wm_hle_wr16(cb + 0x18, send_data_size);
        wm_hle_wr16(cb + 0x1A, seq_no);
        wm_hle_wr32(cb + 0x1C, user_cb);
        wm_hle_wr32(cb + 0x20, user_arg);
        wm_hle_wr16(cb + 0x24, wm.aid == 0 ? wm.parent_max_size : wm.child_max_size);
        wm_hle_wr16(cb + 0x26, wm.aid == 0 ? wm.child_max_size : wm.parent_max_size);
        if (pace_port_send) {
            uint8_t p = (uint8_t)(port & 0x0fu);
            if (wm.port_send_pending_mask & (1u << p))
                wm_hle_queue_cb(wm.port_send_cb[p], 40);
            memcpy(wm.port_send_cb[p], cb, sizeof(wm.port_send_cb[p]));
            wm.port_send_pending_mask |= (uint16_t)(1u << p);
        } else {
            wm_hle_queue_cb(cb, 40);
        }
        break;
    }

    case WM_APIID_END_MP:
        wm.mp_flag = 0;
        wm.port_send_pending_mask = 0;
        wm.mp_recv_buf_dirty = 0;
        wm_hle_mb_reset();
        wm_hle_wbt_reset();
        if (wm.ext && wm.ext->on_end_mp)
            wm.ext->on_end_mp(&wm);
        wm.state = (wm.aid == 0) ? WM_STATE_PARENT : WM_STATE_CHILD;
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    default:
        wm_hle_queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;
    }
}

/* --------------------------------------------------------------------------
 * LAN RX Packet Dispatch
 * -------------------------------------------------------------------------- */

static void handle_rx_beacon(bus_t *bus, const pwm_wire_hdr_t *h, const uint8_t *payload) {
    wm_hle_diag_log("SeedlessDS: WM_HLE rx beacon scan_active=%u ggid=%08x tgid=%04x",
                    wm.scan_active, h->ggid, h->tgid);
    if (!wm.scan_active || h->payload_len < WM_BSS_DESC_SIZE)
        return;

    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    if (memcmp(wm.scan_bssid, bcast, 6) != 0 &&
        memcmp(wm.scan_bssid, h->src_mac, 6) != 0) {
        return;
    }

    if (wm.scan_buf_addr)
        wm_hle_guest_write(bus, wm.scan_buf_addr, payload, WM_BSS_DESC_SIZE);

    wm.scan_found = 1;
    wm.scan_active = 0;

    if (wm.scan_ex) {
        uint8_t cb[112];
        uint16_t ch = wm_hle_rd16(payload + 0x36);
        memset(cb, 0, sizeof(cb));
        wm_hle_wr16(cb + 0x00, WM_APIID_START_SCAN_EX);
        wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wm_hle_wr16(cb + 0x08, WM_STATECODE_PARENT_FOUND);
        wm_hle_wr16(cb + 0x0A, (uint16_t)(1u << ((ch ? ch - 1u : 6u) & 15u)));
        wm_hle_wr16(cb + 0x0E, 1u);
        wm_hle_wr32(cb + 0x10, wm.scan_buf_addr);
        wm_hle_wr16(cb + 0x10 + 4u * 16u, 3u);
        wm_hle_queue_cb(cb, 112);
    } else {
        uint8_t cb[256];
        memset(cb, 0, sizeof(cb));
        wm_hle_wr16(cb + 0x00, WM_APIID_START_SCAN);
        wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wm_hle_wr16(cb + 0x08, WM_STATECODE_PARENT_FOUND);
        memcpy(cb + 0x0A, payload + 0x04, 6);
        wm_hle_wr16(cb + 0x10, wm_hle_rd16(payload + 0x36));
        wm_hle_wr16(cb + 0x12, 3u);
        wm_hle_wr16(cb + 0x14, wm_hle_rd16(payload + 0x0A));
        memcpy(cb + 0x16, payload + 0x0C, 32);
        wm_hle_wr16(cb + 0x36, wm_hle_rd16(payload + 0x3C));
        memcpy(cb + 0x38, payload + 0x40, WM_GAME_INFO_SIZE);
        wm_hle_queue_cb(cb, 0x38u + WM_GAME_INFO_SIZE);
    }
}

static void handle_rx_join_req(const pwm_wire_hdr_t *h, const uint8_t *payload) {
    if (wm.aid != 0 || (wm.state != WM_STATE_PARENT && wm.state != WM_STATE_MP_PARENT))
        return;
    if (memcmp(h->dst_mac, wm.my_mac, 6) != 0)
        return;

    if (!wm.entry_flag) {
        uint8_t nak[2];
        wm_hle_wr16(nak, WM_ERRCODE_NO_ENTRY);
        wm_hle_send_pwm_packet(PWM_MSG_JOIN_NAK, 0, 0, h->src_mac, wm.tgid, 0, wm.ggid,
                               h->tx_ts_ms, nak, 2);
        return;
    }

    uint16_t assigned_aid = 0;
    for (uint16_t a = 1u; a <= WM_MAX_CHILDREN; a++) {
        if ((wm.child_bitmap & (1u << a)) &&
            memcmp(wm.child_mac[a - 1], h->src_mac, 6) == 0) {
            assigned_aid = a;
            break;
        }
    }
    if (assigned_aid == 0) {
        uint16_t limit = wm.max_entry ? wm.max_entry : WM_MAX_CHILDREN;
        if (limit > WM_MAX_CHILDREN)
            limit = WM_MAX_CHILDREN;
        for (uint16_t a = 1u; a <= limit; a++) {
            if (!(wm.child_bitmap & (1u << a))) {
                assigned_aid = a;
                break;
            }
        }
    }

    if (assigned_aid == 0) {
        uint8_t nak[2];
        wm_hle_wr16(nak, WM_ERRCODE_OVER_MAX_ENTRY);
        wm_hle_send_pwm_packet(PWM_MSG_JOIN_NAK, 0, 0, h->src_mac, wm.tgid, 0, wm.ggid,
                               h->tx_ts_ms, nak, 2);
        return;
    }

    wm.child_bitmap |= (uint16_t)(1u << assigned_aid);
    memcpy(wm.child_mac[assigned_aid - 1], h->src_mac, 6);
    wm.link_level = 3u;
    wm_hle_diag_log("SeedlessDS: WM_HLE join_req aid=%u cbmp=%04x pmax=%u cmax=%u",
                    assigned_aid, wm.child_bitmap, wm.parent_max_size, wm.child_max_size);

    uint8_t ack[6];
    wm_hle_wr16(ack + 0, assigned_aid);
    wm_hle_wr16(ack + 2, wm.parent_max_size);
    wm_hle_wr16(ack + 4, wm.child_max_size);
    wm_hle_send_pwm_packet(PWM_MSG_JOIN_ACK, 0, 0, h->src_mac, wm.tgid, 0, wm.ggid,
                           h->tx_ts_ms, ack, 6);
    wm_hle_send_pwm_packet(PWM_MSG_PING, 0, 0, h->src_mac, wm.tgid, 0, wm.ggid, 0, NULL, 0);

    uint8_t cb[48];
    memset(cb, 0, sizeof(cb));
    wm_hle_wr16(cb + 0x00, WM_APIID_START_PARENT);
    wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
    wm_hle_wr16(cb + 0x08, WM_STATECODE_CONNECTED);
    memcpy(cb + 0x0A, h->src_mac, 6);
    wm_hle_wr16(cb + 0x10, assigned_aid);
    if (h->payload_len >= 24u)
        memcpy(cb + 0x14, payload, 24);
    wm_hle_wr16(cb + 0x2C, wm.parent_max_size);
    wm_hle_wr16(cb + 0x2E, wm.child_max_size);
    wm_hle_queue_cb(cb, 48);
}

static void handle_rx_join_ack(const pwm_wire_hdr_t *h, const uint8_t *payload) {
    if (!wm.connect_pending || h->payload_len < 6u)
        return;
    if (memcmp(h->dst_mac, wm.my_mac, 6) != 0)
        return;

    uint16_t assigned_aid = wm_hle_rd16(payload + 0);
    uint16_t psize = wm_hle_rd16(payload + 2);
    uint16_t csize = wm_hle_rd16(payload + 4);

    wm.connect_pending = 0;
    wm.aid = assigned_aid;
    wm.state = WM_STATE_CHILD;
    wm.curr_tgid = h->tgid;
    wm.tgid = h->tgid;
    wm.ggid = h->ggid;
    wm.parent_max_size = psize;
    wm.child_max_size = csize;
    wm.link_level = 3u;
    memcpy(wm.parent_mac, h->src_mac, 6);
    wm_hle_diag_log("SeedlessDS: WM_HLE join_ack aid=%u pmax=%u cmax=%u tgid=%04x",
                    assigned_aid, psize, csize, h->tgid);

    uint8_t cb[32];
    memset(cb, 0, sizeof(cb));
    wm_hle_wr16(cb + 0x00, WM_APIID_START_CONNECT);
    wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
    wm_hle_wr16(cb + 0x08, WM_STATECODE_CONNECTED);
    wm_hle_wr16(cb + 0x0A, assigned_aid);
    memcpy(cb + 0x10, h->src_mac, 6);
    wm_hle_wr16(cb + 0x16, psize);
    wm_hle_wr16(cb + 0x18, csize);
    wm_hle_queue_cb(cb, 28);
}

static void handle_rx_join_nak(const pwm_wire_hdr_t *h, const uint8_t *payload) {
    if (!wm.connect_pending || h->payload_len < 2u)
        return;
    if (memcmp(h->dst_mac, wm.my_mac, 6) != 0)
        return;

    uint16_t errcode = wm_hle_rd16(payload + 0);
    wm.connect_pending = 0;
    wm.state = WM_STATE_IDLE;

    uint8_t cb[32];
    memset(cb, 0, sizeof(cb));
    wm_hle_wr16(cb + 0x00, WM_APIID_START_CONNECT);
    wm_hle_wr16(cb + 0x02, errcode);
    wm_hle_wr16(cb + 0x08, WM_STATECODE_CONNECT_START);
    wm_hle_queue_cb(cb, 28);
}

static void handle_rx_disconnect(const pwm_wire_hdr_t *h) {
    wm_hle_diag_log("SeedlessDS: WM_HLE rx disconnect src_aid=%u seq=%04x my_aid=%u",
                    h->src_aid, h->seq, wm.aid);
    if (wm.aid == 0) {
        uint16_t aid = h->src_aid;
        if (aid >= 1u && aid <= WM_MAX_CHILDREN && (wm.child_bitmap & (1u << aid))) {
            wm.child_bitmap &= (uint16_t)~(1u << aid);
            uint8_t cb[48];
            memset(cb, 0, sizeof(cb));
            wm_hle_wr16(cb + 0x00, WM_APIID_START_PARENT);
            wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
            wm_hle_wr16(cb + 0x08, WM_STATECODE_DISCONNECTED);
            memcpy(cb + 0x0A, h->src_mac, 6);
            wm_hle_wr16(cb + 0x10, aid);
            wm_hle_queue_cb(cb, 48);
        }
    } else if (memcmp(h->src_mac, wm.parent_mac, 6) == 0 &&
               (h->seq == 0u || (h->seq & (1u << wm.aid)) != 0u)) {
        wm.aid = 0;
        wm.mp_flag = 0;
        if (wm.ext && wm.ext->on_end_mp)
            wm.ext->on_end_mp(&wm);
        wm.state = WM_STATE_IDLE;
        uint8_t cb[32];
        memset(cb, 0, sizeof(cb));
        wm_hle_wr16(cb + 0x00, WM_APIID_START_CONNECT);
        wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wm_hle_wr16(cb + 0x08, WM_STATECODE_DISCONNECTED);
        memcpy(cb + 0x10, wm.parent_mac, 6);
        wm_hle_queue_cb(cb, 28);
    }
}

static void handle_rx_port_data(bus_t *bus, const pwm_wire_hdr_t *h, const uint8_t *payload) {
    if (!wm.mp_flag || h->payload_len < 2u)
        return;
    if (h->src_aid == wm.aid && memcmp(h->src_mac, wm.my_mac, 6) == 0)
        return;

    uint16_t dest_bitmap = wm_hle_rd16(payload);
    if (!(dest_bitmap & (1u << wm.aid)))
        return;

    uint16_t data_len = (uint16_t)(h->payload_len - 2u);
    if (data_len > WM_PORT_DATA_MAX)
        return;
    if (h->port != WM_PORT_DS) {
        wm_hle_diag_log("SeedlessDS: WM_HLE rx port=%u src=%u dst=%04x len=%u seq=%u",
                        h->port, h->src_aid, dest_bitmap, data_len, h->seq);
    } else {
        wm.last_port12_rx_frame = wm.frame_counter;
    }

    if (wm.ext && wm.ext->on_rx_port_data &&
        wm.ext->on_rx_port_data(&wm, bus, h, payload, data_len)) {
        return;
    }

    if (wm_hle_mb_on_rx_port1(bus, h, payload, data_len))
        return;

    if (wm_hle_wbt_on_rx_port4(h, payload, data_len))
        return;

    wm_hle_queue_port_recv(h->port, h->src_aid, h->src_mac, h->seq, payload + 2, data_len);
}

static void handle_rx_bulk_stream(const pwm_wire_hdr_t *h, const uint8_t *payload) {
    if (!wm.mp_flag || h->payload_len < DLP_BULK_HDR_SIZE)
        return;
    if (h->src_aid == wm.aid && memcmp(h->src_mac, wm.my_mac, 6) == 0)
        return;

    dlp_bulk_hdr_t bh;
    dlp_bulk_read_hdr(payload, &bh);
    if (bh.raw_len == 0u || bh.raw_len > DLP_BULK_RAW_MAX)
        return;

    const uint8_t *body = payload + DLP_BULK_HDR_SIZE;
    size_t body_len = (size_t)h->payload_len - DLP_BULK_HDR_SIZE;
    uint8_t raw[DLP_BULK_RAW_MAX];
    const uint8_t *src = body;

    if (bh.flags & DLP_BULK_FLAG_COMPRESSED) {
        if (dlp_stream_decompress(body, body_len, raw, bh.raw_len) != bh.raw_len)
            return;
        src = raw;
    } else if (body_len < bh.raw_len) {
        return;
    }

    if (bh.kind == DLP_BULK_KIND_WBT_BATCH)
        wm_hle_wbt_on_rx_batch(h, &bh, src);
}

static void poll_lan_rx(bus_t *bus) {
    const nds_platform_network_t *net = &nds_platform_default()->network;
    void *user = nds_platform_default()->user;
    if (!net->wireless_receive)
        return;

    uint8_t buf[sizeof(pwm_wire_hdr_t) + 6144u];
    for (int iter = 0; iter < 32; iter++) {
        uint64_t ts = 0;
        int n = net->wireless_receive(user, NDS_WIRELESS_RX_FRAME, buf, sizeof(buf), &ts);
        if (n <= 0)
            break;
        if ((size_t)n < sizeof(pwm_wire_hdr_t))
            continue;

        const pwm_wire_hdr_t *h = (const pwm_wire_hdr_t *)buf;
        if (h->magic[0] != PWM_MAGIC_0 || h->magic[1] != PWM_MAGIC_1 ||
            h->magic[2] != PWM_MAGIC_2 || h->magic[3] != PWM_MAGIC_3) {
            continue;
        }
        if (sizeof(pwm_wire_hdr_t) + h->payload_len > (size_t)n)
            continue;

        const uint8_t *payload = buf + sizeof(pwm_wire_hdr_t);

        if (h->echo_ts_ms != 0u) {
            uint32_t sample = wm_hle_now_ms() - h->echo_ts_ms;
            if (sample < 5000u) {
                uint32_t diff = (sample > wm.rtt_ms) ? (sample - wm.rtt_ms) : (wm.rtt_ms - sample);
                wm.rtt_var_ms = wm.rtt_var_ms ? (wm.rtt_var_ms * 3u + diff) / 4u : diff;
                wm.rtt_ms = wm.rtt_ms ? (wm.rtt_ms * 3u + sample) / 4u : sample;
            }
        }

        switch (h->type) {
        case PWM_MSG_BEACON:
            handle_rx_beacon(bus, h, payload);
            break;
        case PWM_MSG_JOIN_REQ:
            handle_rx_join_req(h, payload);
            break;
        case PWM_MSG_JOIN_ACK:
            handle_rx_join_ack(h, payload);
            break;
        case PWM_MSG_JOIN_NAK:
            handle_rx_join_nak(h, payload);
            break;
        case PWM_MSG_DISCONNECT:
            handle_rx_disconnect(h);
            break;
        case PWM_MSG_PORT_DATA:
            handle_rx_port_data(bus, h, payload);
            break;
        case PWM_MSG_PING:
            wm_hle_send_pwm_packet(PWM_MSG_PONG, 0, 0, h->src_mac, wm.tgid, 0, wm.ggid,
                                   h->tx_ts_ms, NULL, 0);
            break;
        case PWM_MSG_PONG:
            break;
        case PWM_MSG_BULK_STREAM:
            handle_rx_bulk_stream(h, payload);
            break;
        default:
            break;
        }
    }
}

/* --------------------------------------------------------------------------
 * Public Lifecycle & Hooks
 * -------------------------------------------------------------------------- */

void wm_hle_reset(bus_t *bus) {
    memset(&wm, 0, sizeof(wm));
    uint8_t def_mac[6] = {0x00, 0x09, 0xbf, 0x11, 0x22, 0x33};
    memcpy(wm.my_mac, def_mac, 6);
    wm.mp_freq = 1u;
    wm.last_scanline = 0xffffffffu;
    wm.ext = wm_hle_select_ext(bus);
    if (wm.ext && wm.ext->on_reset)
        wm.ext->on_reset(&wm);
}

int wm_hle_handle_pxi_send(bus_t *bus, uint32_t word) {
    if (!wm_hle_is_active(bus))
        return 0;

    uint32_t tag = word & 0x1fu;
    uint32_t data = word >> 6;

    if (tag == PXI_FIFO_TAG_WVR) {
        handle_wvr_command(bus, data);
        wm_hle_flush_pxi_queue(bus);
        return 1;
    }

    if (tag == PXI_FIFO_TAG_WM) {
        handle_wm_command(bus, data);
        wm_hle_flush_pxi_queue(bus);
        return 1;
    }

    return 0;
}

void wm_hle_tick(bus_t *bus) {
    if (!wm_hle_is_active(bus))
        return;

    if (!wm.initialized) {
        wm_hle_flush_pxi_queue(bus);
        return;
    }

    poll_lan_rx(bus);
    wm_hle_wbt_drain_cli_rx();

    uint32_t sl = (bus->machine) ? bus->machine->sched.scanline : 0u;
    int sl_changed = (sl != wm.last_scanline);
    uint32_t sl_delta = (sl + 263u - wm.last_scanline) % 263u;
    int is_vblank = (sl == 192u && wm.last_scanline != 192u);
    int is_midframe = (sl == 96u && wm.last_scanline != 96u);
    wm.last_scanline = sl;

    if (sl_changed) {
        if (sl_delta > 4u)
            wm.pxi_cooldown = 0u;
        else if (wm.pxi_cooldown > 0u)
            wm.pxi_cooldown--;

        wm_hle_mb_tick(bus, sl);
        wm_hle_wbt_tick(sl, is_midframe, is_vblank);
    } else {
        wm_hle_wbt_tick(sl, is_midframe, is_vblank);
    }

    if (is_midframe && wm.port_send_pending_mask) {
        for (uint8_t p = 0; p < 16u && (wm.cb_count < PWM_CB_QUEUE_CAP / 2u); p++) {
            if (wm.port_send_pending_mask & (1u << p)) {
                wm.port_send_pending_mask &= (uint16_t)~(1u << p);
                wm_hle_queue_cb(wm.port_send_cb[p], 40);
            }
        }
    }

    if (is_vblank) {
        wm.frame_counter++;

        if (wm.state == WM_STATE_PARENT || wm.state == WM_STATE_MP_PARENT) {
            if (++wm.beacon_timer >= 6u) {
                wm.beacon_timer = 0;
                if (wm.entry_flag)
                    broadcast_beacon();
                if (wm.beacon_ind_flag) {
                    uint8_t cb[56];
                    memset(cb, 0, sizeof(cb));
                    wm_hle_wr16(cb + 0x00, WM_APIID_START_PARENT);
                    wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
                    wm_hle_wr16(cb + 0x08, 2u);
                    wm_hle_queue_cb(cb, 48);
                }
            }
        }

        if ((wm.child_bitmap != 0u || wm.aid != 0u) && ++wm.ping_timer >= 30u) {
            wm.ping_timer = 0;
            wm_hle_send_pwm_packet(PWM_MSG_PING, 0, 0,
                                   wm.aid == 0 ? NULL : wm.parent_mac,
                                   wm.tgid, 0, wm.ggid, 0, NULL, 0);
        }

        if (wm.scan_active && wm.scan_timeout_frames > 0u) {
            if (--wm.scan_timeout_frames == 0u) {
                wm.scan_active = 0;
                uint8_t cb[16];
                memset(cb, 0, sizeof(cb));
                wm_hle_wr16(cb + 0x00, wm.scan_ex ? WM_APIID_START_SCAN_EX : WM_APIID_START_SCAN);
                wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
                wm_hle_wr16(cb + 0x08, WM_STATECODE_PARENT_NOT_FOUND);
                wm_hle_queue_cb(cb, 12);
            }
        }

        if (wm.connect_pending && wm.connect_timeout_frames > 0u) {
            if (--wm.connect_timeout_frames == 0u) {
                wm.connect_pending = 0;
                wm.state = WM_STATE_IDLE;
                uint8_t cb[32];
                memset(cb, 0, sizeof(cb));
                wm_hle_wr16(cb + 0x00, WM_APIID_START_CONNECT);
                wm_hle_wr16(cb + 0x02, WM_ERRCODE_FAILED);
                wm_hle_wr16(cb + 0x08, WM_STATECODE_CONNECT_START);
                wm_hle_queue_cb(cb, 28);
            }
        }

        if (wm.mp_flag && (wm.cb_count < PWM_CB_QUEUE_CAP / 2u)) {
            uint16_t freq = wm.mp_freq ? wm.mp_freq : 1u;
            if ((wm.frame_counter % freq) == 0u) {
                if (wm.mp_recv_buf_dirty) {
                    wm.mp_recv_buf_dirty = 0u;
                } else {
                    if (wm.aid == 0 && wm.mp_recv_buf_addr) {
                        uint8_t z[2] = {0u, 0u};
                        wm_hle_guest_write(bus, wm.mp_recv_buf_addr + 4u, z, 2u);
                    }
                    uint8_t cb[40];
                    memset(cb, 0, sizeof(cb));
                    wm_hle_wr16(cb + 0x00, WM_APIID_START_MP);
                    wm_hle_wr16(cb + 0x02, WM_ERRCODE_SUCCESS);
                    wm_hle_wr16(cb + 0x04, wm.aid == 0 ? WM_STATECODE_MPEND_IND : WM_STATECODE_MP_IND);
                    wm_hle_wr32(cb + 0x08, wm.mp_recv_buf_addr);
                    wm_hle_queue_cb(cb, 40);
                }
            }
        }
    }

    if (wm.ext && wm.ext->on_tick)
        wm.ext->on_tick(&wm, bus, sl, is_midframe, is_vblank);

    wm_hle_flush_pxi_queue(bus);
}
