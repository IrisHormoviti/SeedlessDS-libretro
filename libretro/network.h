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
void seedless_network_set_enabled(int enabled);
void seedless_network_set_transport(int melonds_lan);
void seedless_network_set_lockstep(int lockstep);
void seedless_network_set_internet_enabled(int enabled);
void seedless_network_shutdown(void);

#endif
