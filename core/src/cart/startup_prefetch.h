#ifndef SEEDLESSDS_CART_STARTUP_PREFETCH_H
#define SEEDLESSDS_CART_STARTUP_PREFETCH_H

#include "cart.h"

#if defined(__linux__) && !defined(__ANDROID__)
void cart_startup_prefetch_open(const rom_image_t *rom, const char *cache_dir);
void cart_startup_prefetch_record(uint32_t offset, uint32_t size);
void cart_startup_prefetch_frame(void);
void cart_startup_prefetch_stop_recording(void);
void cart_startup_prefetch_close(void);
#else
static inline void cart_startup_prefetch_open(const rom_image_t *rom, const char *cache_dir)
{
    (void)rom;
    (void)cache_dir;
}
static inline void cart_startup_prefetch_record(uint32_t offset, uint32_t size)
{
    (void)offset;
    (void)size;
}
static inline void cart_startup_prefetch_frame(void) {}
static inline void cart_startup_prefetch_stop_recording(void) {}
static inline void cart_startup_prefetch_close(void) {}
#endif

#endif
