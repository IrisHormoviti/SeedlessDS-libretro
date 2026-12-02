#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "wm_hle.h"
#include "core/nds_state.h"
#include "core/sched.h"
#include "cart/cart.h"
#include "cpu/arm.h"
#include "ipc.h"
#include "seedlessds/platform.h"

static void wm_diag_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* --------------------------------------------------------------------------
 * NitroSDK PXI / WVR / WM Constants
 * -------------------------------------------------------------------------- */

#define PXI_FIFO_TAG_WM   10u
#define PXI_FIFO_TAG_WVR  15u

#define WVR_PXI_COMMAND_STARTUP   0x00010000u
#define WVR_PXI_COMMAND_TERMINATE 0x00020000u
#define WVR_RESULT_SUCCESS        0u

enum {
    WM_APIID_INITIALIZE       = 0,
    WM_APIID_RESET            = 1,
    WM_APIID_END              = 2,
    WM_APIID_ENABLE           = 3,
    WM_APIID_DISABLE          = 4,
    WM_APIID_POWER_ON         = 5,
    WM_APIID_POWER_OFF        = 6,
    WM_APIID_SET_P_PARAM      = 7,
    WM_APIID_START_PARENT     = 8,
    WM_APIID_END_PARENT       = 9,
    WM_APIID_START_SCAN       = 10,
    WM_APIID_END_SCAN         = 11,
    WM_APIID_START_CONNECT    = 12,
    WM_APIID_DISCONNECT       = 13,
    WM_APIID_START_MP         = 14,
    WM_APIID_SET_MP_DATA      = 15,
    WM_APIID_END_MP           = 16,
    WM_APIID_START_DCF        = 17,
    WM_APIID_SET_DCF_DATA     = 18,
    WM_APIID_END_DCF          = 19,
    WM_APIID_SET_WEPKEY       = 20,
    WM_APIID_START_KS         = 21,
    WM_APIID_END_KS           = 22,
    WM_APIID_GET_KEYSET       = 23,
    WM_APIID_SET_GAMEINFO     = 24,
    WM_APIID_SET_BEACON_IND   = 25,
    WM_APIID_SET_LIFETIME     = 29,
    WM_APIID_MEASURE_CHANNEL  = 30,
    WM_APIID_INIT_W_COUNTER   = 31,
    WM_APIID_GET_W_COUNTER    = 32,
    WM_APIID_SET_ENTRY        = 33,
    WM_APIID_SET_MP_PARAMETER = 35,
    WM_APIID_SET_BEACON_PERIOD= 36,
    WM_APIID_START_SCAN_EX    = 38,
    WM_APIID_SET_WEPKEY_EX    = 39,
    WM_APIID_SET_PS_MODE      = 40,
    WM_APIID_INDICATION       = 128,
    WM_APIID_PORT_SEND        = 129,
    WM_APIID_PORT_RECV        = 130,
};

enum {
    WM_ERRCODE_SUCCESS        = 0,
    WM_ERRCODE_FAILED         = 1,
    WM_ERRCODE_NO_ENTRY       = 11,
    WM_ERRCODE_OVER_MAX_ENTRY = 12,
};

enum {
    WM_STATECODE_PARENT_START       = 0,
    WM_STATECODE_SCAN_START         = 3,
    WM_STATECODE_PARENT_NOT_FOUND   = 4,
    WM_STATECODE_PARENT_FOUND       = 5,
    WM_STATECODE_CONNECT_START      = 6,
    WM_STATECODE_CONNECTED          = 7,
    WM_STATECODE_DISCONNECTED       = 9,
    WM_STATECODE_MP_START           = 10,
    WM_STATECODE_MPEND_IND          = 11,
    WM_STATECODE_MP_IND             = 12,
    WM_STATECODE_PORT_SEND          = 20,
    WM_STATECODE_PORT_RECV          = 21,
};

enum {
    WM_STATE_READY     = 0,
    WM_STATE_STOP      = 1,
    WM_STATE_IDLE      = 2,
    WM_STATE_SCAN      = 5,
    WM_STATE_CONNECT   = 6,
    WM_STATE_PARENT    = 7,
    WM_STATE_CHILD     = 8,
    WM_STATE_MP_PARENT = 9,
    WM_STATE_MP_CHILD  = 10,
};

/* WMStatus 32-bit guest struct offsets (verified against MKDS AMCE/AMCP arm9.bin) */
#define WM_STATUS_SIZE                0x400u
#define WM_STATUS_OFF_STATE           0x000u
#define WM_STATUS_OFF_MP_FLAG         0x00Cu
#define WM_STATUS_OFF_WL_VERSION      0x020u
#define WM_STATUS_OFF_MAC_VERSION     0x028u
#define WM_STATUS_OFF_RF_VERSION      0x02Au
#define WM_STATUS_OFF_MP_MIN_FREQ     0x038u
#define WM_STATUS_OFF_MP_FREQ         0x03Au
#define WM_STATUS_OFF_MP_MAX_FREQ     0x03Cu
#define WM_STATUS_OFF_MP_RECV_SIZE_B  0x046u
#define WM_STATUS_OFF_MP_RECV_BUF0    0x048u
#define WM_STATUS_OFF_MP_RECV_BUF1    0x04Cu
#define WM_STATUS_OFF_MP_SEND_BUF     0x050u
#define WM_STATUS_OFF_MP_SEND_SIZE_B  0x054u
#define WM_STATUS_OFF_MP_READY_BITMAP 0x086u
#define WM_STATUS_OFF_CURR_TGID       0x0B6u
#define WM_STATUS_OFF_LINK_LEVEL      0x0B8u
#define WM_STATUS_OFF_BEACON_IND_FLAG 0x0BEu
#define WM_STATUS_OFF_PWR_MGT_MODE    0x0C2u
#define WM_STATUS_OFF_MAC_ADDRESS     0x0DCu
#define WM_STATUS_OFF_MODE            0x0E2u
#define WM_STATUS_OFF_PPARAM          0x0E4u
#define WM_STATUS_OFF_CHILD_MAC       0x124u
#define WM_STATUS_OFF_CHILD_BITMAP    0x17Eu
#define WM_STATUS_OFF_AID             0x184u
#define WM_STATUS_OFF_PARENT_MAC      0x186u
#define WM_STATUS_OFF_MP_SEND_SIZE    0x18Cu
#define WM_STATUS_OFF_MP_MAX_SEND     0x18Eu
#define WM_STATUS_OFF_MP_MAX_RECV     0x190u
#define WM_STATUS_OFF_MP_RECV_SIZE    0x192u
#define WM_STATUS_OFF_MP_PARENT_SIZE  0x194u
#define WM_STATUS_OFF_MP_CHILD_SIZE   0x196u
#define WM_STATUS_OFF_MP_PARENT_MAX   0x198u
#define WM_STATUS_OFF_MP_CHILD_MAX    0x19Au
#define WM_STATUS_OFF_ENABLE_CHANNEL  0x1F0u
#define WM_STATUS_OFF_ALLOWED_CHANNEL 0x1F2u

#define WM_FIFO_BUF_SIZE              256u
#define WM_BSS_DESC_SIZE              0xC0u
#define WM_GAME_INFO_SIZE             0x80u
#define WM_PARENT_PARAM_SIZE          0x40u
#define WM_USER_GAME_INFO_MAX         112u
#define WM_MAX_CHILDREN               15u
#define WM_PORT_DATA_MAX              512u
#define WM_PORT_DS                    12u
#define WM_API_REQUEST_ACCEPTED       0x8000u
#define OS_SYSWORK_PXI_CHECKER_ARM7   0x027fff8cu
#define PORT12_STAGING_CAP            16u

/* --------------------------------------------------------------------------
 * LAN Wire Protocol ("PWM\x01")
 * -------------------------------------------------------------------------- */

#define PWM_MAGIC_0 'P'
#define PWM_MAGIC_1 'W'
#define PWM_MAGIC_2 'M'
#define PWM_MAGIC_3 0x01u

enum {
    PWM_MSG_BEACON     = 1,
    PWM_MSG_JOIN_REQ   = 2,
    PWM_MSG_JOIN_ACK   = 3,
    PWM_MSG_JOIN_NAK   = 4,
    PWM_MSG_DISCONNECT = 5,
    PWM_MSG_PORT_DATA  = 6,
    PWM_MSG_PING       = 7,
    PWM_MSG_PONG       = 8,
};

typedef struct pwm_wire_hdr {
    uint8_t  magic[4];
    uint8_t  type;
    uint8_t  src_aid;
    uint8_t  port;
    uint8_t  flags;
    uint8_t  src_mac[6];
    uint8_t  dst_mac[6];
    uint16_t tgid;
    uint16_t seq;
    uint32_t ggid;
    uint32_t tx_ts_ms;
    uint32_t echo_ts_ms;
    uint16_t payload_len;
    uint16_t reserved;
} pwm_wire_hdr_t;

/* --------------------------------------------------------------------------
 * Internal PXI Callback Queue
 * -------------------------------------------------------------------------- */

#define PWM_CB_QUEUE_CAP 64u

typedef struct pwm_cb_entry {
    uint8_t  tag;
    uint8_t  err;
    uint8_t  has_payload;
    uint8_t  is_port_recv;
    uint32_t word_data;
    uint16_t payload_len;
    uint16_t port_data_len;
    uint8_t  payload[WM_FIFO_BUF_SIZE];
    uint8_t  port_data[WM_PORT_DATA_MAX];
} pwm_cb_entry_t;

typedef struct port12_staged_pkt {
    uint16_t seq_no;
    uint16_t data_len;
    uint8_t  data[64];
} port12_staged_pkt_t;

typedef struct port12_cli_staged_pkt {
    uint16_t src_aid;
    uint16_t seq_no;
    uint16_t data_len;
    uint8_t  src_mac[6];
    uint8_t  data[WM_PORT_DATA_MAX];
} port12_cli_staged_pkt_t;

/* --------------------------------------------------------------------------
 * State
 * -------------------------------------------------------------------------- */

static int g_wm_hle_mode = WM_HLE_MODE_AUTO;
static int g_wm_hle_delay_frames = 0; /* 0 = auto, 2..8 = fixed target frames */

static struct {
    uint8_t  initialized;
    uint8_t  wireless_started;
    uint8_t  my_mac[6];
    uint8_t  parent_mac[6];
    uint16_t state;
    uint16_t aid;
    uint16_t child_bitmap;
    uint8_t  child_mac[WM_MAX_CHILDREN][6];
    uint16_t curr_tgid;
    uint16_t link_level;
    uint16_t beacon_ind_flag;

    uint32_t wm7_addr;
    uint32_t status_addr;
    uint32_t fifo7to9_addr;
    uint8_t  fifo7to9_slot;
    uint8_t  pxi_cooldown;

    /* Parent parameters */
    uint8_t  pparam_raw[WM_PARENT_PARAM_SIZE];
    uint8_t  user_game_info[WM_USER_GAME_INFO_MAX];
    uint16_t user_game_info_len;
    uint32_t ggid;
    uint16_t tgid;
    uint16_t entry_flag;
    uint16_t max_entry;
    uint16_t beacon_period;
    uint16_t channel;
    uint16_t parent_max_size;
    uint16_t child_max_size;
    uint8_t  mp_recv_buf_dirty;
    uint16_t port_send_pending_mask;
    uint8_t  port_send_cb[16][40];

    /* Scan state */
    uint8_t  scan_active;
    uint8_t  scan_ex;
    uint8_t  scan_found;
    uint16_t scan_channel;
    uint16_t scan_timeout_frames;
    uint32_t scan_buf_addr;
    uint16_t scan_buf_size;
    uint8_t  scan_bssid[6];

    /* Connect state */
    uint8_t  connect_pending;
    uint16_t connect_timeout_frames;
    uint32_t connect_ggid;
    uint16_t connect_tgid;
    uint16_t connect_parent_size;
    uint16_t connect_child_size;
    uint8_t  connect_ssid[24];

    /* MP state */
    uint8_t  mp_flag;
    uint16_t mp_freq;
    uint32_t mp_recv_buf_addr;
    uint16_t mp_recv_buf_size;
    uint32_t mp_send_buf_addr;
    uint16_t mp_send_buf_size;
    uint8_t  mp_recv_slot;
    uint16_t port_tx_seq[16];

    /* Port 12 DataSharing no-desync staged pre-buffer */
    uint8_t  port12_session_active;
    uint32_t port12_send_count;
    uint32_t port12_credits;
    uint32_t port12_delivered[WM_MAX_CHILDREN];
    port12_staged_pkt_t port12_q[WM_MAX_CHILDREN][PORT12_STAGING_CAP];
    uint8_t  port12_q_head[WM_MAX_CHILDREN];
    uint8_t  port12_q_tail[WM_MAX_CHILDREN];
    uint8_t  port12_q_count[WM_MAX_CHILDREN];
    uint32_t port12_cli_delivered;
    port12_cli_staged_pkt_t port12_cli_q[PORT12_STAGING_CAP];
    uint8_t  port12_cli_q_head;
    uint8_t  port12_cli_q_tail;
    uint8_t  port12_cli_q_count;

    /* Frame / RTT timers */
    uint32_t last_scanline;
    uint32_t frame_counter;
    uint32_t beacon_timer;
    uint32_t ping_timer;
    uint32_t rtt_ms;
    uint32_t rtt_var_ms;
    uint32_t port12_session_start_frame;
    uint8_t  port12_session_stalled;
    uint8_t  auto_backoff_frames;
    uint32_t last_port12_tx_frame;
    uint32_t last_port12_rx_frame;
    uint32_t last_stall_log_frame;
    uint32_t drop_log_count;

    /* Pending PXI callback queue */
    pwm_cb_entry_t cb_q[PWM_CB_QUEUE_CAP];
    uint32_t cb_read;
    uint32_t cb_write;
    uint32_t cb_count;
} wm;

/* --------------------------------------------------------------------------
 * Guest Main RAM & Little-Endian Helpers
 * -------------------------------------------------------------------------- */

static uint16_t rd_le16(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint16_t)b[0] | ((uint16_t)b[1] << 8);
}

static uint32_t rd_le32(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void wr_le16(void *p, uint16_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v & 0xffu);
    b[1] = (uint8_t)(v >> 8);
}

static void wr_le32(void *p, uint32_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v & 0xffu);
    b[1] = (uint8_t)((v >> 8) & 0xffu);
    b[2] = (uint8_t)((v >> 16) & 0xffu);
    b[3] = (uint8_t)((v >> 24) & 0xffu);
}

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

static int guest_read(bus_t *bus, uint32_t addr, void *dst, size_t len) {
    const uint8_t *src = guest_ram_ptr(bus, addr, len);
    if (!src)
        return 0;
    memcpy(dst, src, len);
    return 1;
}

static int guest_write(bus_t *bus, uint32_t addr, const void *src, size_t len) {
    uint8_t *dst = guest_ram_ptr(bus, addr, len);
    if (!dst)
        return 0;
    memcpy(dst, src, len);
    return 1;
}

static void guest_wr16(bus_t *bus, uint32_t addr, uint16_t v) {
    uint8_t buf[2];
    wr_le16(buf, v);
    guest_write(bus, addr, buf, 2);
}

static void guest_wr32(bus_t *bus, uint32_t addr, uint32_t v) {
    uint8_t buf[4];
    wr_le32(buf, v);
    guest_write(bus, addr, buf, 4);
}

static uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u));
}

static int popcount16(uint16_t v) {
    int c = 0;
    while (v) {
        c += (int)(v & 1u);
        v >>= 1;
    }
    return c;
}

/* --------------------------------------------------------------------------
 * Gating: MKDS (AMCE, AMCP, AMCJ, AMCK) in AUTO mode
 * -------------------------------------------------------------------------- */

static int is_mkds_game_code(uint32_t code) {
    return code == 0x45434d41u || /* AMCE (USA) */
           code == 0x50434d41u || /* AMCP (EUR) */
           code == 0x4a434d41u || /* AMCJ (JPN) */
           code == 0x4b434d41u;   /* AMCK (KOR) */
}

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
    if (frames > 12)
        frames = 12;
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
    return is_mkds_game_code(bus->cart->game_code);
}

/* --------------------------------------------------------------------------
 * Sync Virtual WM State -> Guest WMStatus
 * -------------------------------------------------------------------------- */

static void sync_guest_wm_status(bus_t *bus) {
    if (!wm.status_addr)
        return;

    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_STATE, wm.state);
    guest_wr32(bus, wm.status_addr + WM_STATUS_OFF_MP_FLAG, wm.mp_flag ? 1u : 0u);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_PARENT_SIZE, wm.parent_max_size);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_CHILD_SIZE, wm.child_max_size);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_PARENT_MAX, wm.parent_max_size);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_CHILD_MAX, wm.child_max_size);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_SEND_SIZE,
               wm.aid == 0 ? (uint16_t)(wm.parent_max_size + 4u) : (uint16_t)(wm.child_max_size + 2u));
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_RECV_SIZE,
               wm.aid == 0 ? (uint16_t)(wm.child_max_size + 2u) : (uint16_t)(wm.parent_max_size + 4u));
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_MAX_SEND,
               wm.aid == 0 ? (uint16_t)(wm.parent_max_size + 4u) : (uint16_t)(wm.child_max_size + 2u));
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_MAX_RECV,
               wm.aid == 0 ? (uint16_t)(wm.child_max_size + 2u) : (uint16_t)(wm.parent_max_size + 4u));
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_MIN_FREQ, wm.mp_freq ? wm.mp_freq : 1u);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_FREQ, wm.mp_freq ? wm.mp_freq : 1u);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_MAX_FREQ, 16u);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_RECV_SIZE_B, wm.mp_recv_buf_size);
    guest_wr32(bus, wm.status_addr + WM_STATUS_OFF_MP_RECV_BUF0, wm.mp_recv_buf_addr);
    guest_wr32(bus, wm.status_addr + WM_STATUS_OFF_MP_RECV_BUF1, wm.mp_recv_buf_addr);
    guest_wr32(bus, wm.status_addr + WM_STATUS_OFF_MP_SEND_BUF, wm.mp_send_buf_addr);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_SEND_SIZE_B, wm.mp_send_buf_size);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MP_READY_BITMAP,
               wm.aid == 0 ? wm.child_bitmap : 0x0001u);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_CURR_TGID, wm.curr_tgid);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_LINK_LEVEL, wm.link_level);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_BEACON_IND_FLAG, wm.beacon_ind_flag);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_PWR_MGT_MODE, wm.aid != 0 ? 1u : 0u);
    guest_write(bus, wm.status_addr + WM_STATUS_OFF_MAC_ADDRESS, wm.my_mac, 6);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_MODE,
               (wm.aid == 0 && (wm.state == WM_STATE_PARENT || wm.state == WM_STATE_MP_PARENT)) ? 1u : 2u);
    guest_write(bus, wm.status_addr + WM_STATUS_OFF_PPARAM, wm.pparam_raw, WM_PARENT_PARAM_SIZE);
    guest_write(bus, wm.status_addr + WM_STATUS_OFF_CHILD_MAC, wm.child_mac, sizeof(wm.child_mac));
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_CHILD_BITMAP, wm.child_bitmap);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_AID, wm.aid);
    guest_write(bus, wm.status_addr + WM_STATUS_OFF_PARENT_MAC, wm.parent_mac, 6);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_ENABLE_CHANNEL, 0x1041u);
    guest_wr16(bus, wm.status_addr + WM_STATUS_OFF_ALLOWED_CHANNEL, 0x1041u);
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
            wm_diag_log("SeedlessDS: WM_HLE DROP push_pxi_word_arm9 IPC_FIFO_FULL word=%08x flags=%02x",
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
            if ((cpu9->halt_flags & 6u) == 0u) {
                cpu9->irq_pending = (mir9->irq.ie & v) & (0u - mir9->irq.ime);
            }
        }
    }
}

static void queue_pxi_raw(uint8_t tag, uint8_t err, uint32_t data) {
    if (wm.cb_count >= PWM_CB_QUEUE_CAP) {
        if (wm.drop_log_count < 32u) {
            wm.drop_log_count++;
            wm_diag_log("SeedlessDS: WM_HLE DROP queue_pxi_raw cb_count=%u tag=%u data=%08x",
                        wm.cb_count, tag, data);
        }
        return;
    }
    pwm_cb_entry_t *e = &wm.cb_q[wm.cb_write];
    memset(e, 0, sizeof(*e));
    e->tag = tag;
    e->err = err;
    e->word_data = data;
    wm.cb_write = (wm.cb_write + 1u) % PWM_CB_QUEUE_CAP;
    wm.cb_count++;
}

static void queue_wm_cb(const void *cb, size_t len) {
    if (wm.cb_count >= PWM_CB_QUEUE_CAP || len > WM_FIFO_BUF_SIZE) {
        if (wm.drop_log_count < 32u) {
            wm.drop_log_count++;
            wm_diag_log("SeedlessDS: WM_HLE DROP queue_wm_cb cb_count=%u len=%zu",
                        wm.cb_count, len);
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

static void queue_wm_port_recv(uint16_t port, uint16_t src_aid, const uint8_t *src_mac,
                               uint16_t seq_no, const uint8_t *data, uint16_t data_len) {
    if (wm.cb_count >= PWM_CB_QUEUE_CAP || data_len > WM_PORT_DATA_MAX) {
        if (wm.drop_log_count < 32u) {
            wm.drop_log_count++;
            wm_diag_log("SeedlessDS: WM_HLE DROP queue_wm_port_recv port=%u cb_count=%u len=%u",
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
    wr_le16(p + 0x00, WM_APIID_PORT_RECV);
    wr_le16(p + 0x02, WM_ERRCODE_SUCCESS);
    wr_le16(p + 0x04, WM_STATECODE_PORT_RECV);
    wr_le16(p + 0x06, port);
    /* p + 0x08 (recvBuf) and p + 0x0C (data) filled on flush into mp_recvBuf */
    wr_le16(p + 0x10, data_len);
    wr_le16(p + 0x12, src_aid);
    if (src_mac)
        memcpy(p + 0x14, src_mac, 6);
    wr_le16(p + 0x1A, seq_no);
    wr_le16(p + 0x20, wm.aid);
    wr_le16(p + 0x22, wm.aid == 0 ? wm.child_bitmap : (uint16_t)(1u << wm.aid));
    wr_le16(p + 0x40, wm.aid == 0 ? wm.parent_max_size : wm.child_max_size);
    wr_le16(p + 0x42, wm.aid == 0 ? wm.child_max_size : wm.parent_max_size);

    wm.cb_write = (wm.cb_write + 1u) % PWM_CB_QUEUE_CAP;
    wm.cb_count++;
}

static void flush_pxi_queue(bus_t *bus) {
    if (!wm.cb_count)
        return;
    if (!(bus->ipc_fifo[0].flags & IPC_FIFO_EMPTY))
        return;
    if (!(bus->io_mirror[0].ipc.ipcfifocnt & 0x8000u))
        return;

    pwm_cb_entry_t *e = &wm.cb_q[wm.cb_read];
    uint32_t data = e->word_data;

    if (e->tag == PXI_FIFO_TAG_WM && e->has_payload) {
        sync_guest_wm_status(bus);

        if (e->is_port_recv && wm.mp_recv_buf_addr && wm.mp_recv_buf_size >= 0x20u) {
            /* WMStartMPReq.recvBufSize is in 16-bit halfwords (wm_mp.c: recvBufSize / 2). */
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
                guest_write(bus, data_addr, e->port_data, e->port_data_len);
            else
                wm_diag_log("SeedlessDS: WM_HLE port_recv truncated len=%u avail=%u",
                            e->port_data_len, avail);
            wr_le32(e->payload + 0x08, wm.mp_recv_buf_addr);
            wr_le32(e->payload + 0x0C, data_addr);
        }

        if (wm.fifo7to9_addr) {
            uint16_t cb_apiid = (e->payload_len >= 2u) ? rd_le16(e->payload) : 0u;
            uint32_t dst_addr = wm.fifo7to9_addr;
            if (cb_apiid >= 128u) {
                dst_addr += 84u + (uint32_t)(wm.fifo7to9_slot & 1u) * 84u;
                wm.fifo7to9_slot = (uint8_t)((wm.fifo7to9_slot + 1u) & 1u);
            }
            guest_write(bus, dst_addr, e->payload, e->payload_len);
            data = dst_addr;
        }
    }

    uint32_t raw = ((uint32_t)e->tag & 0x1fu) |
                   (((uint32_t)e->err & 1u) << 5) |
                   ((data & 0x03ffffffu) << 6);

    wm.cb_read = (wm.cb_read + 1u) % PWM_CB_QUEUE_CAP;
    wm.cb_count--;
    wm.pxi_cooldown = 3u;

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
        if (!net->wireless_get_local_mac(user, wm.my_mac)) {
            uint8_t fallback[6] = {0x00, 0x09, 0xbf, 0x11, 0x22, 0x33};
            memcpy(wm.my_mac, fallback, 6);
        }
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

static void send_pwm_packet(uint8_t type, uint8_t port, uint8_t flags,
                            const uint8_t *dst_mac, uint16_t tgid, uint16_t seq,
                            uint32_t ggid, uint32_t echo_ts_ms,
                            const void *payload, uint16_t payload_len) {
    const nds_platform_network_t *net = &nds_platform_default()->network;
    void *user = nds_platform_default()->user;
    if (!net->wireless_send)
        return;
    if (payload_len > 1024u)
        return;

    uint8_t buf[sizeof(pwm_wire_hdr_t) + 1024u];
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
    h->tx_ts_ms = now_ms();
    h->echo_ts_ms = echo_ts_ms;
    h->payload_len = payload_len;

    if (payload_len && payload)
        memcpy(buf + sizeof(*h), payload, payload_len);

    net->wireless_send(user, NDS_WIRELESS_TX_FRAME, buf,
                       sizeof(*h) + payload_len, (uint64_t)h->tx_ts_ms, wm.aid);
}

static void wm_diag_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void wm_diag_log(const char *fmt, ...) {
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

static void build_bss_desc(uint8_t *bss) {
    memset(bss, 0, WM_BSS_DESC_SIZE);
    /* NitroSDK WMBssDesc.length is in 16-bit halfwords (req_StartScan.c: length * 2U). */
    wr_le16(bss + 0x00, WM_BSS_DESC_SIZE / 2u);
    wr_le16(bss + 0x02, 0x0010u); /* rssi */
    memcpy(bss + 0x04, wm.my_mac, 6);
    wr_le16(bss + 0x0A, 0u);
    wr_le16(bss + 0x2C, 0x0021u); /* capaInfo */
    wr_le16(bss + 0x2E, 0x0003u); /* rateSet.basic */
    wr_le16(bss + 0x30, 0x0003u); /* rateSet.support */
    wr_le16(bss + 0x32, wm.beacon_period ? wm.beacon_period : 100u);
    wr_le16(bss + 0x34, 1u); /* dtimPeriod */
    wr_le16(bss + 0x36, wm.channel ? wm.channel : 7u);
    uint16_t gi_len = (uint16_t)(16u + wm.user_game_info_len);
    wr_le16(bss + 0x3C, gi_len);
    wr_le16(bss + 0x3E, 0u); /* otherElementCount */

    /* WMGameInfo at +0x40 */
    wr_le16(bss + 0x40, 0x0001u); /* magicNumber */
    bss[0x42] = 1u; /* ver */
    bss[0x43] = 0u; /* platform */
    wr_le32(bss + 0x44, wm.ggid);
    wr_le16(bss + 0x48, wm.tgid);
    bss[0x4A] = (uint8_t)wm.user_game_info_len;
    bss[0x4B] = wm.entry_flag; /* attribute: ENTRY (bit0), MB (bit1), KS (bit2), CS (bit3) */
    wr_le16(bss + 0x4C, wm.parent_max_size);
    wr_le16(bss + 0x4E, wm.child_max_size);
    if (wm.user_game_info_len && wm.user_game_info_len <= WM_USER_GAME_INFO_MAX)
        memcpy(bss + 0x50, wm.user_game_info, wm.user_game_info_len);
}

static void broadcast_beacon(void) {
    uint8_t bss[WM_BSS_DESC_SIZE];
    build_bss_desc(bss);
    send_pwm_packet(PWM_MSG_BEACON, 0, 0, NULL, wm.tgid, 0, wm.ggid, 0,
                    bss, WM_BSS_DESC_SIZE);
}

/* --------------------------------------------------------------------------
 * Port 12 DataSharing Adaptive Staged Pre-Buffer (No Desyncs, Low Stutter)
 * -------------------------------------------------------------------------- */

static void port12_reset_staging(void) {
    if (wm.port12_session_active && !wm.port12_session_stalled &&
        (wm.frame_counter - wm.port12_session_start_frame) >= 600u &&
        wm.auto_backoff_frames > 0u) {
        wm.auto_backoff_frames--;
    }
    wm.port12_session_active = 0;
    wm.port12_session_start_frame = 0;
    wm.port12_session_stalled = 0;
    wm.port12_send_count = 0;
    wm.port12_credits = 0;
    memset(wm.port12_delivered, 0, sizeof(wm.port12_delivered));
    memset(wm.port12_q, 0, sizeof(wm.port12_q));
    memset(wm.port12_q_head, 0, sizeof(wm.port12_q_head));
    memset(wm.port12_q_tail, 0, sizeof(wm.port12_q_tail));
    memset(wm.port12_q_count, 0, sizeof(wm.port12_q_count));
    wm.port12_cli_delivered = 0;
    memset(wm.port12_cli_q, 0, sizeof(wm.port12_cli_q));
    wm.port12_cli_q_head = 0;
    wm.port12_cli_q_tail = 0;
    wm.port12_cli_q_count = 0;
}

static void port12_begin_session(void) {
    if (!wm.port12_session_active) {
        wm.port12_session_active = 1;
        wm.port12_session_start_frame = wm.frame_counter;
        wm.port12_session_stalled = 0;
    }
}

static void port12_enqueue_rx(uint16_t aid, uint16_t seq_no,
                            const uint8_t *data, uint16_t data_len) {
    if (aid < 1u || aid > WM_MAX_CHILDREN || data_len > 64u)
        return;
    uint16_t idx = (uint16_t)(aid - 1u);
    if (wm.port12_q_count[idx] >= PORT12_STAGING_CAP) {
        if (wm.drop_log_count < 32u) {
            wm.drop_log_count++;
            wm_diag_log("SeedlessDS: WM_HLE DROP port12_enqueue_rx aid=%u seq=%u q_count=%u",
                        aid, seq_no, wm.port12_q_count[idx]);
        }
        return;
    }
    port12_staged_pkt_t *slot = &wm.port12_q[idx][wm.port12_q_tail[idx]];
    slot->seq_no = seq_no;
    slot->data_len = data_len;
    if (data_len && data)
        memcpy(slot->data, data, data_len);
    wm.port12_q_tail[idx] = (uint8_t)((wm.port12_q_tail[idx] + 1u) % PORT12_STAGING_CAP);
    wm.port12_q_count[idx]++;
}

static void port12_drain_credits(void) {
    if (wm.aid != 0 || !wm.port12_session_active)
        return;
    for (uint16_t aid = 1u; aid <= WM_MAX_CHILDREN; aid++) {
        if (!(wm.child_bitmap & (1u << aid)))
            continue;
        uint16_t idx = (uint16_t)(aid - 1u);
        while (wm.port12_q_count[idx] > 0u &&
               wm.port12_delivered[idx] < wm.port12_credits &&
               wm.cb_count < PWM_CB_QUEUE_CAP) {
            const port12_staged_pkt_t *pkt = &wm.port12_q[idx][wm.port12_q_head[idx]];
            queue_wm_port_recv(WM_PORT_DS, aid, wm.child_mac[idx],
                               pkt->seq_no, pkt->data, pkt->data_len);
            wm.port12_q_head[idx] = (uint8_t)((wm.port12_q_head[idx] + 1u) % PORT12_STAGING_CAP);
            wm.port12_q_count[idx]--;
            wm.port12_delivered[idx]++;
        }
    }
}

static void port12_cli_enqueue_rx(uint16_t src_aid, const uint8_t *src_mac,
                                  uint16_t seq_no, const uint8_t *data,
                                  uint16_t data_len) {
    if (data_len > WM_PORT_DATA_MAX)
        return;
    if (wm.port12_cli_q_count >= PORT12_STAGING_CAP) {
        if (wm.drop_log_count < 32u) {
            wm.drop_log_count++;
            wm_diag_log("SeedlessDS: WM_HLE DROP port12_cli_enqueue_rx aid=%u seq=%u q_count=%u",
                        src_aid, seq_no, wm.port12_cli_q_count);
        }
        return;
    }
    port12_cli_staged_pkt_t *slot = &wm.port12_cli_q[wm.port12_cli_q_tail];
    slot->src_aid = src_aid;
    slot->seq_no = seq_no;
    slot->data_len = data_len;
    if (src_mac)
        memcpy(slot->src_mac, src_mac, 6);
    else
        memset(slot->src_mac, 0, 6);
    if (data_len && data)
        memcpy(slot->data, data, data_len);
    wm.port12_cli_q_tail = (uint8_t)((wm.port12_cli_q_tail + 1u) % PORT12_STAGING_CAP);
    wm.port12_cli_q_count++;
}

static int port12_cli_ready(bus_t *bus) {
    if (!bus || !bus->cart ||
        (bus->cart->game_code != 0x45434d41u && bus->cart->game_code != 0x50434d41u)) {
        return 1;
    }
    uint8_t ptr_buf[4];
    if (!guest_read(bus, 0x0217a9e0u, ptr_buf, 4))
        return 1;
    uint32_t gs_ptr = rd_le32(ptr_buf);
    if (gs_ptr < 0x02000000u || gs_ptr >= 0x023fe000u)
        return 1; /* Unit tests / pre-multiplayer */
    uint8_t ds_ptr_buf[4];
    if (!guest_read(bus, gs_ptr + 0x15BCu, ds_ptr_buf, 4))
        return 0;
    uint32_t ds_ptr = rd_le32(ds_ptr_buf);
    if (ds_ptr < 0x02000000u || ds_ptr >= 0x023fe000u)
        return 0;
    uint8_t tail[22];
    if (guest_read(bus, ds_ptr + 0x808u, tail, sizeof(tail)) &&
        rd_le16(tail + 14) == 12u) {
        return (rd_le16(tail + 6) != 0u && rd_le16(tail + 20) == 1u) ? 1 : 0;
    }
    if (guest_read(bus, ds_ptr + 0x408u, tail, sizeof(tail)) &&
        rd_le16(tail + 14) == 12u) {
        return (rd_le16(tail + 6) != 0u && rd_le16(tail + 20) == 1u) ? 1 : 0;
    }
    return 0;
}

static void port12_drain_cli_credits(bus_t *bus) {
    if (wm.aid == 0 || !wm.port12_session_active)
        return;
    if (!port12_cli_ready(bus)) {
        wm.port12_cli_delivered = 0;
        wm.port12_send_count = 0;
        return;
    }
    /* NitroSDK client ds[0..3] holds at most 3 unread WMDataSets before
     * writeIndex wraps onto readIndex (making readIndex == writeIndex appear
     * empty). Cap ahead-of-send_count delivery at 2 so ds[] never wraps. */
    while (wm.port12_cli_q_count > 0u &&
           wm.port12_cli_delivered < wm.port12_send_count + 2u &&
           wm.cb_count < PWM_CB_QUEUE_CAP) {
        const port12_cli_staged_pkt_t *pkt = &wm.port12_cli_q[wm.port12_cli_q_head];
        queue_wm_port_recv(WM_PORT_DS, pkt->src_aid, pkt->src_mac,
                           pkt->seq_no, pkt->data, pkt->data_len);
        wm.port12_cli_q_head = (uint8_t)((wm.port12_cli_q_head + 1u) % PORT12_STAGING_CAP);
        wm.port12_cli_q_count--;
        wm.port12_cli_delivered++;
    }
}

static void port12_prebuffer_neutral_inputs(void) {
    /* NitroSDK doubleMode=TRUE already queues 2 frames (ds[0], ds[1]) and
     * WmDataSharingReceiveData only accepts 2 packets ahead of writeIndex
     * (ds[writeIndex], ds[writeIndex + 1]). Stage D_extra neutral payloads in
     * port12_q and pace delivery 1-for-1 as Parent's SET_MP_DATA frees slots. */
    uint32_t target_delay_frames = 3u;
    if (g_wm_hle_delay_frames >= 2) {
        target_delay_frames = (uint32_t)g_wm_hle_delay_frames;
    } else {
        if (wm.rtt_ms > 0u) {
            /* Use RTT + 2*RTTVAR + 4ms phase margin so low-jitter LAN/USB can
             * drop to 2-3 frames while jittery Wi-Fi scales up automatically. */
            uint32_t budget_ms = wm.rtt_ms + 2u * wm.rtt_var_ms + 4u;
            target_delay_frames = (budget_ms + 16u) / 17u + 1u + wm.auto_backoff_frames;
        } else {
            target_delay_frames = 3u + wm.auto_backoff_frames;
        }
        if (target_delay_frames < 2u)
            target_delay_frames = 2u;
        if (target_delay_frames > 10u)
            target_delay_frames = 10u;
    }
    uint32_t d_extra = (target_delay_frames > 2u) ? (target_delay_frames - 2u) : 0u;
    wm_diag_log("SeedlessDS: WM_HLE p12_prebuf cfg=%d rtt=%u var=%u bkoff=%u target=%u d_extra=%u cbmp=%04x",
                g_wm_hle_delay_frames, wm.rtt_ms, wm.rtt_var_ms,
                wm.auto_backoff_frames, target_delay_frames, d_extra, wm.child_bitmap);
    if (d_extra == 0u)
        return;

    int stations = popcount16((uint16_t)(wm.child_bitmap | 1u));
    uint16_t child_data_len = 8u;
    if (wm.parent_max_size > 4u && stations > 1 &&
        ((wm.parent_max_size - 4u) % (uint16_t)stations) == 0u) {
        uint16_t inferred = (uint16_t)((wm.parent_max_size - 4u) / (uint16_t)stations);
        if (inferred >= 2u && inferred <= 64u)
            child_data_len = inferred;
    }

    uint8_t zeros[64];
    memset(zeros, 0, sizeof(zeros));

    for (uint32_t f = 0; f < d_extra; f++) {
        for (uint16_t aid = 1u; aid <= WM_MAX_CHILDREN; aid++) {
            if (wm.child_bitmap & (1u << aid)) {
                uint16_t seq = (uint16_t)((f & 0x7fffu) << 1);
                port12_enqueue_rx(aid, seq, zeros, child_data_len);
            }
        }
    }
}

/* --------------------------------------------------------------------------
 * PXI Command Handlers (WVR & WM)
 * -------------------------------------------------------------------------- */

static void update_arm7_pxi_checker(bus_t *bus, uint32_t tag, int set) {
    uint8_t buf[4];
    if (!guest_read(bus, OS_SYSWORK_PXI_CHECKER_ARM7, buf, 4))
        return;
    uint32_t v = rd_le32(buf);
    if (set)
        v |= (1u << tag);
    else
        v &= ~(1u << tag);
    guest_wr32(bus, OS_SYSWORK_PXI_CHECKER_ARM7, v);
}

static void handle_wvr_command(bus_t *bus, uint32_t data) {
    uint32_t cmd = data & 0xffff0000u;
    wm_diag_log("SeedlessDS: WM_HLE wvr cmd=0x%08x", data);
    if (cmd == WVR_PXI_COMMAND_STARTUP) {
        ensure_wireless_started();
        update_arm7_pxi_checker(bus, PXI_FIFO_TAG_WM, 1);
        update_arm7_pxi_checker(bus, PXI_FIFO_TAG_WVR, 1);
        queue_pxi_raw(PXI_FIFO_TAG_WVR, 0, WVR_PXI_COMMAND_STARTUP | WVR_RESULT_SUCCESS);
    } else if (cmd == WVR_PXI_COMMAND_TERMINATE) {
        stop_wireless_transport();
        update_arm7_pxi_checker(bus, PXI_FIFO_TAG_WM, 0);
        queue_pxi_raw(PXI_FIFO_TAG_WVR, 0, WVR_PXI_COMMAND_TERMINATE | WVR_RESULT_SUCCESS);
    } else {
        queue_pxi_raw(PXI_FIFO_TAG_WVR, 0, cmd | WVR_RESULT_SUCCESS);
    }
}

static void queue_simple_cb(uint16_t apiid, uint16_t errcode) {
    uint8_t cb[16];
    memset(cb, 0, sizeof(cb));
    wr_le16(cb + 0, apiid);
    wr_le16(cb + 2, errcode);
    queue_wm_cb(cb, 8);
}

static void send_disconnect_notice(uint16_t target_bitmap) {
    if (wm.state == WM_STATE_PARENT || wm.state == WM_STATE_MP_PARENT ||
        wm.state == WM_STATE_CHILD || wm.state == WM_STATE_MP_CHILD) {
        send_pwm_packet(PWM_MSG_DISCONNECT, 0, 0,
                        wm.aid == 0 ? NULL : wm.parent_mac,
                        wm.tgid, target_bitmap, wm.ggid, 0, NULL, 0);
    }
}

static void handle_wm_command(bus_t *bus, uint32_t cmd_addr) {
    uint8_t cmd_buf[WM_FIFO_BUF_SIZE];
    if (!guest_read(bus, cmd_addr, cmd_buf, sizeof(cmd_buf)))
        return;

    uint16_t apiid = (uint16_t)(rd_le16(cmd_buf + 0) & ~WM_API_REQUEST_ACCEPTED);
    if (apiid != WM_APIID_SET_MP_DATA)
        wm_diag_log("SeedlessDS: WM_HLE cmd apiid=%u state=%u aid=%u", apiid, wm.state, wm.aid);
    /* NitroSDK WmGetCommandBuffer4Arm7() requires ARM7 to set bit 15 (0x8000)
     * before the command buffer slot in fifoBuf[10] can be reused. */
    guest_wr16(bus, cmd_addr, (uint16_t)(apiid | WM_API_REQUEST_ACCEPTED));

    switch (apiid) {
    case WM_APIID_INITIALIZE:
    case WM_APIID_ENABLE: {
        wm.wm7_addr = rd_le32(cmd_buf + 4);
        wm.status_addr = rd_le32(cmd_buf + 8);
        wm.fifo7to9_addr = rd_le32(cmd_buf + 12);
        wm.initialized = 1;
        wm.state = (apiid == WM_APIID_INITIALIZE) ? WM_STATE_IDLE : WM_STATE_STOP;
        wm.aid = 0;
        wm.child_bitmap = 0;
        wm.mp_flag = 0;
        wm.port12_session_active = 0;
        wm.link_level = 0;
        ensure_wireless_started();
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;
    }

    case WM_APIID_POWER_ON:
        wm.state = WM_STATE_IDLE;
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_POWER_OFF:
    case WM_APIID_DISABLE:
        send_disconnect_notice(0xffffu);
        wm.mp_flag = 0;
        wm.port_send_pending_mask = 0;
        wm.mp_recv_buf_dirty = 0;
        wm.child_bitmap = 0;
        wm.aid = 0;
        port12_reset_staging();
        wm.state = WM_STATE_STOP;
        stop_wireless_transport();
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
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
        port12_reset_staging();
        wm.link_level = 0;
        wm.state = WM_STATE_IDLE;
        if (nds_platform_default()->network.wireless_mp_host)
            nds_platform_default()->network.wireless_mp_host(nds_platform_default()->user, 0);
        {
            uint8_t gs[20];
            if (guest_read(bus, 0x0217aa00u, gs, sizeof(gs))) {
                wm_diag_log("SeedlessDS: WM_HLE reset gs(role=%u phase=%u f8=%u sub=%u busy=%u) pmax=%u cmax=%u maxe=%u ch=%u",
                            rd_le32(gs + 0), rd_le32(gs + 4), rd_le32(gs + 8),
                            rd_le32(gs + 12), rd_le32(gs + 16),
                            wm.parent_max_size, wm.child_max_size, wm.max_entry, wm.channel);
            }
        }
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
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
        port12_reset_staging();
        wm.link_level = 0;
        wm.state = WM_STATE_READY;
        stop_wireless_transport();
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_SET_P_PARAM: {
        uint32_t pparam_addr = rd_le32(cmd_buf + 4);
        if (guest_read(bus, pparam_addr, wm.pparam_raw, WM_PARENT_PARAM_SIZE)) {
            uint32_t ugi_addr = rd_le32(wm.pparam_raw + 0x00);
            wm.user_game_info_len = rd_le16(wm.pparam_raw + 0x04);
            if (wm.user_game_info_len > WM_USER_GAME_INFO_MAX)
                wm.user_game_info_len = WM_USER_GAME_INFO_MAX;
            if (ugi_addr && wm.user_game_info_len)
                guest_read(bus, ugi_addr, wm.user_game_info, wm.user_game_info_len);
            wm.ggid = rd_le32(wm.pparam_raw + 0x08);
            wm.tgid = rd_le16(wm.pparam_raw + 0x0C);
            wm.entry_flag = (uint8_t)(
                (rd_le16(wm.pparam_raw + 0x0E) ? 1u : 0u) |
                (rd_le16(wm.pparam_raw + 0x12) ? 2u : 0u) |
                (rd_le16(wm.pparam_raw + 0x14) ? 4u : 0u) |
                (rd_le16(wm.pparam_raw + 0x16) ? 8u : 0u));
            wm.max_entry = rd_le16(wm.pparam_raw + 0x10);
            wm.beacon_period = rd_le16(wm.pparam_raw + 0x18);
            wm.channel = rd_le16(wm.pparam_raw + 0x32);
            wm.parent_max_size = rd_le16(wm.pparam_raw + 0x34);
            wm.child_max_size = rd_le16(wm.pparam_raw + 0x36);
            wm.curr_tgid = wm.tgid;
            wm_diag_log("SeedlessDS: WM_HLE set_pparam ggid=%08x tgid=%04x attr=%02x maxe=%u ch=%u pmax=%u cmax=%u",
                        wm.ggid, wm.tgid, wm.entry_flag, wm.max_entry, wm.channel,
                        wm.parent_max_size, wm.child_max_size);
        }
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;
    }

    case WM_APIID_SET_GAMEINFO: {
        uint32_t ugi_addr = rd_le32(cmd_buf + 4);
        uint16_t ugi_len = (uint16_t)rd_le32(cmd_buf + 8);
        uint32_t ggid = rd_le32(cmd_buf + 12);
        uint16_t tgid = (uint16_t)rd_le32(cmd_buf + 16);
        uint8_t attr = (uint8_t)rd_le32(cmd_buf + 20);
        if (ugi_len > WM_USER_GAME_INFO_MAX)
            ugi_len = WM_USER_GAME_INFO_MAX;
        wm.user_game_info_len = ugi_len;
        if (ugi_addr && ugi_len)
            guest_read(bus, ugi_addr, wm.user_game_info, ugi_len);
        wm.ggid = ggid;
        wm.tgid = tgid;
        wm.curr_tgid = tgid;
        wm.entry_flag = (uint8_t)(attr & 0x0fu);
        wr_le32(wm.pparam_raw + 0x08, ggid);
        wr_le16(wm.pparam_raw + 0x0C, tgid);
        wr_le16(wm.pparam_raw + 0x0E, wm.entry_flag);
        if (wm.state == WM_STATE_PARENT || wm.state == WM_STATE_MP_PARENT)
            broadcast_beacon();
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;
    }

    case WM_APIID_SET_ENTRY: {
        uint16_t enabled = (uint16_t)(rd_le32(cmd_buf + 4) & 1u);
        wm.entry_flag = (uint8_t)((wm.entry_flag & ~0x01u) | enabled);
        wr_le16(wm.pparam_raw + 0x0E, wm.entry_flag);
        if (wm.state == WM_STATE_PARENT || wm.state == WM_STATE_MP_PARENT)
            broadcast_beacon();
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;
    }

    case WM_APIID_SET_BEACON_PERIOD:
        wm.beacon_period = (uint16_t)(rd_le32(cmd_buf + 4) & 0xffffu);
        wr_le16(wm.pparam_raw + 0x18, wm.beacon_period);
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_SET_BEACON_IND:
        wm.beacon_ind_flag = (uint16_t)(rd_le32(cmd_buf + 4) & 0xffffu);
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_SET_LIFETIME:
        /* Decouple camLifeTime / frameLifeTime from wall-clock LAN jitter. */
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_MEASURE_CHANNEL: {
        uint16_t ch = rd_le16(cmd_buf + 6);
        uint8_t cb[16];
        memset(cb, 0, sizeof(cb));
        wr_le16(cb + 0, WM_APIID_MEASURE_CHANNEL);
        wr_le16(cb + 2, WM_ERRCODE_SUCCESS);
        wr_le16(cb + 8, ch ? ch : 7u);
        wr_le16(cb + 10, 0u); /* ccaBusyRatio = 0% (clean channel) */
        queue_wm_cb(cb, 12);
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
        wr_le16(cb + 0x00, WM_APIID_START_PARENT);
        wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wr_le16(cb + 0x08, WM_STATECODE_PARENT_START);
        memcpy(cb + 0x0A, wm.my_mac, 6);
        wr_le16(cb + 0x10, 0u);
        wr_le16(cb + 0x2C, wm.parent_max_size);
        wr_le16(cb + 0x2E, wm.child_max_size);
        queue_wm_cb(cb, 48);
        break;
    }

    case WM_APIID_END_PARENT:
        send_disconnect_notice(0xffffu);
        wm.state = WM_STATE_IDLE;
        wm.child_bitmap = 0;
        wm.mp_flag = 0;
        wm.port_send_pending_mask = 0;
        wm.mp_recv_buf_dirty = 0;
        port12_reset_staging();
        if (nds_platform_default()->network.wireless_mp_host)
            nds_platform_default()->network.wireless_mp_host(nds_platform_default()->user, 0);
        {
            uint8_t gs[20];
            if (guest_read(bus, 0x0217aa00u, gs, sizeof(gs))) {
                wm_diag_log("SeedlessDS: WM_HLE reset gs(role=%u phase=%u f8=%u sub=%u busy=%u) pmax=%u cmax=%u maxe=%u ch=%u",
                            rd_le32(gs + 0), rd_le32(gs + 4), rd_le32(gs + 8),
                            rd_le32(gs + 12), rd_le32(gs + 16),
                            wm.parent_max_size, wm.child_max_size, wm.max_entry, wm.channel);
            }
        }
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_START_SCAN:
        wm.state = WM_STATE_SCAN;
        wm.scan_active = 1;
        wm.scan_ex = 0;
        wm.scan_found = 0;
        wm.scan_channel = rd_le16(cmd_buf + 0x02);
        wm.scan_buf_addr = rd_le32(cmd_buf + 0x04);
        wm.scan_timeout_frames = 12u; /* ~200ms */
        memcpy(wm.scan_bssid, cmd_buf + 0x0A, 6);
        break;

    case WM_APIID_START_SCAN_EX:
        wm.state = WM_STATE_SCAN;
        wm.scan_active = 1;
        wm.scan_ex = 1;
        wm.scan_found = 0;
        wm.scan_channel = 0;
        wm.scan_buf_addr = rd_le32(cmd_buf + 0x04);
        wm.scan_buf_size = rd_le16(cmd_buf + 0x08);
        wm.scan_timeout_frames = 12u;
        memcpy(wm.scan_bssid, cmd_buf + 0x0C, 6);
        break;

    case WM_APIID_END_SCAN:
        wm.scan_active = 0;
        wm.state = WM_STATE_IDLE;
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    case WM_APIID_START_CONNECT: {
        uint32_t pinfo_addr = rd_le32(cmd_buf + 0x04);
        uint8_t bss[WM_BSS_DESC_SIZE];
        memset(bss, 0, sizeof(bss));
        guest_read(bus, pinfo_addr, bss, WM_BSS_DESC_SIZE);
        memcpy(wm.parent_mac, bss + 0x04, 6);
        wm.connect_ggid = rd_le32(bss + 0x44);
        wm.connect_tgid = rd_le16(bss + 0x48);
        wm.connect_parent_size = rd_le16(bss + 0x4C);
        wm.connect_child_size = rd_le16(bss + 0x4E);
        memcpy(wm.connect_ssid, cmd_buf + 0x08, 24);
        wm.state = WM_STATE_CONNECT;
        wm.connect_pending = 1;
        wm.connect_timeout_frames = 300u; /* 5s */

        send_pwm_packet(PWM_MSG_JOIN_REQ, 0, 0, wm.parent_mac,
                        wm.connect_tgid, 0, wm.connect_ggid, 0,
                        wm.connect_ssid, 24);
        break;
    }

    case WM_APIID_DISCONNECT: {
        uint16_t bmp = (uint16_t)(rd_le32(cmd_buf + 4) & 0xffffu);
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
            port12_reset_staging();
        }
        uint8_t cb[16];
        memset(cb, 0, sizeof(cb));
        wr_le16(cb + 0x00, WM_APIID_DISCONNECT);
        wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wr_le16(cb + 0x08, bmp);
        wr_le16(cb + 0x0A, bmp);
        queue_wm_cb(cb, 12);
        break;
    }

    case WM_APIID_START_MP: {
        wm.mp_recv_buf_addr = rd_le32(cmd_buf + 0x04);
        wm.mp_recv_buf_size = (uint16_t)rd_le32(cmd_buf + 0x08);
        wm.mp_send_buf_addr = rd_le32(cmd_buf + 0x0C);
        wm.mp_send_buf_size = (uint16_t)rd_le32(cmd_buf + 0x10);
        uint16_t freq = rd_le16(cmd_buf + 0x1A); /* WMMPParam.frequency */
        wm.mp_freq = freq ? freq : 1u;
        wm.mp_flag = 1;
        wm.port_send_pending_mask = 0;
        wm.mp_recv_buf_dirty = 0;
        port12_reset_staging();
        wm.state = (wm.aid == 0) ? WM_STATE_MP_PARENT : WM_STATE_MP_CHILD;

        uint8_t cb[40];
        memset(cb, 0, sizeof(cb));
        wr_le16(cb + 0x00, WM_APIID_START_MP);
        wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wr_le16(cb + 0x04, WM_STATECODE_MP_START);
        wr_le32(cb + 0x08, wm.mp_recv_buf_addr);
        queue_wm_cb(cb, 40);
        break;
    }

    case WM_APIID_SET_MP_PARAMETER: {
        uint32_t mask = rd_le32(cmd_buf + 0x04);
        uint16_t freq = rd_le16(cmd_buf + 0x0A);
        if ((mask & 0x0002u) && freq)
            wm.mp_freq = freq;
        uint8_t cb[36];
        memset(cb, 0, sizeof(cb));
        wr_le16(cb + 0x00, WM_APIID_SET_MP_PARAMETER);
        wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wr_le32(cb + 0x04, mask);
        queue_wm_cb(cb, 36);
        break;
    }

    case WM_APIID_SET_MP_DATA: {
        uint32_t send_data_addr = rd_le32(cmd_buf + 4);
        uint16_t send_data_size = (uint16_t)rd_le32(cmd_buf + 8);
        uint16_t dest_bitmap = (uint16_t)rd_le32(cmd_buf + 12);
        uint16_t port = (uint16_t)rd_le32(cmd_buf + 16);
        uint32_t user_cb = rd_le32(cmd_buf + 24);
        uint32_t user_arg = rd_le32(cmd_buf + 28);

        if (send_data_size > WM_PORT_DATA_MAX)
            send_data_size = WM_PORT_DATA_MAX;
        if (port != WM_PORT_DS)
            wm_diag_log("SeedlessDS: WM_HLE tx port=%u dst=%04x len=%u aid=%u",
                        port, dest_bitmap, send_data_size, wm.aid);

        uint8_t payload[2 + WM_PORT_DATA_MAX];
        wr_le16(payload, dest_bitmap);
        if (send_data_size)
            guest_read(bus, send_data_addr, payload + 2, send_data_size);

        uint16_t seq_raw = wm.port_tx_seq[port & 0x0fu]++;
        uint16_t seq_no = (uint16_t)((seq_raw & 0x7fffu) << 1);
        if (port == WM_PORT_DS &&
            (wm.port12_send_count < 6u || (wm.port12_send_count % 60u) == 0u))
            wm_diag_log("SeedlessDS: WM_HLE tx12 cnt=%u dst=%04x len=%u seq=%u rtt=%u",
                        wm.port12_send_count, dest_bitmap, send_data_size, seq_no, wm.rtt_ms);

        if (port == WM_PORT_DS) {
            wm.last_port12_tx_frame = wm.frame_counter;
            if (wm.aid != 0) {
                port12_begin_session();
                wm.port12_send_count++;
                port12_drain_cli_credits(bus);
            }
        }
        if (wm.aid == 0 && port == WM_PORT_DS) {
            if (!wm.port12_session_active) {
                port12_reset_staging();
                port12_begin_session();
                wm.port12_credits = 0u; /* Wait for 2nd initial doubleMode send (wi=2) */
            } else if (wm.port12_send_count == 1u) {
                /* Both initial doubleMode sends (ds[0], ds[1]) are now queued;
                 * ds[2] and ds[3] are free for child data (wi=2). */
                wm.port12_credits = 2u;
                port12_prebuffer_neutral_inputs();
                port12_drain_credits();
            } else if (wm.port12_send_count >= 2u) {
                /* Each SET_MP_DATA after the initial 2 doubleMode sends frees 1 ds[] slot */
                wm.port12_credits++;
            }
            wm.port12_send_count++;
        }

        send_pwm_packet(PWM_MSG_PORT_DATA, (uint8_t)(port & 0x0fu), 0,
                        wm.aid == 0 ? NULL : wm.parent_mac,
                        wm.curr_tgid, seq_no, wm.ggid, 0,
                        payload, (uint16_t)(2u + send_data_size));

        /* Immediately confirm local PORT_SEND completion (never block). */
        uint8_t cb[40];
        memset(cb, 0, sizeof(cb));
        wr_le16(cb + 0x00, WM_APIID_PORT_SEND);
        wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wr_le16(cb + 0x08, WM_STATECODE_PORT_SEND);
        wr_le16(cb + 0x0A, port);
        wr_le16(cb + 0x0C, dest_bitmap);
        wr_le16(cb + 0x0E, 0u); /* restBitmap */
        wr_le16(cb + 0x10, dest_bitmap); /* sentBitmap */
        wr_le32(cb + 0x14, send_data_addr);
        wr_le16(cb + 0x18, send_data_size);
        wr_le16(cb + 0x1A, seq_no);
        wr_le32(cb + 0x1C, user_cb);
        wr_le32(cb + 0x20, user_arg);
        wr_le16(cb + 0x24, wm.aid == 0 ? wm.parent_max_size : wm.child_max_size);
        wr_le16(cb + 0x26, wm.aid == 0 ? wm.child_max_size : wm.parent_max_size);
        if (port == 1u || port == 4u) {
            /* Pace continuous stream/DLP ports (port 1 MB_Parent, port 4 stream)
             * at 1 MP frame per VBlank (60 Hz) instead of spinning every 3 scanlines
             * (5200 Hz) and flooding cb_q / starving MBi_TaskThread or port 14. */
            uint8_t p = (uint8_t)(port & 0x0fu);
            if (wm.port_send_pending_mask & (1u << p))
                queue_wm_cb(wm.port_send_cb[p], 40);
            memcpy(wm.port_send_cb[p], cb, sizeof(wm.port_send_cb[p]));
            wm.port_send_pending_mask |= (uint16_t)(1u << p);
        } else {
            queue_wm_cb(cb, 40);
        }

        if (wm.aid == 0 && port == WM_PORT_DS)
            port12_drain_credits();
        break;
    }

    case WM_APIID_END_MP:
        wm.mp_flag = 0;
        wm.port_send_pending_mask = 0;
        wm.mp_recv_buf_dirty = 0;
        port12_reset_staging();
        wm.state = (wm.aid == 0) ? WM_STATE_PARENT : WM_STATE_CHILD;
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;

    default:
        queue_simple_cb(apiid, WM_ERRCODE_SUCCESS);
        break;
    }
}

/* --------------------------------------------------------------------------
 * LAN RX Packet Dispatch
 * -------------------------------------------------------------------------- */

static void handle_rx_beacon(bus_t *bus, const pwm_wire_hdr_t *h, const uint8_t *payload) {
    wm_diag_log("SeedlessDS: WM_HLE rx beacon scan_active=%u ggid=%08x tgid=%04x",
                wm.scan_active, h->ggid, h->tgid);
    if (!wm.scan_active || h->payload_len < WM_BSS_DESC_SIZE)
        return;

    /* Check BSSID filter if non-broadcast */
    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    if (memcmp(wm.scan_bssid, bcast, 6) != 0 &&
        memcmp(wm.scan_bssid, h->src_mac, 6) != 0) {
        return;
    }

    if (wm.scan_buf_addr)
        guest_write(bus, wm.scan_buf_addr, payload, WM_BSS_DESC_SIZE);

    wm.scan_found = 1;
    wm.scan_active = 0;

    if (wm.scan_ex) {
        uint8_t cb[112];
        uint16_t ch = rd_le16(payload + 0x36);
        memset(cb, 0, sizeof(cb));
        wr_le16(cb + 0x00, WM_APIID_START_SCAN_EX);
        wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wr_le16(cb + 0x08, WM_STATECODE_PARENT_FOUND);
        wr_le16(cb + 0x0A, (uint16_t)(1u << ((ch ? ch - 1u : 6u) & 15u)));
        wr_le16(cb + 0x0E, 1u); /* bssDescCount */
        wr_le32(cb + 0x10, wm.scan_buf_addr);
        wr_le16(cb + 0x10 + 4u * 16u, 3u); /* linkLevel[0] */
        queue_wm_cb(cb, 112);
    } else {
        uint8_t cb[256];
        memset(cb, 0, sizeof(cb));
        wr_le16(cb + 0x00, WM_APIID_START_SCAN);
        wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wr_le16(cb + 0x08, WM_STATECODE_PARENT_FOUND);
        memcpy(cb + 0x0A, payload + 0x04, 6); /* macAddress */
        wr_le16(cb + 0x10, rd_le16(payload + 0x36)); /* channel */
        wr_le16(cb + 0x12, 3u); /* linkLevel */
        wr_le16(cb + 0x14, rd_le16(payload + 0x0A)); /* ssidLength */
        memcpy(cb + 0x16, payload + 0x0C, 32); /* ssid */
        wr_le16(cb + 0x36, rd_le16(payload + 0x3C)); /* gameInfoLength */
        memcpy(cb + 0x38, payload + 0x40, WM_GAME_INFO_SIZE); /* gameInfo */
        queue_wm_cb(cb, 0x38u + WM_GAME_INFO_SIZE);
    }
}

static void handle_rx_join_req(const pwm_wire_hdr_t *h, const uint8_t *payload) {
    if (wm.aid != 0 || (wm.state != WM_STATE_PARENT && wm.state != WM_STATE_MP_PARENT))
        return;
    if (memcmp(h->dst_mac, wm.my_mac, 6) != 0)
        return;

    if (!wm.entry_flag) {
        uint8_t nak[2];
        wr_le16(nak, WM_ERRCODE_NO_ENTRY);
        send_pwm_packet(PWM_MSG_JOIN_NAK, 0, 0, h->src_mac, wm.tgid, 0, wm.ggid,
                        h->tx_ts_ms, nak, 2);
        return;
    }

    /* Reuse AID if same MAC already connected, else allocate lowest free 1..max_entry */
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
        wr_le16(nak, WM_ERRCODE_OVER_MAX_ENTRY);
        send_pwm_packet(PWM_MSG_JOIN_NAK, 0, 0, h->src_mac, wm.tgid, 0, wm.ggid,
                        h->tx_ts_ms, nak, 2);
        return;
    }

    wm.child_bitmap |= (uint16_t)(1u << assigned_aid);
    memcpy(wm.child_mac[assigned_aid - 1], h->src_mac, 6);
    wm.link_level = 3u;
    wm_diag_log("SeedlessDS: WM_HLE join_req aid=%u cbmp=%04x pmax=%u cmax=%u",
                assigned_aid, wm.child_bitmap, wm.parent_max_size, wm.child_max_size);

    uint8_t ack[6];
    wr_le16(ack + 0, assigned_aid);
    wr_le16(ack + 2, wm.parent_max_size);
    wr_le16(ack + 4, wm.child_max_size);
    send_pwm_packet(PWM_MSG_JOIN_ACK, 0, 0, h->src_mac, wm.tgid, 0, wm.ggid,
                    h->tx_ts_ms, ack, 6);
    /* Measure RTT immediately on Parent so Port 12 pre-buffering has RTT before race start */
    send_pwm_packet(PWM_MSG_PING, 0, 0, h->src_mac, wm.tgid, 0, wm.ggid, 0, NULL, 0);

    uint8_t cb[48];
    memset(cb, 0, sizeof(cb));
    wr_le16(cb + 0x00, WM_APIID_START_PARENT);
    wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
    wr_le16(cb + 0x08, WM_STATECODE_CONNECTED);
    memcpy(cb + 0x0A, h->src_mac, 6);
    wr_le16(cb + 0x10, assigned_aid);
    if (h->payload_len >= 24u)
        memcpy(cb + 0x14, payload, 24);
    wr_le16(cb + 0x2C, wm.parent_max_size);
    wr_le16(cb + 0x2E, wm.child_max_size);
    queue_wm_cb(cb, 48);
}

static void handle_rx_join_ack(const pwm_wire_hdr_t *h, const uint8_t *payload) {
    if (!wm.connect_pending || h->payload_len < 6u)
        return;
    if (memcmp(h->dst_mac, wm.my_mac, 6) != 0)
        return;

    uint16_t assigned_aid = rd_le16(payload + 0);
    uint16_t psize = rd_le16(payload + 2);
    uint16_t csize = rd_le16(payload + 4);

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
    wm_diag_log("SeedlessDS: WM_HLE join_ack aid=%u pmax=%u cmax=%u tgid=%04x",
                assigned_aid, psize, csize, h->tgid);

    uint8_t cb[32];
    memset(cb, 0, sizeof(cb));
    wr_le16(cb + 0x00, WM_APIID_START_CONNECT);
    wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
    wr_le16(cb + 0x08, WM_STATECODE_CONNECTED);
    wr_le16(cb + 0x0A, assigned_aid);
    memcpy(cb + 0x10, h->src_mac, 6);
    wr_le16(cb + 0x16, psize);
    wr_le16(cb + 0x18, csize);
    queue_wm_cb(cb, 28);
}

static void handle_rx_join_nak(const pwm_wire_hdr_t *h, const uint8_t *payload) {
    if (!wm.connect_pending || h->payload_len < 2u)
        return;
    if (memcmp(h->dst_mac, wm.my_mac, 6) != 0)
        return;

    uint16_t errcode = rd_le16(payload + 0);
    wm.connect_pending = 0;
    wm.state = WM_STATE_IDLE;

    uint8_t cb[32];
    memset(cb, 0, sizeof(cb));
    wr_le16(cb + 0x00, WM_APIID_START_CONNECT);
    wr_le16(cb + 0x02, errcode);
    wr_le16(cb + 0x08, WM_STATECODE_CONNECT_START);
    queue_wm_cb(cb, 28);
}

static void handle_rx_disconnect(const pwm_wire_hdr_t *h) {
    wm_diag_log("SeedlessDS: WM_HLE rx disconnect src_aid=%u seq=%04x my_aid=%u",
                h->src_aid, h->seq, wm.aid);
    if (wm.aid == 0) {
        uint16_t aid = h->src_aid;
        if (aid >= 1u && aid <= WM_MAX_CHILDREN && (wm.child_bitmap & (1u << aid))) {
            wm.child_bitmap &= (uint16_t)~(1u << aid);
            uint8_t cb[48];
            memset(cb, 0, sizeof(cb));
            wr_le16(cb + 0x00, WM_APIID_START_PARENT);
            wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
            wr_le16(cb + 0x08, WM_STATECODE_DISCONNECTED);
            memcpy(cb + 0x0A, h->src_mac, 6);
            wr_le16(cb + 0x10, aid);
            queue_wm_cb(cb, 48);
        }
    } else if (memcmp(h->src_mac, wm.parent_mac, 6) == 0 &&
               (h->seq == 0u || (h->seq & (1u << wm.aid)) != 0u)) {
        wm.aid = 0;
        wm.mp_flag = 0;
        port12_reset_staging();
        wm.state = WM_STATE_IDLE;
        uint8_t cb[32];
        memset(cb, 0, sizeof(cb));
        wr_le16(cb + 0x00, WM_APIID_START_CONNECT);
        wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wr_le16(cb + 0x08, WM_STATECODE_DISCONNECTED);
        memcpy(cb + 0x10, wm.parent_mac, 6);
        queue_wm_cb(cb, 28);
    }
}

static void handle_rx_port_data(bus_t *bus, const pwm_wire_hdr_t *h, const uint8_t *payload) {
    if (!wm.mp_flag || h->payload_len < 2u)
        return;
    if (h->src_aid == wm.aid && memcmp(h->src_mac, wm.my_mac, 6) == 0)
        return;

    uint16_t dest_bitmap = rd_le16(payload);
    if (!(dest_bitmap & (1u << wm.aid)))
        return;

    uint16_t data_len = (uint16_t)(h->payload_len - 2u);
    if (data_len > WM_PORT_DATA_MAX)
        return;
    if (h->port != WM_PORT_DS)
        wm_diag_log("SeedlessDS: WM_HLE rx port=%u src=%u dst=%04x len=%u seq=%u",
                    h->port, h->src_aid, dest_bitmap, data_len, h->seq);
    else {
        static uint32_t rx12_cnt;
        wm.last_port12_rx_frame = wm.frame_counter;
        if (rx12_cnt < 6u || (rx12_cnt % 60u) == 0u)
            wm_diag_log("SeedlessDS: WM_HLE rx12 cnt=%u src=%u dst=%04x len=%u seq=%u",
                        rx12_cnt, h->src_aid, dest_bitmap, data_len, h->seq);
        rx12_cnt++;
    }

    if (wm.aid == 0 && h->port == WM_PORT_DS && wm.port12_session_active &&
        h->src_aid >= 1u && h->src_aid <= WM_MAX_CHILDREN && data_len <= 64u) {
        port12_enqueue_rx(h->src_aid, h->seq, payload + 2, data_len);
        port12_drain_credits();
        return;
    }

    if (wm.aid != 0 && h->port == WM_PORT_DS && h->src_aid == 0) {
        port12_begin_session();
        port12_cli_enqueue_rx(h->src_aid, h->src_mac, h->seq, payload + 2, data_len);
        port12_drain_cli_credits(bus);
        return;
    }

    /* NitroSDK MB_Parent reads WM_PORT_BT (port 1) via WMMpRecvHeader in
     * WM_STATECODE_MPEND_IND (not WM_SetPortCallback), and uses childMaxSize <= 16 (8B).
     * In-game MP (e.g. MKDS cmax=54) registers WM_SetPortCallback(1, ...). */
    if (wm.aid == 0 && h->port == 1u && h->src_aid >= 1u && h->src_aid <= WM_MAX_CHILDREN &&
        wm.mp_recv_buf_addr && data_len <= 256u && wm.child_max_size <= 16u) {
        uint8_t hdr[20u + 256u];
        memset(hdr, 0, 20u);
        wr_le16(hdr + 0x00, (uint16_t)(1u << h->src_aid)); /* bitmap */
        wr_le16(hdr + 0x02, 0u);                            /* errBitmap */
        wr_le16(hdr + 0x04, 1u);                            /* count */
        wr_le16(hdr + 0x06, (uint16_t)(10u + data_len));    /* length */
        wr_le16(hdr + 0x08, 1u);                            /* txCount */
        wr_le16(hdr + 0x0A, data_len);                      /* WMMpRecvData.length */
        wr_le16(hdr + 0x0C, 0x0010u);                       /* rate_rssi */
        wr_le16(hdr + 0x0E, h->src_aid);                    /* aid */
        wr_le16(hdr + 0x10, 0u);                            /* noResponse */
        wr_le16(hdr + 0x12, (uint16_t)(0x1000u | (h->port & 0x0fu))); /* wmHeader */
        memcpy(hdr + 0x14, payload + 2, data_len);
        guest_write(bus, wm.mp_recv_buf_addr, hdr, 20u + data_len);
        wm.mp_recv_buf_dirty = 1u;
        {
            static uint8_t last_mb_type;
            static uint32_t mb_rx_cnt;
            if (mb_rx_cnt < 6u || hdr[0x14] != last_mb_type) {
                last_mb_type = hdr[0x14];
                wm_diag_log("SeedlessDS: WM_HLE mb_rx aid=%u buf=%08x cbmp=%04x st=%u b=%02x,%02x ggid=%08x",
                            h->src_aid, wm.mp_recv_buf_addr, wm.child_bitmap, wm.state,
                            hdr[0x14], hdr[0x15], data_len >= 6 ? rd_le32(hdr + 0x16) : 0u);
            }
            mb_rx_cnt++;
        }

        uint8_t cb[40];
        memset(cb, 0, sizeof(cb));
        wr_le16(cb + 0x00, WM_APIID_START_MP);
        wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
        wr_le16(cb + 0x04, WM_STATECODE_MPEND_IND);
        wr_le32(cb + 0x08, wm.mp_recv_buf_addr);
        queue_wm_cb(cb, 40);
        return;
    }

    queue_wm_port_recv(h->port, h->src_aid, h->src_mac, h->seq, payload + 2, data_len);
}

static void poll_lan_rx(bus_t *bus) {
    const nds_platform_network_t *net = &nds_platform_default()->network;
    void *user = nds_platform_default()->user;
    if (!net->wireless_receive)
        return;

    uint8_t buf[sizeof(pwm_wire_hdr_t) + 1024u];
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
            uint32_t sample = now_ms() - h->echo_ts_ms;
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
            send_pwm_packet(PWM_MSG_PONG, 0, 0, h->src_mac, wm.tgid, 0, wm.ggid,
                            h->tx_ts_ms, NULL, 0);
            break;
        case PWM_MSG_PONG:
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
    (void)bus;
    memset(&wm, 0, sizeof(wm));
    uint8_t def_mac[6] = {0x00, 0x09, 0xbf, 0x11, 0x22, 0x33};
    memcpy(wm.my_mac, def_mac, 6);
    wm.mp_freq = 1u;
    wm.last_scanline = 0xffffffffu;
}

int wm_hle_handle_pxi_send(bus_t *bus, uint32_t word) {
    if (!wm_hle_is_active(bus))
        return 0;

    uint32_t tag = word & 0x1fu;
    uint32_t data = word >> 6;

    if (tag == PXI_FIFO_TAG_WVR) {
        handle_wvr_command(bus, data);
        flush_pxi_queue(bus);
        return 1;
    }

    if (tag == PXI_FIFO_TAG_WM) {
        handle_wm_command(bus, data);
        flush_pxi_queue(bus);
        return 1;
    }

    return 0;
}

void wm_hle_tick(bus_t *bus) {
    if (!wm_hle_is_active(bus))
        return;

    if (!wm.initialized) {
        flush_pxi_queue(bus);
        return;
    }

    poll_lan_rx(bus);
    port12_drain_credits();

    /* Detect 60 Hz frame boundary (VBlank at scanline 192, or monotonic counter) */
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
    }

    if (is_midframe && wm.port_send_pending_mask) {
        for (uint8_t p = 0; p < 16u && (wm.cb_count < PWM_CB_QUEUE_CAP / 2u); p++) {
            if (wm.port_send_pending_mask & (1u << p)) {
                wm.port_send_pending_mask &= (uint16_t)~(1u << p);
                queue_wm_cb(wm.port_send_cb[p], 40);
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
                    wr_le16(cb + 0x00, WM_APIID_START_PARENT);
                    wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
                    wr_le16(cb + 0x08, 2u); /* WM_STATECODE_BEACON_SENT */
                    queue_wm_cb(cb, 48);
                }
            }
        }

        if ((wm.child_bitmap != 0u || wm.aid != 0u) && ++wm.ping_timer >= 30u) {
            wm.ping_timer = 0;
            send_pwm_packet(PWM_MSG_PING, 0, 0,
                            wm.aid == 0 ? NULL : wm.parent_mac,
                            wm.tgid, 0, wm.ggid, 0, NULL, 0);
        }

        if (wm.scan_active && wm.scan_timeout_frames > 0u) {
            if (--wm.scan_timeout_frames == 0u) {
                wm.scan_active = 0;
                uint8_t cb[16];
                memset(cb, 0, sizeof(cb));
                wr_le16(cb + 0x00, wm.scan_ex ? WM_APIID_START_SCAN_EX : WM_APIID_START_SCAN);
                wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
                wr_le16(cb + 0x08, WM_STATECODE_PARENT_NOT_FOUND);
                queue_wm_cb(cb, 12);
            }
        }

        if (wm.connect_pending && wm.connect_timeout_frames > 0u) {
            if (--wm.connect_timeout_frames == 0u) {
                wm.connect_pending = 0;
                wm.state = WM_STATE_IDLE;
                uint8_t cb[32];
                memset(cb, 0, sizeof(cb));
                wr_le16(cb + 0x00, WM_APIID_START_CONNECT);
                wr_le16(cb + 0x02, WM_ERRCODE_FAILED);
                wr_le16(cb + 0x08, WM_STATECODE_CONNECT_START);
                queue_wm_cb(cb, 28);
            }
        }

        /* Non-blocking 60 Hz MPEND_IND / MP_IND tick so lobby & race never stall */
        if (wm.mp_flag && (wm.cb_count < PWM_CB_QUEUE_CAP / 2u)) {
            uint16_t freq = wm.mp_freq ? wm.mp_freq : 1u;
            if ((wm.frame_counter % freq) == 0u) {
                if (wm.mp_recv_buf_dirty) {
                    wm.mp_recv_buf_dirty = 0u;
                } else {
                    if (wm.aid == 0 && wm.mp_recv_buf_addr) {
                        uint8_t z[2] = {0u, 0u};
                        guest_write(bus, wm.mp_recv_buf_addr + 4u, z, 2u);
                    }
                    uint8_t cb[40];
                    memset(cb, 0, sizeof(cb));
                    wr_le16(cb + 0x00, WM_APIID_START_MP);
                    wr_le16(cb + 0x02, WM_ERRCODE_SUCCESS);
                    wr_le16(cb + 0x04, wm.aid == 0 ? WM_STATECODE_MPEND_IND : WM_STATECODE_MP_IND);
                    wr_le32(cb + 0x08, wm.mp_recv_buf_addr);
                    queue_wm_cb(cb, 40);
                }
            }
        }

        port12_drain_credits();
        port12_drain_cli_credits(bus);

        /* Port 12 stall watchdog: dump ARM9 + staging + MKDS gStruct217AA00 on 2s stall */
        if (wm.port12_session_active &&
            (wm.frame_counter - wm.last_port12_tx_frame >= 120u ||
             wm.frame_counter - wm.last_port12_rx_frame >= 120u) &&
            wm.frame_counter - wm.last_stall_log_frame >= 120u) {
            wm.last_stall_log_frame = wm.frame_counter;
            if (!wm.port12_session_stalled) {
                wm.port12_session_stalled = 1;
                wm.auto_backoff_frames = (wm.auto_backoff_frames == 0u)
                    ? 1u : (uint8_t)(wm.auto_backoff_frames * 2u);
                if (wm.auto_backoff_frames > 4u)
                    wm.auto_backoff_frames = 4u;
            }
            arm_t *cpu9 = (bus->arm9_pagetable) ? bus->arm9_pagetable->cpu : NULL;
            wm_diag_log("SeedlessDS: WM_HLE P12_STALL f=%u tx_age=%u rx_age=%u send=%u cred=%u deliv=%u,%u q=%u,%u cdel=%u cq=%u cb=%u fifo=%02x",
                        wm.frame_counter,
                        wm.frame_counter - wm.last_port12_tx_frame,
                        wm.frame_counter - wm.last_port12_rx_frame,
                        wm.port12_send_count, wm.port12_credits,
                        wm.port12_delivered[0], wm.port12_delivered[1],
                        wm.port12_q_count[0], wm.port12_q_count[1],
                        wm.port12_cli_delivered, wm.port12_cli_q_count,
                        wm.cb_count, bus->ipc_fifo[0].flags);
            if (cpu9) {
                wm_diag_log("SeedlessDS: WM_HLE P12_STALL arm9 pc=%08x cpsr=%08x irqp=%08x ie=%08x if=%08x ime=%x",
                            cpu9->pc, cpu9->cpsr, cpu9->irq_pending,
                            bus->io_mirror[0].irq.ie,
                            bus->io_mirror[0].irq.if_pending,
                            bus->io_mirror[0].irq.ime & 1u);
            }
            if (bus->cart && (bus->cart->game_code == 0x45434d41u ||
                              bus->cart->game_code == 0x50434d41u)) {
                uint8_t ptr_buf[4];
                if (guest_read(bus, 0x0217a9e0u, ptr_buf, 4)) {
                    uint32_t gs_ptr = rd_le32(ptr_buf);
                    if (gs_ptr >= 0x02000000u && gs_ptr < 0x023fe000u) {
                        uint8_t hdr[20], f454[2], ds_ret[4], aids[2];
                        uint32_t role = 0, phase = 0, f8 = 0, sub = 0, busy = 0;
                        uint16_t flags454 = 0, active_aids = 0;
                        uint32_t step_ret = 0;
                        if (guest_read(bus, gs_ptr, hdr, sizeof(hdr))) {
                            role = rd_le32(hdr + 0);
                            phase = rd_le32(hdr + 4);
                            f8 = rd_le32(hdr + 8);
                            sub = rd_le32(hdr + 12);
                            busy = rd_le32(hdr + 16);
                        }
                        if (guest_read(bus, gs_ptr + 0x454u, f454, 2))
                            flags454 = rd_le16(f454);
                        if (guest_read(bus, gs_ptr + 0x15F0u, ds_ret, 4))
                            step_ret = rd_le32(ds_ret);
                        if (guest_read(bus, gs_ptr + 0x15F6u, aids, 2))
                            active_aids = rd_le16(aids);
                        wm_diag_log("SeedlessDS: WM_HLE P12_STALL gs=%08x role=%u phase=%u f8=%u sub=%u busy=%u f454=%04x ds_ret=%u aids=%04x",
                                    gs_ptr, role, phase, f8, sub, busy, flags454, step_ret, active_aids);
                        uint8_t ds_ptr_buf[4];
                        if (guest_read(bus, gs_ptr + 0x15BCu, ds_ptr_buf, 4)) {
                            uint32_t ds_ptr = rd_le32(ds_ptr_buf);
                            if (ds_ptr >= 0x02000000u && ds_ptr < 0x023fe000u) {
                                uint32_t stride = 0x200u;
                                uint8_t tail508[22];
                                if (guest_read(bus, ds_ptr + 0x808u, tail508, sizeof(tail508)) &&
                                    rd_le16(tail508 + 14) == 12u) {
                                    stride = 0x200u;
                                } else {
                                    stride = 0x100u;
                                }
                                uint8_t tail[22], s0[4], s1[4], s2[4], s3[4];
                                memset(tail, 0, sizeof(tail));
                                memset(s0, 0, 4); memset(s1, 0, 4); memset(s2, 0, 4); memset(s3, 0, 4);
                                guest_read(bus, ds_ptr + stride * 4u + 8u, tail, sizeof(tail));
                                guest_read(bus, ds_ptr + stride * 0u, s0, 4);
                                guest_read(bus, ds_ptr + stride * 1u, s1, 4);
                                guest_read(bus, ds_ptr + stride * 2u, s2, 4);
                                guest_read(bus, ds_ptr + stride * 3u, s3, 4);
                                wm_diag_log("SeedlessDS: WM_HLE P12_STALL ds=%08x wi=%u si=%u ri=%u bmp=%04x st=%u dbl=%u ds0=%04x/%04x ds1=%04x/%04x ds2=%04x/%04x ds3=%04x/%04x",
                                            ds_ptr, rd_le16(tail + 0), rd_le16(tail + 2), rd_le16(tail + 4),
                                            rd_le16(tail + 6), rd_le16(tail + 20), rd_le16(tail + 16),
                                            rd_le16(s0), rd_le16(s0 + 2), rd_le16(s1), rd_le16(s1 + 2),
                                            rd_le16(s2), rd_le16(s2 + 2), rd_le16(s3), rd_le16(s3 + 2));
                            }
                        }
                    }
                }
            }
        }
    }

    if (wm.pxi_cooldown == 0u || !sl_changed)
        flush_pxi_queue(bus);
}
