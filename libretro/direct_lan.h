#ifndef SEEDLESSDS_LIBRETRO_DIRECT_LAN_H
#define SEEDLESSDS_LIBRETRO_DIRECT_LAN_H

#include <stddef.h>
#include <stdint.h>

typedef void (*seedless_direct_packet_fn)(uint8_t kind, uint16_t aid,
                                          uint64_t timestamp,
                                          const void *data, size_t length);
typedef void (*seedless_direct_log_fn)(int level, const char *message);

void seedless_direct_lan_init(seedless_direct_packet_fn receive,
                              seedless_direct_log_fn log);
void seedless_direct_lan_set_instance(uint32_t instance);
void seedless_direct_lan_set_fingerprint(uint64_t fingerprint);
void seedless_direct_lan_set_compression(int enabled);
void seedless_direct_lan_get_stats(uint64_t *raw_bytes, uint64_t *wire_bytes);
int seedless_direct_lan_start(void);
void seedless_direct_lan_stop(void);
int seedless_direct_lan_ready(void);
unsigned seedless_direct_lan_peers(void);
int seedless_direct_lan_send(uint8_t kind, uint16_t aid, uint64_t timestamp,
                             const void *payload, size_t length);
void seedless_direct_lan_pump(void);
void seedless_direct_lan_shutdown(void);

#endif
