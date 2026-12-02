#ifndef SEEDLESSDS_CORE_DLP_CLIENT_H
#define SEEDLESSDS_CORE_DLP_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DLP_MAX_HOSTS            16
#define DLP_GAME_NAME_LEN        48
#define DLP_GAME_INTRO_LEN       96
#define DLP_USER_NAME_LEN        10
#define DLP_MESSAGE_LEN          48
#define DLP_ICON_DATA_SIZE       512
#define DLP_ICON_PALETTE_COLORS  16
#define DLP_MBPARAM_SIZE         64

typedef enum dlp_state {
    DLP_STATE_IDLE = 0,
    DLP_STATE_SCANNING,
    DLP_STATE_CONNECTING,
    DLP_STATE_REQUESTING,
    DLP_STATE_DOWNLOADING,
    DLP_STATE_BOOT_READY,
    DLP_STATE_ERROR
} dlp_state_t;

typedef struct dlp_host_entry {
    uint8_t  valid;
    uint8_t  is_wm_hle;
    uint8_t  mac[6];
    uint8_t  bssid[6];
    uint32_t ggid;
    uint16_t tgid;
    uint16_t channel;
    uint16_t parent_max_size;
    uint16_t child_max_size;
    uint8_t  file_no;
    uint8_t  max_players;
    uint8_t  now_players;
    uint8_t  parent_color;
    uint16_t game_name[DLP_GAME_NAME_LEN];
    uint16_t game_intro[DLP_GAME_INTRO_LEN];
    uint16_t parent_name[DLP_USER_NAME_LEN];
    uint16_t icon_palette[DLP_ICON_PALETTE_COLORS];
    uint8_t  icon_pixels[DLP_ICON_DATA_SIZE];
    uint8_t  has_icon;
    uint8_t  has_fixed;
    uint8_t  has_volat;
    uint8_t  seq_fixed;
    uint8_t  seq_volat;
    uint32_t fixed_frag_mask;
    uint32_t fixed_frag_total_mask;
    uint8_t  fixed_frag_stride;
    uint8_t  logged_beacon;
    uint8_t  fixed_raw[1024];
    uint16_t fixed_raw_len;
    uint64_t last_seen_ms;
} dlp_host_entry_t;

typedef struct dlp_status {
    dlp_state_t state;
    int         host_count;
    int         selected_index;
    uint16_t    got_blocks;
    uint16_t    total_blocks;
    uint32_t    bytes_received;
    uint32_t    bytes_total;
    char        status_text[96];
} dlp_status_t;

struct nds_platform;

void dlp_client_init(const struct nds_platform *plat,
                     const uint16_t *nickname, size_t nick_len, uint8_t fav_color);
void dlp_client_reset(void);
void dlp_client_start_scan(void);
int  dlp_client_join(int host_index);
void dlp_client_cancel(void);
void dlp_client_tick(void);
void dlp_client_feed_packet(uint32_t kind, const uint8_t *data, size_t len);

void dlp_client_get_status(dlp_status_t *out);
int  dlp_client_get_host(int idx, dlp_host_entry_t *out);
int  dlp_client_get_local_name(uint16_t *out, size_t cap, size_t *len);
int  dlp_client_get_local_message(uint16_t *out, size_t cap, size_t *len);
int  dlp_client_take_boot_image(const uint8_t **rom_data, size_t *rom_size,
                                uint8_t *mb_param_64);

#ifdef __cplusplus
}
#endif

#endif
