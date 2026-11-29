#ifndef SEEDLESSDS_LIBRETRO_NETWORK_H
#define SEEDLESSDS_LIBRETRO_NETWORK_H

#include "seedlessds/platform.h"
#include <libretro.h>

void seedless_network_platform_init(nds_platform_t *platform,
                                    retro_environment_t environment);
void seedless_network_pump(void);
int seedless_network_is_waiting(void);
int seedless_network_has_pending_tx(void);
int seedless_network_session_active(void);
int seedless_network_wireless_active(void);
typedef enum seedless_wireless_transport {
    SEEDLESS_WIRELESS_TRANSPORT_AUTO,
    SEEDLESS_WIRELESS_TRANSPORT_NETPLAY,
    SEEDLESS_WIRELESS_TRANSPORT_DIRECT,
    SEEDLESS_WIRELESS_TRANSPORT_MELONDS_LAN
} seedless_wireless_transport_t;

void seedless_network_set_enabled(int enabled);
void seedless_network_set_transport(seedless_wireless_transport_t transport);
void seedless_network_set_content(const char *path);
unsigned seedless_network_load_experiments(const char *system_dir);
unsigned seedless_network_get_experiments(void);
void seedless_network_set_experiments(unsigned mask);
typedef enum seedless_wireless_sync_mode {
    SEEDLESS_WIRELESS_SYNC_ADAPTIVE,
    SEEDLESS_WIRELESS_SYNC_LOCKSTEP,
    SEEDLESS_WIRELESS_SYNC_REALTIME
} seedless_wireless_sync_mode_t;

void seedless_network_set_sync_mode(seedless_wireless_sync_mode_t mode);
void seedless_network_set_internet_enabled(int enabled);
void seedless_network_shutdown(void);

#endif
