#ifndef SEEDLESSDS_CORE_WM_HLE_INTERNAL_H
#define SEEDLESSDS_CORE_WM_HLE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "memory/wm_hle.h"
#include "memory/dlp_stream.h"
#include "core/nds_state.h"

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

/* WMStatus 32-bit guest struct offsets (NitroSDK ARM9/ARM7 shared status) */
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
#define WM_PORT_KS                    13u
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
    PWM_MSG_BEACON      = 1,
    PWM_MSG_JOIN_REQ    = 2,
    PWM_MSG_JOIN_ACK    = 3,
    PWM_MSG_JOIN_NAK    = 4,
    PWM_MSG_DISCONNECT  = 5,
    PWM_MSG_PORT_DATA   = 6,
    PWM_MSG_PING        = 7,
    PWM_MSG_PONG        = 8,
    PWM_MSG_BULK_STREAM = 9,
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
 * Internal PXI Callback & Staging Queues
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

typedef struct wm_hle_game_ext wm_hle_game_ext_t;

typedef struct wm_hle_state {
    const wm_hle_game_ext_t *ext;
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
    uint8_t  ps_mode;

    /* Port 12 DataSharing staged pre-buffer (used by MKDS extension) */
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

    /* Phase 1: Host DLP bulk ROM stream (port 1 MB_Parent acceleration) */
    uint8_t  dlp_dlinfo_valid;
    uint16_t dlp_fid;
    uint32_t dlp_arm9_entry;
    uint32_t dlp_arm7_entry;
    uint32_t dlp_seg_size[3];
    uint8_t  dlp_stream_active;
    uint8_t  dlp_stream_done;
    uint8_t  dlp_srl_searched;
    uint32_t dlp_seg_rom_off[3];
    uint32_t dlp_stream_off;
    uint32_t dlp_stream_total;

    /* Phase 2: Port 4 WBT asset streaming acceleration */
    uint8_t  wbt_prefetch_active;
    uint8_t  wbt_prefetch_inflight;
    uint16_t wbt_prefetch_aid;
    uint16_t wbt_prefetch_bmp;
    uint8_t  wbt_prefetch_counter;
    uint32_t wbt_prefetch_block_id;
    uint32_t wbt_prefetch_next_seq;
    struct {
        uint32_t id;
        uint32_t size;
        uint8_t  valid;
    } wbt_binfo[256];
    uint16_t wbt_binfo_wr;
    uint16_t wbt_data_pkt_size;
    uint8_t  wbt_batch_buf[DLP_BULK_RAW_MAX];
    uint16_t wbt_batch_len;
    uint16_t wbt_batch_count;
    uint32_t wbt_batch_seq;
    uint16_t wbt_batch_dst_bmp;

    /* Client-side port 4 unpacked WBT RX staging queue */
    port12_cli_staged_pkt_t port4_cli_q[2048];
    uint16_t port4_cli_q_head;
    uint16_t port4_cli_q_tail;
    uint16_t port4_cli_q_count;

    /* Pending PXI callback queue */
    pwm_cb_entry_t cb_q[PWM_CB_QUEUE_CAP];
    uint32_t cb_read;
    uint32_t cb_write;
    uint32_t cb_count;
} wm_hle_state_t;

extern wm_hle_state_t wm;
extern int g_wm_hle_mode;
extern int g_wm_hle_delay_frames;

/* --------------------------------------------------------------------------
 * Little-Endian & Guest RAM Inline Helpers
 * -------------------------------------------------------------------------- */

static inline uint16_t wm_hle_rd16(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint16_t)b[0] | ((uint16_t)b[1] << 8);
}

static inline uint32_t wm_hle_rd32(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static inline void wm_hle_wr16(void *p, uint16_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v & 0xffu);
    b[1] = (uint8_t)(v >> 8);
}

static inline void wm_hle_wr32(void *p, uint32_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v & 0xffu);
    b[1] = (uint8_t)((v >> 8) & 0xffu);
    b[2] = (uint8_t)((v >> 16) & 0xffu);
    b[3] = (uint8_t)((v >> 24) & 0xffu);
}

/* --------------------------------------------------------------------------
 * Core Services (wm_hle_core.c)
 * -------------------------------------------------------------------------- */

void wm_hle_diag_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uint32_t wm_hle_now_ms(void);
int wm_hle_popcount16(uint16_t v);

int wm_hle_guest_read(bus_t *bus, uint32_t addr, void *dst, size_t len);
int wm_hle_guest_write(bus_t *bus, uint32_t addr, const void *src, size_t len);
void wm_hle_guest_wr16(bus_t *bus, uint32_t addr, uint16_t v);
void wm_hle_guest_wr32(bus_t *bus, uint32_t addr, uint32_t v);

void wm_hle_sync_guest_status(bus_t *bus);
void wm_hle_queue_cb(const void *payload, uint16_t len);
void wm_hle_queue_simple_cb(uint16_t apiid, uint16_t errcode);
void wm_hle_queue_port_recv(uint16_t port, uint16_t src_aid, const uint8_t *src_mac,
                            uint16_t seq_no, const uint8_t *data, uint16_t data_len);
void wm_hle_queue_pxi_word(uint8_t tag, uint32_t word_data);
void wm_hle_flush_pxi_queue(bus_t *bus);

int wm_hle_send_pwm_packet(uint8_t type, uint8_t port, uint8_t flags,
                           const uint8_t *dst_mac, uint16_t tgid, uint16_t seq,
                           uint32_t ggid, uint32_t echo_ts_ms,
                           const void *payload, uint16_t payload_len);
int wm_hle_send_pwm_bulk(uint8_t kind, uint8_t extra_flags, uint16_t raw_len,
                         uint32_t offset, uint32_t total_size, uint16_t fid,
                         const uint8_t *dst_mac, const uint8_t *raw_data);

/* --------------------------------------------------------------------------
 * Generic NitroSDK Subsystems (MB/DLP & WBT)
 * -------------------------------------------------------------------------- */

void wm_hle_mb_reset(void);
int wm_hle_mb_on_tx_port1(bus_t *bus, const uint8_t *payload, uint16_t send_data_size);
int wm_hle_mb_on_rx_port1(bus_t *bus, const pwm_wire_hdr_t *h,
                          const uint8_t *payload, uint16_t data_len);
void wm_hle_mb_tick(bus_t *bus, uint32_t sl);

void wm_hle_wbt_reset(void);
int wm_hle_wbt_is_fast_cmd(uint16_t port, uint16_t send_data_size, const uint8_t *payload);
int wm_hle_wbt_on_tx_port4(uint16_t dest_bitmap, const uint8_t *payload, uint16_t send_data_size);
int wm_hle_wbt_on_rx_port4(const pwm_wire_hdr_t *h, const uint8_t *payload, uint16_t data_len);
void wm_hle_wbt_on_rx_batch(const pwm_wire_hdr_t *h, const dlp_bulk_hdr_t *bh, const uint8_t *src);
void wm_hle_wbt_tick(uint32_t sl, int is_midframe, int is_vblank);
void wm_hle_wbt_drain_cli_rx(void);

#endif
