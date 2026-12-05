#include "memory/dlp_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "memory/io_common.h"
#include "memory/dlp_stream.h"
#include "seedlessds/platform.h"

/* --------------------------------------------------------------------------
 * NitroSDK MultiBoot (MB) & 802.11 Constants
 * -------------------------------------------------------------------------- */

#define DLP_HOST_EXPIRE_MS          6000u
#define DLP_MAX_ROM_SIZE            (8u * 1024u * 1024u)
#define DLP_MB_PORT                 1u /* WM_PORT_BT = 1 in NitroSDK wm.h */

#define PWM_MAGIC_0                 'P'
#define PWM_MAGIC_1                 'W'
#define PWM_MAGIC_2                 'M'
#define PWM_MAGIC_3                 0x01u

enum {
    PWM_MSG_BEACON     = 1,
    PWM_MSG_JOIN_REQ   = 2,
    PWM_MSG_JOIN_ACK   = 3,
    PWM_MSG_JOIN_NAK   = 4,
    PWM_MSG_DISCONNECT  = 5,
    PWM_MSG_PORT_DATA   = 6,
    PWM_MSG_BULK_STREAM = 9,
};

enum {
    MB_BEACON_ATTR_FIXED_NORMAL  = 0,
    MB_BEACON_ATTR_FIXED_NO_ICON = 1,
    MB_BEACON_ATTR_VOLAT         = 2,
};

enum {
    MB_COMM_TYPE_DUMMY                 = 0,
    MB_COMM_TYPE_PARENT_SENDSTART      = 1,
    MB_COMM_TYPE_PARENT_KICKREQ        = 2,
    MB_COMM_TYPE_PARENT_DL_FILEINFO    = 3,
    MB_COMM_TYPE_PARENT_DATA           = 4,
    MB_COMM_TYPE_PARENT_BOOTREQ        = 5,
    MB_COMM_TYPE_PARENT_MEMBER_FULL    = 6,
    MB_COMM_TYPE_CHILD_FILEREQ         = 7,
    MB_COMM_TYPE_CHILD_ACCEPT_FILEINFO = 8,
    MB_COMM_TYPE_CHILD_CONTINUE        = 9,
    MB_COMM_TYPE_CHILD_STOPREQ         = 10,
    MB_COMM_TYPE_CHILD_BOOTREQ_ACCEPTED = 11,
};

#define MB_BEACON_FIXED_DATA_SIZE   98u
#define MB_ICON_PALETTE_BYTES       32u
#define MB_ICON_TILES_BYTES         512u
#define MB_ICON_TOTAL_BYTES         (MB_ICON_PALETTE_BYTES + MB_ICON_TILES_BYTES)
#define MB_USER_INFO_BYTES          22u
#define MB_FIXED_NO_ICON_MIN_BYTES  (MB_USER_INFO_BYTES + 2u + 96u + 192u)
#define MB_FIXED_NORMAL_MIN_BYTES   (MB_ICON_TOTAL_BYTES + MB_FIXED_NO_ICON_MIN_BYTES)

#define MB_DL_FILEINFO_SIZE         220u /* 12 + 3*16 + 136 + 32 = 228; accept >= 220 */
#define MB_ROM_HEADER_SIZE          0x160u
#define MB_TYPE_MULTIBOOT           2u

/* --------------------------------------------------------------------------
 * Little-Endian Helpers
 * -------------------------------------------------------------------------- */

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u);
}

static uint16_t calc_crc16(const uint8_t *data, size_t len) {
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            int lsb = crc & 1u;
            crc >>= 1;
            if (lsb)
                crc ^= 0xA001u;
        }
    }
    return crc;
}

/* --------------------------------------------------------------------------
 * Client State
 * -------------------------------------------------------------------------- */

typedef struct dlp_segment_info {
    uint32_t recv_addr;
    uint32_t load_addr;
    uint32_t size;
    uint32_t target;
} dlp_segment_info_t;

static struct {
    const nds_platform_t *plat;
    uint8_t  initialized;
    uint8_t  wireless_started;
    uint8_t  my_mac[6];
    uint16_t nick[DLP_USER_NAME_LEN];
    uint8_t  nick_len;
    uint16_t message[DLP_MESSAGE_LEN];
    uint8_t  message_len;
    uint8_t  fav_color;

    dlp_state_t state;
    dlp_host_entry_t hosts[DLP_MAX_HOSTS];
    int      selected_index;
    int      active_host_index;
    uint16_t aid;
    uint16_t tx_seq;
    uint64_t state_ts_ms;
    uint64_t last_tx_ms;
    uint64_t last_mp_cmd_ts;
    uint8_t  last_mp_cmd_ch;
    uint8_t  logged_mp_cmd;
    uint8_t  replied_this_cmd;
    char     status_text[96];

    /* MB File Transfer State */
    uint8_t  got_sendstart;
    uint8_t  got_dlinfo;
    uint8_t  got_first_data;
    uint8_t  filereq_piece;
    uint16_t block_size;
    uint16_t total_blocks;
    uint16_t got_blocks;
    uint32_t arm9_entry;
    uint32_t arm7_entry;
    dlp_segment_info_t seg[3];
    uint32_t seg_head_block[3];
    uint8_t *seg_buf[3];
    uint8_t *recv_bitmap;
    size_t   recv_bitmap_bytes;
    uint8_t  bulk_active;
    uint32_t bulk_bytes_got;
    uint32_t bulk_next_off;

    /* Assembled boot image + MBParam */
    uint8_t *boot_rom;
    size_t   boot_rom_size;
    uint8_t  mb_param[DLP_MBPARAM_SIZE];
} dlp;

static void free_transfer_buffers(void) {
    for (int i = 0; i < 3; i++) {
        free(dlp.seg_buf[i]);
        dlp.seg_buf[i] = NULL;
    }
    free(dlp.recv_bitmap);
    dlp.recv_bitmap = NULL;
    dlp.recv_bitmap_bytes = 0;
    dlp.bulk_active = 0;
    dlp.bulk_bytes_got = 0;
    dlp.bulk_next_off = 0;
}

static void free_boot_image(void) {
    free(dlp.boot_rom);
    dlp.boot_rom = NULL;
    dlp.boot_rom_size = 0;
}

static const nds_platform_t *dlp_plat(void) {
    return dlp.plat ? dlp.plat : nds_platform_default();
}

static void ensure_wireless_started(void) {
    const nds_platform_t *plat = dlp_plat();
    if (!plat)
        return;
    const nds_platform_network_t *net = &plat->network;
    void *user = plat->user;
    if (!dlp.wireless_started) {
        if (net->wireless_start)
            net->wireless_start(user);
        dlp.wireless_started = 1;
    }
    if (net->wireless_get_local_mac) {
        if (!net->wireless_get_local_mac(user, dlp.my_mac)) {
            uint8_t fb[6] = {0x00, 0x09, 0xbf, 0x22, 0x33, 0x44};
            memcpy(dlp.my_mac, fb, 6);
        }
    }
}

void dlp_client_init(const nds_platform_t *plat,
                     const uint16_t *nickname, size_t nick_len, uint8_t fav_color) {
    free_transfer_buffers();
    free_boot_image();
    memset(&dlp, 0, sizeof(dlp));
    dlp.plat = plat;
    dlp.initialized = 1;
    dlp.selected_index = -1;
    dlp.active_host_index = -1;
    dlp.fav_color = fav_color & 0x0fu;
    if (nickname && nick_len > 0) {
        if (nick_len > DLP_USER_NAME_LEN)
            nick_len = DLP_USER_NAME_LEN;
        memcpy(dlp.nick, nickname, nick_len * sizeof(uint16_t));
        dlp.nick_len = (uint8_t)nick_len;
    } else {
        const char *def = "Seedless";
        dlp.nick_len = 8;
        for (int i = 0; i < 8; i++)
            dlp.nick[i] = (uint16_t)def[i];
    }
    {
        static const char def_msg[] = "desperate drastic measure";
        size_t n = sizeof(def_msg) - 1;
        if (n > DLP_MESSAGE_LEN)
            n = DLP_MESSAGE_LEN;
        for (size_t i = 0; i < n; i++)
            dlp.message[i] = (uint16_t)(unsigned char)def_msg[i];
        dlp.message_len = (uint8_t)n;
    }
    uint8_t fb[6] = {0x00, 0x09, 0xbf, 0x22, 0x33, 0x44};
    memcpy(dlp.my_mac, fb, 6);
    snprintf(dlp.status_text, sizeof(dlp.status_text), "Ready");
}

void dlp_client_reset(void) {
    free_transfer_buffers();
    free_boot_image();
    dlp.state = DLP_STATE_IDLE;
    dlp.active_host_index = -1;
    dlp.aid = 0;
    dlp.got_sendstart = 0;
    dlp.got_dlinfo = 0;
    dlp.got_first_data = 0;
    dlp.got_blocks = 0;
    dlp.total_blocks = 0;
    memset(dlp.hosts, 0, sizeof(dlp.hosts));
    dlp.selected_index = -1;
    snprintf(dlp.status_text, sizeof(dlp.status_text), "Ready");
}

void dlp_client_start_scan(void) {
    if (!dlp.initialized)
        dlp_client_init(NULL, NULL, 0, 0);
    free_transfer_buffers();
    free_boot_image();
    ensure_wireless_started();
    dlp.state = DLP_STATE_SCANNING;
    dlp.active_host_index = -1;
    dlp.aid = 0;
    dlp.got_sendstart = 0;
    dlp.got_dlinfo = 0;
    dlp.got_first_data = 0;
    dlp.got_blocks = 0;
    dlp.total_blocks = 0;
    dlp.state_ts_ms = now_ms();
    snprintf(dlp.status_text, sizeof(dlp.status_text), "Scanning for hosts...");
}

void dlp_client_cancel(void) {
    free_transfer_buffers();
    dlp.state = DLP_STATE_SCANNING;
    dlp.active_host_index = -1;
    dlp.aid = 0;
    dlp.got_sendstart = 0;
    dlp.got_dlinfo = 0;
    dlp.got_first_data = 0;
    dlp.got_blocks = 0;
    dlp.total_blocks = 0;
    snprintf(dlp.status_text, sizeof(dlp.status_text), "Cancelled. Scanning...");
}

/* --------------------------------------------------------------------------
 * Host Table & MBGameInfo Beacon Reassembly
 * -------------------------------------------------------------------------- */

static int find_or_alloc_host(const uint8_t mac[6], uint32_t ggid) {
    int free_idx = -1;
    for (int i = 0; i < DLP_MAX_HOSTS; i++) {
        if (dlp.hosts[i].valid) {
            if (memcmp(dlp.hosts[i].mac, mac, 6) == 0 && dlp.hosts[i].ggid == ggid)
                return i;
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx >= 0) {
        memset(&dlp.hosts[free_idx], 0, sizeof(dlp.hosts[free_idx]));
        dlp.hosts[free_idx].valid = 1;
        memcpy(dlp.hosts[free_idx].mac, mac, 6);
        memcpy(dlp.hosts[free_idx].bssid, mac, 6);
        dlp.hosts[free_idx].ggid = ggid;
    }
    return free_idx;
}

static void parse_mb_fixed_buffer(dlp_host_entry_t *h, int with_icon) {
    const uint8_t *p = h->fixed_raw;
    size_t len = h->fixed_raw_len;
    size_t min_len = with_icon ? MB_FIXED_NORMAL_MIN_BYTES : MB_FIXED_NO_ICON_MIN_BYTES;
    if (len < min_len)
        return;

    if (with_icon) {
        for (int i = 0; i < DLP_ICON_PALETTE_COLORS; i++)
            h->icon_palette[i] = rd16(p + (size_t)i * 2u);
        memcpy(h->icon_pixels, p + MB_ICON_PALETTE_BYTES, DLP_ICON_DATA_SIZE);
        h->has_icon = 1;
        p += MB_ICON_TOTAL_BYTES;
    }

    h->parent_color = p[0] & 0x0fu;
    uint8_t nick_len = p[1];
    if (nick_len > DLP_USER_NAME_LEN)
        nick_len = DLP_USER_NAME_LEN;
    for (int i = 0; i < DLP_USER_NAME_LEN; i++)
        h->parent_name[i] = (i < nick_len) ? rd16(p + 2u + (size_t)i * 2u) : 0u;
    p += MB_USER_INFO_BYTES;

    h->max_players = p[0];
    p += 2;

    for (int i = 0; i < DLP_GAME_NAME_LEN; i++)
        h->game_name[i] = rd16(p + (size_t)i * 2u);
    p += DLP_GAME_NAME_LEN * 2u;

    for (int i = 0; i < DLP_GAME_INTRO_LEN; i++)
        h->game_intro[i] = rd16(p + (size_t)i * 2u);
    h->has_fixed = 1;
    {
        const nds_platform_t *plat = dlp_plat();
        if (plat && plat->log) {
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "SeedlessDS: DLP fixed_ok ggid=%08x icon=%u maxp=%u c0=%04x c1=%04x",
                     h->ggid, h->has_icon, h->max_players,
                     h->game_name[0], h->game_name[1]);
            plat->log(plat->user, NDS_LOG_INFO, msg);
        }
    }
}

static void parse_mb_user_game_info(dlp_host_entry_t *h, const uint8_t *ugi, size_t ugi_len) {
    if (ugi_len < 12u)
        return;
    uint8_t attr_file = ugi[4];
    uint8_t attr = attr_file & 0x03u;
    h->file_no = (uint8_t)((attr_file >> 2) & 0x3fu);
    uint8_t seq_fixed = ugi[5];
    uint8_t seq_volat = ugi[6];

    if (attr == MB_BEACON_ATTR_FIXED_NORMAL || attr == MB_BEACON_ATTR_FIXED_NO_ICON) {
        if (ugi_len < 14u)
            return;
        uint8_t frag_no = ugi[10];
        uint8_t frag_max = ugi[11];
        uint8_t frag_size = ugi[12];
        if (frag_max == 0u || frag_max > 31u || frag_no >= frag_max)
            return;
        if ((size_t)14u + frag_size > ugi_len)
            return;
        if (!h->has_fixed || h->seq_fixed != seq_fixed) {
            if (h->seq_fixed != seq_fixed) {
                h->fixed_frag_mask = 0;
                h->fixed_raw_len = 0;
                h->fixed_frag_stride = 0;
                memset(h->fixed_raw, 0, sizeof(h->fixed_raw));
                h->seq_fixed = seq_fixed;
            }
        }
        if (frag_no + 1u < frag_max && frag_size > 0u)
            h->fixed_frag_stride = frag_size;
        size_t stride = h->fixed_frag_stride ? h->fixed_frag_stride : MB_BEACON_FIXED_DATA_SIZE;
        size_t offset = (size_t)frag_no * stride;
        if (offset + frag_size <= sizeof(h->fixed_raw)) {
            memcpy(h->fixed_raw + offset, ugi + 14, frag_size);
            if (offset + frag_size > h->fixed_raw_len)
                h->fixed_raw_len = (uint16_t)(offset + frag_size);
            h->fixed_frag_mask |= (1u << frag_no);
            uint32_t full_mask = (1u << frag_max) - 1u;
            h->fixed_frag_total_mask = full_mask;
            if ((h->fixed_frag_mask & full_mask) == full_mask)
                parse_mb_fixed_buffer(h, attr == MB_BEACON_ATTR_FIXED_NORMAL);
        }
    } else if (attr == MB_BEACON_ATTR_VOLAT) {
        if (ugi_len >= 16u) {
            h->seq_volat = seq_volat;
            h->now_players = ugi[10];
            h->has_volat = 1;
        }
    }
}

static void populate_fallback_name(dlp_host_entry_t *h) {
    if (h->has_fixed || h->game_name[0] != 0)
        return;
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "Host %02X:%02X:%02X (%08X)",
             h->mac[3], h->mac[4], h->mac[5], h->ggid);
    for (int i = 0; tmp[i] && i < DLP_GAME_NAME_LEN - 1; i++)
        h->game_name[i] = (uint16_t)(uint8_t)tmp[i];
    if (h->max_players == 0)
        h->max_players = 8;
}

/* --------------------------------------------------------------------------
 * Packet TX Helpers (PWM & 802.11)
 * -------------------------------------------------------------------------- */

static void send_raw_wireless_ts(const uint8_t *buf, size_t len,
                                 nds_wireless_tx_kind_t kind, uint64_t ts_us) {
    const nds_platform_t *plat = dlp_plat();
    if (!plat || !plat->network.wireless_send)
        return;
    plat->network.wireless_send(plat->user, kind, buf, len, ts_us, dlp.aid);
}

static void send_raw_wireless(const uint8_t *buf, size_t len, nds_wireless_tx_kind_t kind) {
    send_raw_wireless_ts(buf, len, kind, now_ms() * 1000u);
}

static void send_pwm_packet(uint8_t type, uint8_t src_aid, uint8_t port,
                            const uint8_t dst_mac[6], uint16_t tgid,
                            uint16_t seq, uint32_t ggid,
                            const uint8_t *payload, uint16_t payload_len) {
    uint8_t buf[64 + 512];
    if (32u + payload_len > sizeof(buf))
        return;
    memset(buf, 0, 32u);
    buf[0] = PWM_MAGIC_0;
    buf[1] = PWM_MAGIC_1;
    buf[2] = PWM_MAGIC_2;
    buf[3] = PWM_MAGIC_3;
    buf[4] = type;
    buf[5] = src_aid;
    buf[6] = port;
    memcpy(buf + 8, dlp.my_mac, 6);
    if (dst_mac)
        memcpy(buf + 14, dst_mac, 6);
    wr16(buf + 20, tgid);
    wr16(buf + 22, seq);
    wr32(buf + 24, ggid);
    wr16(buf + 36, payload_len);
    if (payload_len && payload)
        memcpy(buf + 40, payload, payload_len);
    send_raw_wireless(buf, 40u + payload_len, NDS_WIRELESS_TX_FRAME);
}

static void send_80211_mgmt(const dlp_host_entry_t *h, uint8_t subtype,
                            const uint8_t *body, size_t body_len) {
    uint8_t pkt[12 + 24 + 128];
    if (12u + 24u + body_len > sizeof(pkt))
        return;
    memset(pkt, 0, sizeof(pkt));
    uint16_t ieee_len = (uint16_t)(24u + body_len + 4u);
    pkt[8] = 0x14u;
    pkt[9] = (uint8_t)(h->channel ? h->channel : 7u);
    wr16(pkt + 10, ieee_len);
    uint8_t *mac = pkt + 12;
    wr16(mac + 0, (uint16_t)((subtype << 4) | 0x0000u));
    memcpy(mac + 4, h->bssid, 6);
    memcpy(mac + 10, dlp.my_mac, 6);
    memcpy(mac + 16, h->bssid, 6);
    wr16(mac + 22, (uint16_t)(dlp.tx_seq++ << 4));
    if (body_len && body)
        memcpy(mac + 24, body, body_len);
    send_raw_wireless(pkt, 12u + 24u + body_len + 4u, NDS_WIRELESS_TX_FRAME);
}

static void send_80211_mp_reply(const dlp_host_entry_t *h,
                                const uint8_t *mb_data, size_t mb_len) {
    uint8_t pkt[12 + 24 + 4 + 128 + 4];
    if (4u + mb_len > 128u)
        return;
    memset(pkt, 0, sizeof(pkt));
    uint16_t body_len = mb_len ? (uint16_t)(2u + mb_len) : 0u;
    pkt[8] = 0x14u;
    pkt[9] = dlp.last_mp_cmd_ch ? dlp.last_mp_cmd_ch : (uint8_t)(h->channel ? h->channel : 7u);
    wr16(pkt + 10, (uint16_t)(24u + body_len + 4u));
    uint8_t *mac = pkt + 12;
    wr16(mac + 0, 0x0158u); /* Data + CF-Ack + MoreData? (melonDS MP_REPLY FC=0x0158) */
    wr16(mac + 2, 0x00f0u);
    memcpy(mac + 4, h->bssid, 6);
    memcpy(mac + 10, dlp.my_mac, 6);
    memcpy(mac + 16, "\x03\x09\xbf\x00\x00\x10", 6);
    wr16(mac + 22, (uint16_t)(dlp.tx_seq++ << 4));
    if (mb_len && mb_data) {
        mac[24] = (uint8_t)mb_len;
        mac[25] = (uint8_t)(0x10u | (DLP_MB_PORT & 0x0fu));
        memcpy(mac + 26, mb_data, mb_len);
    }
    uint64_t ts = dlp.last_mp_cmd_ts ? dlp.last_mp_cmd_ts : (now_ms() * 1000u);
    send_raw_wireless_ts(pkt, 12u + 24u + body_len + 4u, NDS_WIRELESS_TX_CLIENT_REPLY, ts);
}

static void send_mb_child_msg(const dlp_host_entry_t *h,
                              const uint8_t *mb_data, size_t mb_len) {
    if (h->is_wm_hle) {
        uint8_t p[2 + 128];
        if (mb_len > 128u)
            return;
        wr16(p, 0x0001u); /* dest_bitmap = parent */
        memcpy(p + 2, mb_data, mb_len);
        send_pwm_packet(PWM_MSG_PORT_DATA, (uint8_t)dlp.aid, DLP_MB_PORT,
                        h->mac, h->tgid, dlp.tx_seq++, h->ggid,
                        p, (uint16_t)(2u + mb_len));
    } else {
        send_80211_mp_reply(h, mb_data, mb_len);
    }
    dlp.replied_this_cmd = 1;
}

static void build_mb_request_data(uint8_t out[36], const dlp_host_entry_t *h) {
    memset(out, 0, 36);
    wr32(out + 0, h->ggid);
    out[4] = (uint8_t)((dlp.fav_color & 0x0fu) | ((dlp.aid & 0x0fu) << 4));
    out[5] = dlp.nick_len;
    for (int i = 0; i < DLP_USER_NAME_LEN; i++)
        wr16(out + 6 + (size_t)i * 2u, dlp.nick[i]);
    wr16(out + 26, 0x0001u); /* version */
    out[28] = h->file_no;
}

static void send_mb_filereq_piece(const dlp_host_entry_t *h) {
    uint16_t cmax = h->child_max_size ? h->child_max_size : 16u;
    size_t piece_sz = (cmax > 2u) ? (cmax - 2u) : 14u;
    if (piece_sz > 30u)
        piece_sz = 30u;
    /* NitroSDK MB_COMM_CALC_REQ_DATA_BUF_SIZE = MB_COMM_REQ_DATA_SIZE(29) + 1 = 30 */
    size_t num_pieces = (30u + piece_sz - 1u) / piece_sz;
    if (dlp.filereq_piece >= num_pieces)
        dlp.filereq_piece = 0;

    uint8_t req[36];
    build_mb_request_data(req, h);

    uint8_t msg[2 + 30];
    msg[0] = MB_COMM_TYPE_CHILD_FILEREQ;
    msg[1] = dlp.filereq_piece;
    size_t off = (size_t)dlp.filereq_piece * piece_sz;
    size_t avail = (off < 30u) ? (30u - off) : 0u;
    memset(msg + 2, 0, piece_sz);
    if (avail > 0)
        memcpy(msg + 2, req + off, avail < piece_sz ? avail : piece_sz);

    send_mb_child_msg(h, msg, 2u + piece_sz);
    dlp.filereq_piece = (uint8_t)((dlp.filereq_piece + 1u) % num_pieces);
}

static uint16_t find_next_missing_block(void) {
    for (uint16_t b = 0; b < dlp.total_blocks; b++) {
        if ((dlp.recv_bitmap[b >> 3] & (uint8_t)(1u << (b & 7u))) == 0u)
            return b;
    }
    return dlp.total_blocks;
}

static void send_mb_continue(const dlp_host_entry_t *h) {
    uint8_t msg[4];
    uint16_t req = find_next_missing_block();
    msg[0] = MB_COMM_TYPE_CHILD_CONTINUE;
    wr16(msg + 1, req);
    msg[3] = 0;
    send_mb_child_msg(h, msg, 4u);
}

/* --------------------------------------------------------------------------
 * Assemble Received Segments into In-Memory .NDS + MBParam
 * -------------------------------------------------------------------------- */

static int assemble_boot_rom(const dlp_host_entry_t *h) {
    if (!dlp.seg_buf[0] || !dlp.seg_buf[1] || !dlp.seg_buf[2])
        return 0;
    /* NitroSDK MBi_defaultLoadSegList order:
     * seg[0] = MB_SEG_ROMHEADER, seg[1] = MB_SEG_ARM9STATIC, seg[2] = MB_SEG_ARM7STATIC */
    if (dlp.seg[0].size < MB_ROM_HEADER_SIZE)
        return 0;

    size_t hdr_sz = 0x4000u;
    size_t a9_off = hdr_sz;
    size_t a9_sz = dlp.seg[1].size;
    size_t a7_off = (a9_off + a9_sz + 0x1ffu) & ~(size_t)0x1ffu;
    size_t a7_sz = dlp.seg[2].size;
    size_t total = a7_off + a7_sz;
    if (total > DLP_MAX_ROM_SIZE)
        return 0;

    uint8_t *rom = (uint8_t *)calloc(1, total);
    if (!rom)
        return 0;

    memcpy(rom, dlp.seg_buf[0], MB_ROM_HEADER_SIZE);
    memcpy(rom + a9_off, dlp.seg_buf[1], a9_sz);
    memcpy(rom + a7_off, dlp.seg_buf[2], a7_sz);

    /* Patch header offsets/entries so cart_boot_from_header boots cleanly */
    wr32(rom + 0x20, (uint32_t)a9_off);
    wr32(rom + 0x24, dlp.arm9_entry ? dlp.arm9_entry : dlp.seg[1].load_addr);
    wr32(rom + 0x28, dlp.seg[1].load_addr);
    wr32(rom + 0x2C, (uint32_t)a9_sz);

    wr32(rom + 0x30, (uint32_t)a7_off);
    wr32(rom + 0x34, dlp.arm7_entry ? dlp.arm7_entry : dlp.seg[2].load_addr);
    wr32(rom + 0x38, dlp.seg[2].load_addr);
    wr32(rom + 0x3C, (uint32_t)a7_sz);

    wr32(rom + 0x80, (uint32_t)total);
    wr32(rom + 0x84, (uint32_t)hdr_sz);
    wr16(rom + 0x15E, calc_crc16(rom, 0x15E));

    free_boot_image();
    dlp.boot_rom = rom;
    dlp.boot_rom_size = total;

    /* Populate MBParam (0x027FFC40) for MB_GetMultiBootParentBssDesc() */
    memset(dlp.mb_param, 0, sizeof(dlp.mb_param));
    wr16(dlp.mb_param + 0x00, MB_TYPE_MULTIBOOT);
    uint8_t *b = dlp.mb_param + 0x02;
    wr16(b + 0x00, 31u); /* length in halfwords */
    wr16(b + 0x02, 0x0010u);
    memcpy(b + 0x04, h->bssid, 6);
    wr16(b + 0x0A, 6u);
    wr32(b + 0x0C, h->ggid);
    wr16(b + 0x10, h->tgid);
    wr16(b + 0x2C, 0x0021u);
    wr16(b + 0x2E, 0x0003u);
    wr16(b + 0x30, 0x0003u);
    wr16(b + 0x32, 100u);
    wr16(b + 0x34, 1u);
    wr16(b + 0x36, h->channel ? h->channel : 7u);
    return 1;
}

/* --------------------------------------------------------------------------
 * MB_COMM Protocol Handler (WM_PORT_BT)
 * -------------------------------------------------------------------------- */

static void handle_mb_parent_packet(const dlp_host_entry_t *h,
                                    const uint8_t *data, size_t len) {
    if (len < 1u)
        return;
    uint8_t type = data[0];
    const uint8_t *body = data + 1;
    size_t body_len = len - 1u;

    switch (type) {
    case MB_COMM_TYPE_PARENT_SENDSTART:
        dlp.got_sendstart = 1;
        if (dlp.state == DLP_STATE_CONNECTING || dlp.state == DLP_STATE_REQUESTING) {
            dlp.state = DLP_STATE_REQUESTING;
            snprintf(dlp.status_text, sizeof(dlp.status_text), "Requesting file...");
            send_mb_filereq_piece(h);
        }
        break;

    case MB_COMM_TYPE_PARENT_KICKREQ:
        dlp.state = DLP_STATE_ERROR;
        snprintf(dlp.status_text, sizeof(dlp.status_text), "Host declined request");
        break;

    case MB_COMM_TYPE_PARENT_MEMBER_FULL:
        dlp.state = DLP_STATE_ERROR;
        snprintf(dlp.status_text, sizeof(dlp.status_text), "Host lobby is full");
        break;

    case MB_COMM_TYPE_PARENT_DL_FILEINFO: {
        if (dlp.got_dlinfo || body_len < 60u)
            break;
        dlp.arm9_entry = rd32(body + 0);
        dlp.arm7_entry = rd32(body + 4);

        uint16_t pmax = h->parent_max_size ? h->parent_max_size : 256u;
        uint16_t bsize = (pmax > 6u) ? (uint16_t)(pmax - 6u) : 250u;
        dlp.block_size = bsize;

        uint32_t total_blocks = 0;
        uint32_t total_bytes = 0;
        for (int i = 0; i < 3; i++) {
            const uint8_t *s = body + 12 + (size_t)i * 16u;
            dlp.seg[i].recv_addr = rd32(s + 0);
            dlp.seg[i].load_addr = rd32(s + 4);
            dlp.seg[i].size = rd32(s + 8);
            dlp.seg[i].target = rd32(s + 12) & 1u;
            if (dlp.seg[i].size > DLP_MAX_ROM_SIZE) {
                dlp.state = DLP_STATE_ERROR;
                snprintf(dlp.status_text, sizeof(dlp.status_text), "Invalid segment size");
                return;
            }
            dlp.seg_head_block[i] = total_blocks;
            uint32_t seg_blocks = (dlp.seg[i].size + bsize - 1u) / bsize;
            total_blocks += seg_blocks;
            total_bytes += dlp.seg[i].size;
            free(dlp.seg_buf[i]);
            dlp.seg_buf[i] = (uint8_t *)calloc(1, dlp.seg[i].size ? dlp.seg[i].size : 1u);
            if (!dlp.seg_buf[i]) {
                dlp.state = DLP_STATE_ERROR;
                snprintf(dlp.status_text, sizeof(dlp.status_text), "Out of memory");
                return;
            }
        }
        if (total_blocks == 0 || total_blocks >= 32768u) {
            dlp.state = DLP_STATE_ERROR;
            snprintf(dlp.status_text, sizeof(dlp.status_text), "Invalid block count");
            return;
        }
        dlp.total_blocks = (uint16_t)total_blocks;
        dlp.got_blocks = 0;
        dlp.recv_bitmap_bytes = (total_blocks + 7u) / 8u;
        free(dlp.recv_bitmap);
        dlp.recv_bitmap = (uint8_t *)calloc(1, dlp.recv_bitmap_bytes);
        dlp.got_dlinfo = 1;
        dlp.state = DLP_STATE_DOWNLOADING;
        snprintf(dlp.status_text, sizeof(dlp.status_text),
                 "Downloading (%u KB)...", (unsigned)(total_bytes / 1024u));
        {
            const nds_platform_t *plat = dlp_plat();
            if (plat && plat->log) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         "SeedlessDS: DLP dl_info fid=%u blocks=%u bsize=%u bytes=%u",
                         h->file_no, dlp.total_blocks, dlp.block_size, total_bytes);
                plat->log(plat->user, NDS_LOG_INFO, msg);
            }
        }

        uint8_t ack[3] = { MB_COMM_TYPE_CHILD_ACCEPT_FILEINFO, 0, 0 };
        send_mb_child_msg(h, ack, sizeof(ack));
        break;
    }

    case MB_COMM_TYPE_PARENT_DATA: {
        if (!dlp.got_dlinfo || body_len < 4u)
            break;
        dlp.got_first_data = 1;
        uint16_t fid = rd16(body + 0);
        uint16_t seqno = rd16(body + 2);
        const uint8_t *blk = body + 4;
        size_t blk_len = body_len - 4u;
        if (dlp.block_size && blk_len > dlp.block_size)
            blk_len = dlp.block_size;
        {
            static int pdata_log_cnt = 0;
            if (pdata_log_cnt < 8) {
                pdata_log_cnt++;
                const nds_platform_t *plat = dlp_plat();
                if (plat && plat->log) {
                    char msg[128];
                    snprintf(msg, sizeof(msg),
                             "SeedlessDS: DLP pdata fid=%u(exp=%u) seq=%u/%u got=%u blen=%zu",
                             fid, h->file_no, seqno, dlp.total_blocks, dlp.got_blocks, blk_len);
                    plat->log(plat->user, NDS_LOG_INFO, msg);
                }
            }
        }
        if (fid != h->file_no || seqno >= dlp.total_blocks)
            break;

        int seg_idx = 0;
        if (seqno >= dlp.seg_head_block[2])
            seg_idx = 2;
        else if (seqno >= dlp.seg_head_block[1])
            seg_idx = 1;

        uint32_t local_blk = seqno - dlp.seg_head_block[seg_idx];
        uint32_t off = local_blk * dlp.block_size;
        if (off < dlp.seg[seg_idx].size) {
            size_t avail = dlp.seg[seg_idx].size - off;
            size_t copy_len = blk_len < avail ? blk_len : avail;
            memcpy(dlp.seg_buf[seg_idx] + off, blk, copy_len);
        }

        if ((dlp.recv_bitmap[seqno >> 3] & (uint8_t)(1u << (seqno & 7u))) == 0u) {
            dlp.recv_bitmap[seqno >> 3] |= (uint8_t)(1u << (seqno & 7u));
            dlp.got_blocks++;
        }
        if (dlp.got_blocks >= dlp.total_blocks) {
            uint8_t stop[1] = { MB_COMM_TYPE_CHILD_STOPREQ };
            send_mb_child_msg(h, stop, sizeof(stop));
            snprintf(dlp.status_text, sizeof(dlp.status_text), "Waiting to boot...");
        } else {
            send_mb_continue(h);
        }
        break;
    }

    case MB_COMM_TYPE_PARENT_BOOTREQ: {
        if (!dlp.got_dlinfo || dlp.got_blocks < dlp.total_blocks)
            break;
        uint8_t ack[1] = { MB_COMM_TYPE_CHILD_BOOTREQ_ACCEPTED };
        send_mb_child_msg(h, ack, sizeof(ack));
        /* NitroSDK MB_Parent waits for WM_STATECODE_DISCONNECTED (802.11 Deauth)
         * before firing MB_COMM_PSTATE_BOOT_STARTABLE and restarting WM for the game. */
        if (h->is_wm_hle) {
            send_pwm_packet(PWM_MSG_DISCONNECT, (uint8_t)dlp.aid, 0,
                            h->mac, h->tgid, dlp.tx_seq++, h->ggid, NULL, 0);
        } else {
            uint8_t reason[2] = { 0x03, 0x00 };
            send_80211_mgmt(h, 0x0Cu, reason, sizeof(reason));
        }
        if (assemble_boot_rom(h)) {
            dlp.state = DLP_STATE_BOOT_READY;
            snprintf(dlp.status_text, sizeof(dlp.status_text), "Booting...");
        } else {
            dlp.state = DLP_STATE_ERROR;
            snprintf(dlp.status_text, sizeof(dlp.status_text), "Failed to assemble ROM");
        }
        break;
    }

    default:
        break;
    }
}

/* --------------------------------------------------------------------------
 * Incoming Packet Dispatch (802.11 + PWM)
 * -------------------------------------------------------------------------- */

static void handle_pwm_packet(const uint8_t *buf, size_t len) {
    if (len < 40u)
        return;
    uint8_t type = buf[4];
    uint8_t src_aid = buf[5];
    uint8_t port = buf[6];
    const uint8_t *src_mac = buf + 8;
    uint16_t tgid = rd16(buf + 20);
    uint32_t ggid = rd32(buf + 24);
    uint16_t payload_len = rd16(buf + 36);
    if ((size_t)40u + payload_len > len)
        return;
    const uint8_t *payload = buf + 40;

    if (type == PWM_MSG_BEACON && payload_len >= 0x50u) {
        uint8_t attr = payload[0x4B];
        if ((attr & 0x02u) == 0u) /* Require WM_ATTR_FLAG_MB */
            return;
        int idx = find_or_alloc_host(src_mac, ggid);
        if (idx < 0)
            return;
        dlp_host_entry_t *h = &dlp.hosts[idx];
        h->is_wm_hle = 1;
        h->tgid = tgid;
        h->channel = rd16(payload + 0x36);
        h->parent_max_size = rd16(payload + 0x4C);
        h->child_max_size = rd16(payload + 0x4E);
        uint8_t ugi_len = payload[0x4A];
        if (ugi_len > 0 && (size_t)0x50u + ugi_len <= payload_len)
            parse_mb_user_game_info(h, payload + 0x50, ugi_len);
        populate_fallback_name(h);
        h->last_seen_ms = now_ms();
        return;
    }

    if (dlp.active_host_index < 0 || dlp.active_host_index >= DLP_MAX_HOSTS)
        return;
    dlp_host_entry_t *ah = &dlp.hosts[dlp.active_host_index];
    if (memcmp(src_mac, ah->mac, 6) != 0)
        return;

    if (type == PWM_MSG_JOIN_ACK && payload_len >= 2u) {
        dlp.aid = rd16(payload);
        if (dlp.state == DLP_STATE_CONNECTING) {
            dlp.state = DLP_STATE_REQUESTING;
            snprintf(dlp.status_text, sizeof(dlp.status_text), "Connected (AID %u)", dlp.aid);
        }
    } else if (type == PWM_MSG_JOIN_NAK || type == PWM_MSG_DISCONNECT) {
        if (dlp.state != DLP_STATE_BOOT_READY) {
            dlp.state = DLP_STATE_ERROR;
            snprintf(dlp.status_text, sizeof(dlp.status_text), "Disconnected by host");
        }
    } else if (type == PWM_MSG_PORT_DATA && src_aid == 0 && port == DLP_MB_PORT &&
               payload_len >= 2u && dlp.state != DLP_STATE_BOOT_READY) {
        uint16_t dest_bitmap = rd16(payload);
        if (dlp.aid == 0 || (dest_bitmap & (1u << dlp.aid)) != 0u)
            handle_mb_parent_packet(ah, payload + 2, payload_len - 2u);
    } else if (type == PWM_MSG_BULK_STREAM && src_aid == 0 &&
               payload_len >= DLP_BULK_HDR_SIZE &&
               dlp.got_dlinfo && dlp.state == DLP_STATE_DOWNLOADING) {
        dlp_bulk_hdr_t bh;
        dlp_bulk_read_hdr(payload, &bh);
        uint32_t expected_total = dlp.seg[0].size + dlp.seg[1].size + dlp.seg[2].size;
        if (bh.kind != DLP_BULK_KIND_DLP_SEG || bh.fid != ah->file_no ||
            bh.raw_len == 0u || bh.raw_len > DLP_BULK_RAW_MAX ||
            bh.total_size != expected_total ||
            (uint64_t)bh.offset + bh.raw_len > expected_total) {
            return;
        }
        const uint8_t *body = payload + DLP_BULK_HDR_SIZE;
        size_t body_len = (size_t)payload_len - DLP_BULK_HDR_SIZE;
        uint8_t raw[DLP_BULK_RAW_MAX];
        const uint8_t *src = body;
        if (bh.flags & DLP_BULK_FLAG_COMPRESSED) {
            if (dlp_stream_decompress(body, body_len, raw, bh.raw_len) != bh.raw_len)
                return;
            src = raw;
        } else if (body_len < bh.raw_len) {
            return;
        }

        uint32_t copied = 0u;
        uint32_t cur = bh.offset;
        while (copied < bh.raw_len) {
            uint32_t seg_start = 0u;
            int seg_idx = 0;
            if (cur >= dlp.seg[0].size + dlp.seg[1].size) {
                seg_idx = 2;
                seg_start = dlp.seg[0].size + dlp.seg[1].size;
            } else if (cur >= dlp.seg[0].size) {
                seg_idx = 1;
                seg_start = dlp.seg[0].size;
            }
            uint32_t in_seg = cur - seg_start;
            uint32_t seg_rem = dlp.seg[seg_idx].size - in_seg;
            uint32_t take = bh.raw_len - copied;
            if (take > seg_rem)
                take = seg_rem;
            if (dlp.seg_buf[seg_idx] && take > 0u)
                memcpy(dlp.seg_buf[seg_idx] + in_seg, src + copied, take);
            copied += take;
            cur += take;
        }

        dlp.bulk_active = 1u;
        dlp.got_first_data = 1u;
        if (bh.offset == dlp.bulk_next_off) {
            dlp.bulk_next_off += bh.raw_len;
            dlp.bulk_bytes_got = dlp.bulk_next_off;
        } else if (bh.offset < dlp.bulk_next_off &&
                   bh.offset + bh.raw_len > dlp.bulk_next_off) {
            dlp.bulk_next_off = bh.offset + bh.raw_len;
            dlp.bulk_bytes_got = dlp.bulk_next_off;
        }
        if (dlp.bulk_bytes_got >= expected_total) {
            dlp.got_blocks = dlp.total_blocks;
            uint8_t stop[1] = { MB_COMM_TYPE_CHILD_STOPREQ };
            send_mb_child_msg(ah, stop, sizeof(stop));
            snprintf(dlp.status_text, sizeof(dlp.status_text), "Waiting to boot...");
        } else if (expected_total > 0u) {
            uint16_t est = (uint16_t)(((uint64_t)dlp.bulk_bytes_got * dlp.total_blocks) / expected_total);
            if (est > dlp.got_blocks && est < dlp.total_blocks)
                dlp.got_blocks = est;
        }
    }
}

static void handle_80211_beacon(const uint8_t *mac, size_t mac_len) {
    if (mac_len < 36u)
        return;
    const uint8_t *src_mac = mac + 10;
    const uint8_t *bssid = mac + 16;
    uint16_t channel = 7u;
    const uint8_t *ie = mac + 36;
    size_t rem = mac_len - 36u;

    while (rem >= 2u) {
        uint8_t id = ie[0];
        uint8_t ilen = ie[1];
        if ((size_t)2u + ilen > rem)
            break;
        if (id == 3u && ilen >= 1u)
            channel = ie[2];
        if (id == 0xDDu && ilen >= 24u &&
            ie[2] == 0x00u && ie[3] == 0x09u && ie[4] == 0xBFu && ie[5] == 0x00u) {
            /* Nintendo Vendor IE: 4-byte OUI + 2-byte stepping + 2-byte LCDC + WMGameInfo */
            const uint8_t *gi = ie + 10;
            size_t gi_len = ilen - 8u;
            if (gi_len >= 16u) {
                uint8_t attr = gi[11];
                if ((attr & 0x02u) == 0u) /* Require WM_ATTR_FLAG_MB */
                    goto next_ie;
                uint32_t ggid = rd32(gi + 4);
                int idx = find_or_alloc_host(src_mac, ggid);
                if (idx >= 0) {
                    dlp_host_entry_t *h = &dlp.hosts[idx];
                    memcpy(h->bssid, bssid, 6);
                    h->is_wm_hle = 0;
                    h->tgid = rd16(gi + 8);
                    h->channel = channel;
                    h->parent_max_size = rd16(gi + 12);
                    h->child_max_size = rd16(gi + 14);
                    uint8_t ugi_len = gi[10];
                    if (!h->logged_beacon) {
                        h->logged_beacon = 1;
                        const nds_platform_t *plat = dlp_plat();
                        if (plat && plat->log) {
                            char msg[160];
                            snprintf(msg, sizeof(msg),
                                     "SeedlessDS: DLP beacon ggid=%08x attr=%02x ugi=%u ch=%u pmax=%u cmax=%u hdr=%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
                                     ggid, attr, ugi_len, channel, h->parent_max_size, h->child_max_size,
                                     ugi_len > 0 ? gi[16] : 0, ugi_len > 1 ? gi[17] : 0,
                                     ugi_len > 2 ? gi[18] : 0, ugi_len > 3 ? gi[19] : 0,
                                     ugi_len > 4 ? gi[20] : 0, ugi_len > 5 ? gi[21] : 0,
                                     ugi_len > 10 ? gi[26] : 0, ugi_len > 11 ? gi[27] : 0);
                            plat->log(plat->user, NDS_LOG_INFO, msg);
                        }
                    }
                    if (ugi_len > 0 && (size_t)16u + ugi_len <= gi_len)
                        parse_mb_user_game_info(h, gi + 16, ugi_len);
                    populate_fallback_name(h);
                    h->last_seen_ms = now_ms();
                }
            }
        }
next_ie:
        ie += 2u + ilen;
        rem -= 2u + ilen;
    }
}

static void handle_80211_packet(const uint8_t *buf, size_t len) {
    if (len < 12u + 24u)
        return;
    const uint8_t *mac = buf + 12;
    size_t mac_len = len - 12u;
    uint16_t fc = rd16(mac);
    uint8_t ftype = (uint8_t)((fc >> 2) & 3u);
    uint8_t subtype = (uint8_t)((fc >> 4) & 0x0fu);

    if (ftype == 0u && subtype == 8u) {
        handle_80211_beacon(mac, mac_len);
        return;
    }

    if (dlp.active_host_index < 0 || dlp.active_host_index >= DLP_MAX_HOSTS)
        return;
    dlp_host_entry_t *ah = &dlp.hosts[dlp.active_host_index];
    if (memcmp(mac + 16, ah->bssid, 6) != 0)
        return;

    if (ftype == 0u && subtype == 11u) {
        /* Auth response -> send AssocReq with 32-byte NitroSDK SSID (ggid+tgid) + Supported Rates */
        uint8_t assoc_body[42];
        memset(assoc_body, 0, sizeof(assoc_body));
        wr16(assoc_body + 0, 0x0021u);
        wr16(assoc_body + 2, 1u);
        assoc_body[4] = 0x00u; /* SSID IE */
        assoc_body[5] = 0x20u; /* 32 bytes */
        wr32(assoc_body + 6, ah->ggid);
        wr16(assoc_body + 10, ah->tgid);
        assoc_body[38] = 0x01u; /* Supported Rates IE */
        assoc_body[39] = 0x02u;
        assoc_body[40] = 0x82u; /* 1 Mbps */
        assoc_body[41] = 0x84u; /* 2 Mbps */
        send_80211_mgmt(ah, 0u, assoc_body, sizeof(assoc_body));
    } else if (ftype == 0u && subtype == 1u && mac_len >= 30u) {
        /* AssocResp -> Status at +26, AID at +28 */
        uint16_t status = rd16(mac + 26);
        uint16_t aid = rd16(mac + 28) & 0x0fffu;
        const nds_platform_t *plat = dlp_plat();
        if (plat && plat->log) {
            char msg[96];
            snprintf(msg, sizeof(msg), "SeedlessDS: DLP assoc_resp status=%u aid=%u", status, aid);
            plat->log(plat->user, NDS_LOG_INFO, msg);
        }
        if (status != 0u) {
            dlp.state = DLP_STATE_ERROR;
            snprintf(dlp.status_text, sizeof(dlp.status_text), "Assoc rejected (%u)", status);
            return;
        }
        dlp.aid = aid ? aid : 1u;
        if (dlp.state == DLP_STATE_CONNECTING) {
            dlp.state = DLP_STATE_REQUESTING;
            snprintf(dlp.status_text, sizeof(dlp.status_text), "Connected (AID %u)", dlp.aid);
        }
    } else if (ftype == 2u && mac_len >= 28u) {
        int is_mp_cmd = (memcmp(mac + 4, "\x03\x09\xbf\x00\x00\x00", 6) == 0);
        if (is_mp_cmd) {
            dlp.last_mp_cmd_ch = buf[9];
            dlp.replied_this_cmd = 0;
            if (!dlp.logged_mp_cmd && mac_len >= 34u) {
                dlp.logged_mp_cmd = 1;
                const nds_platform_t *plat = dlp_plat();
                if (plat && plat->log) {
                    char msg[160];
                    snprintf(msg, sizeof(msg),
                             "SeedlessDS: DLP mp_cmd len=%zu ch=%u b=%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
                             mac_len, buf[9],
                             mac[24], mac[25], mac[26], mac[27],
                             mac[28], mac[29], mac[30], mac[31],
                             mac[32], mac[33],
                             mac_len > 34 ? mac[34] : 0, mac_len > 35 ? mac[35] : 0);
                    plat->log(plat->user, NDS_LOG_INFO, msg);
                }
            }
            if (mac_len >= 35u) {
                uint8_t port = (uint8_t)(mac[29] & 0x0fu);
                if (port == DLP_MB_PORT)
                    handle_mb_parent_packet(ah, mac + 30, mac_len - 34u);
            }
            /* Acknowledge MP_CMD if handle_mb_parent_packet didn't already send a reply */
            if (!dlp.replied_this_cmd) {
                if (dlp.state == DLP_STATE_REQUESTING && dlp.got_sendstart && !dlp.got_dlinfo) {
                    send_mb_filereq_piece(ah);
                } else if (dlp.state == DLP_STATE_DOWNLOADING && dlp.got_dlinfo && !dlp.got_first_data) {
                    uint8_t ack[3] = { MB_COMM_TYPE_CHILD_ACCEPT_FILEINFO, 0, 0 };
                    send_mb_child_msg(ah, ack, sizeof(ack));
                } else if (dlp.state == DLP_STATE_DOWNLOADING && dlp.got_first_data) {
                    if (dlp.got_blocks >= dlp.total_blocks) {
                        uint8_t stop[1] = { MB_COMM_TYPE_CHILD_STOPREQ };
                        send_mb_child_msg(ah, stop, sizeof(stop));
                    } else {
                        send_mb_continue(ah);
                    }
                } else {
                    send_80211_mp_reply(ah, NULL, 0u);
                }
            }
        } else {
            uint8_t port = (uint8_t)(mac[25] & 0x0fu);
            if (port == DLP_MB_PORT && mac_len >= 31u)
                handle_mb_parent_packet(ah, mac + 26, mac_len - 30u);
        }
    }
}

void dlp_client_feed_packet(uint32_t kind, const uint8_t *data, size_t len) {
    (void)kind;
    if (!data || len < 4u)
        return;
    if (len >= 40u && data[0] == PWM_MAGIC_0 && data[1] == PWM_MAGIC_1 &&
        data[2] == PWM_MAGIC_2 && data[3] == PWM_MAGIC_3) {
        handle_pwm_packet(data, len);
    } else {
        handle_80211_packet(data, len);
    }
}

int dlp_client_join(int host_index) {
    if (host_index < 0 || host_index >= DLP_MAX_HOSTS || !dlp.hosts[host_index].valid)
        return 0;
    free_transfer_buffers();
    free_boot_image();
    ensure_wireless_started();

    dlp.active_host_index = host_index;
    dlp.selected_index = host_index;
    dlp.state = DLP_STATE_CONNECTING;
    dlp.aid = 0;
    dlp.got_sendstart = 0;
    dlp.got_dlinfo = 0;
    dlp.got_first_data = 0;
    dlp.got_blocks = 0;
    dlp.total_blocks = 0;
    dlp.filereq_piece = 0;
    dlp.state_ts_ms = now_ms();
    dlp.last_tx_ms = 0;
    snprintf(dlp.status_text, sizeof(dlp.status_text), "Connecting to host...");

    const dlp_host_entry_t *h = &dlp.hosts[host_index];
    if (h->is_wm_hle) {
        uint8_t join_req[2] = { (uint8_t)dlp.nick_len, dlp.fav_color };
        send_pwm_packet(PWM_MSG_JOIN_REQ, 0, 0, h->mac, h->tgid, 0, h->ggid,
                        join_req, sizeof(join_req));
    } else {
        uint8_t auth_body[6] = { 0, 0, 1, 0, 0, 0 };
        send_80211_mgmt(h, 11u, auth_body, sizeof(auth_body));
    }
    return 1;
}

void dlp_client_tick(void) {
    if (!dlp.initialized)
        return;

    const nds_platform_t *plat = dlp_plat();
    if (plat && plat->network.wireless_receive_host_packet) {
        uint8_t buf[8192];
        nds_wireless_rx_kind_t kind = NDS_WIRELESS_RX_FRAME;
        uint64_t ts = 0;
        for (int i = 0; i < 256; i++) {
            int n = plat->network.wireless_receive_host_packet(
                plat->user, buf, sizeof(buf), &ts, &kind, 0);
            if (n <= 0)
                break;
            if (kind == NDS_WIRELESS_RX_HOST_COMMAND)
                dlp.last_mp_cmd_ts = ts;
            dlp_client_feed_packet((uint32_t)kind, buf, (size_t)n);
        }
    }

    uint64_t t = now_ms();
    for (int i = 0; i < DLP_MAX_HOSTS; i++) {
        if (dlp.hosts[i].valid && i != dlp.active_host_index &&
            t - dlp.hosts[i].last_seen_ms > DLP_HOST_EXPIRE_MS) {
            dlp.hosts[i].valid = 0;
        }
    }

    if (dlp.active_host_index >= 0 && dlp.active_host_index < DLP_MAX_HOSTS &&
        (dlp.state == DLP_STATE_CONNECTING ||
         dlp.state == DLP_STATE_REQUESTING ||
         dlp.state == DLP_STATE_DOWNLOADING)) {
        const dlp_host_entry_t *h = &dlp.hosts[dlp.active_host_index];
        if ((dlp.state == DLP_STATE_CONNECTING || dlp.state == DLP_STATE_REQUESTING) &&
            !dlp.got_dlinfo && (t - dlp.state_ts_ms >= 5000u)) {
            dlp.state = DLP_STATE_ERROR;
            snprintf(dlp.status_text, sizeof(dlp.status_text), "Host did not respond");
            return;
        }
        if (h->is_wm_hle &&
            (dlp.state == DLP_STATE_REQUESTING || dlp.state == DLP_STATE_DOWNLOADING) &&
            t - dlp.last_tx_ms >= 16u) {
            dlp.last_tx_ms = t;
            if (dlp.state == DLP_STATE_REQUESTING && dlp.got_sendstart && !dlp.got_dlinfo) {
                send_mb_filereq_piece(h);
            } else if (dlp.state == DLP_STATE_DOWNLOADING && dlp.got_dlinfo && !dlp.got_first_data) {
                uint8_t ack[3] = { MB_COMM_TYPE_CHILD_ACCEPT_FILEINFO, 0, 0 };
                send_mb_child_msg(h, ack, sizeof(ack));
            } else if (dlp.state == DLP_STATE_DOWNLOADING && dlp.got_first_data) {
                if (dlp.got_blocks >= dlp.total_blocks) {
                    uint8_t stop[1] = { MB_COMM_TYPE_CHILD_STOPREQ };
                    send_mb_child_msg(h, stop, sizeof(stop));
                } else if (!dlp.bulk_active) {
                    send_mb_continue(h);
                }
            }
        }
    }
}

void dlp_client_get_status(dlp_status_t *out) {
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->state = dlp.state;
    int count = 0;
    for (int i = 0; i < DLP_MAX_HOSTS; i++) {
        if (dlp.hosts[i].valid)
            count++;
    }
    out->host_count = count;
    out->selected_index = dlp.selected_index;
    out->got_blocks = dlp.got_blocks;
    out->total_blocks = dlp.total_blocks;
    out->bytes_received = (uint32_t)dlp.got_blocks * dlp.block_size;
    out->bytes_total = dlp.seg[0].size + dlp.seg[1].size + dlp.seg[2].size;
    snprintf(out->status_text, sizeof(out->status_text), "%s", dlp.status_text);
}

int dlp_client_get_host(int idx, dlp_host_entry_t *out) {
    if (idx < 0 || idx >= DLP_MAX_HOSTS || !dlp.hosts[idx].valid || !out)
        return 0;
    *out = dlp.hosts[idx];
    return 1;
}

int dlp_client_get_local_name(uint16_t *out, size_t cap, size_t *len) {
    size_t n = dlp.nick_len;
    if (n > cap)
        n = cap;
    if (out && n > 0)
        memcpy(out, dlp.nick, n * sizeof(*out));
    if (len)
        *len = n;
    return n > 0;
}

int dlp_client_get_local_message(uint16_t *out, size_t cap, size_t *len) {
    size_t n = dlp.message_len;
    if (n > cap)
        n = cap;
    if (out && n > 0)
        memcpy(out, dlp.message, n * sizeof(*out));
    if (len)
        *len = n;
    return n > 0;
}

int dlp_client_take_boot_image(const uint8_t **rom_data, size_t *rom_size,
                                uint8_t *mb_param_64) {
    if (dlp.state != DLP_STATE_BOOT_READY || !dlp.boot_rom || dlp.boot_rom_size < 0x200u)
        return 0;
    if (rom_data)
        *rom_data = dlp.boot_rom;
    if (rom_size)
        *rom_size = dlp.boot_rom_size;
    if (mb_param_64)
        memcpy(mb_param_64, dlp.mb_param, DLP_MBPARAM_SIZE);
    return 1;
}
