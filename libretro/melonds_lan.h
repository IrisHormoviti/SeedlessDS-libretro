#ifndef SEEDLESSDS_LIBRETRO_MELONDS_LAN_H
#define SEEDLESSDS_LIBRETRO_MELONDS_LAN_H

#include <stddef.h>
#include <stdint.h>

typedef void (*seedless_melonds_packet_fn)(uint8_t kind, uint16_t aid,
                                           uint64_t timestamp,
                                           const void *data, size_t length);
typedef void (*seedless_melonds_log_fn)(int level, const char *message);

void seedless_melonds_lan_init(seedless_melonds_packet_fn receive,
                               seedless_melonds_log_fn log);
void seedless_melonds_lan_pump(int enabled, int begin);
int seedless_melonds_lan_ready(void);
int seedless_melonds_lan_send(uint8_t kind, uint16_t aid,
                              uint64_t timestamp,
                              const void *data, size_t length);
void seedless_melonds_lan_shutdown(void);

#endif
