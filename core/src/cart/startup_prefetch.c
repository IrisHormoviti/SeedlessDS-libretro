#include "startup_prefetch.h"

#if defined(__linux__) && !defined(__ANDROID__)
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core_internals.h"

#define CHUNK_SHIFT 14
#define CHUNK_SIZE (1u << CHUNK_SHIFT)
#define MAX_CHUNKS 1536u
#define BOOT_CHUNKS 128u
#define RECORD_FRAMES 4500u
#define BOOT_BUDGET_US 200000u
#define CACHE_MAGIC UINT32_C(0x31505352)

/* Host-side state for the active cartridge. It is independent of savestates. */
static struct {
    char path[4096];
    uint32_t chunks[MAX_CHUNKS];
    uint8_t seen[UINT32_C(1) << (32 - CHUNK_SHIFT - 3)];
    uint32_t mapping_size;
    unsigned count;
    unsigned cached_count;
    unsigned frames_left;
    int rom_fd;
    unsigned worker_first;
    pthread_t worker;
    int worker_started;
} startup;

static atomic_bool stop_worker;

static void add_chunk(uint32_t chunk)
{
    uint8_t mask = 1u << (chunk & 7u);
    uint8_t *seen = &startup.seen[chunk >> 3];
    if (startup.count < MAX_CHUNKS && !(*seen & mask)) {
        *seen |= mask;
        startup.chunks[startup.count++] = chunk;
    }
}

static void load_chunks(void)
{
    int fd = open(startup.path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return;
    FILE *file = fdopen(fd, "rb");
    if (!file) {
        close(fd);
        return;
    }
    uint32_t header[2];
    uint32_t chunks[MAX_CHUNKS];
    if (fread(header, sizeof header, 1, file) == 1 &&
        header[0] == CACHE_MAGIC && header[1] <= MAX_CHUNKS &&
        fread(chunks, sizeof chunks[0], header[1], file) == header[1]) {
        for (unsigned i = 0; i < header[1]; i++) {
            if (chunks[i] <= (startup.mapping_size - 1) >> CHUNK_SHIFT)
                add_chunk(chunks[i]);
        }
    }
    fclose(file);
    startup.cached_count = startup.count;
}

static int warm_chunk(unsigned index, uint8_t *buffer)
{
    uint32_t offset = startup.chunks[index] << CHUNK_SHIFT;
    uint32_t size = startup.mapping_size - offset;
    if (size > CHUNK_SIZE)
        size = CHUNK_SIZE;
    return pread(startup.rom_fd, buffer, size, offset) == (ssize_t)size;
}

static void *warm_remaining_chunks(void *unused)
{
    (void)unused;
    uint8_t buffer[CHUNK_SIZE];

    /* The emulation thread can append chunks while we prefetch the fixed
     * prefix loaded from disk. We join before closing the ROM descriptor. */
    for (unsigned i = startup.worker_first; i < startup.cached_count; i++) {
        if (atomic_load_explicit(&stop_worker, memory_order_relaxed) ||
            !warm_chunk(i, buffer))
            break;
    }
    return NULL;
}

void cart_startup_prefetch_open(const rom_image_t *rom, const char *cache_dir)
{
    const char *root = getenv("SEEDLESS_ROOT");
    if (!root || !*root || rom->secure_limit < CART_HEADER_SIZE || !rom->mapped)
        return;

    int fd = (int)rom->fd;
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size < rom->secure_limit)
        return;

    /* Distinguish patched ROMs with the same DS header. Replacement or an
     * in-place edit invalidates this file's previous read pattern. */
    const uint64_t identity[] = {
        info.st_dev, info.st_ino, info.st_size, info.st_mtim.tv_sec,
        info.st_mtim.tv_nsec
    };
    uint32_t file_key = util_crc32_buffer_padded((const uint8_t *)identity, sizeof identity);
    uint32_t header_key = util_crc32_buffer_padded(rom->data, CART_HEADER_SIZE);
    int length = snprintf(startup.path, sizeof startup.path,
                          "%s%s%s/rom_startup_%08x_%08x.bin",
                          cache_dir[0] == '/' ? "" : root,
                          cache_dir[0] == '/' ? "" : "/",
                          cache_dir, header_key, file_key);
    if (length < 0 || (size_t)length >= sizeof startup.path) {
        startup.path[0] = 0;
        return;
    }

    startup.rom_fd = fd;
    startup.mapping_size = rom->secure_limit;
    startup.frames_left = RECORD_FRAMES;
    load_chunks();

    if (startup.cached_count == 0)
        return;

    /* The first reads can come on frame one. Warm that prefix during boot
     * and stage later intro assets while the game runs. */
    uint64_t begin, now;
    time_now_microseconds(&begin);
    uint8_t buffer[CHUNK_SIZE];
    unsigned index = 0;
    while (index < startup.cached_count && index < BOOT_CHUNKS) {
        if (!warm_chunk(index, buffer))
            return;
        index++;
        time_now_microseconds(&now);
        if (now - begin >= BOOT_BUDGET_US)
            break;
    }
    if (index < startup.cached_count) {
        startup.worker_first = index;
        atomic_store_explicit(&stop_worker, 0, memory_order_relaxed);
        startup.worker_started =
            pthread_create(&startup.worker, NULL, warm_remaining_chunks, NULL) == 0;
    }
}

void cart_startup_prefetch_record(uint32_t offset, uint32_t size)
{
    if (startup.frames_left == 0 || startup.count == MAX_CHUNKS ||
        size == 0 || offset >= startup.mapping_size)
        return;
    if (size > startup.mapping_size - offset)
        size = startup.mapping_size - offset;
    uint32_t last = (offset + size - 1) >> CHUNK_SHIFT;
    for (uint32_t chunk = offset >> CHUNK_SHIFT; chunk <= last; chunk++)
        add_chunk(chunk);
}

void cart_startup_prefetch_frame(void)
{
    if (startup.frames_left != 0)
        startup.frames_left--;
}

void cart_startup_prefetch_stop_recording(void)
{
    /* A restored state can read from an unrelated point in the game. */
    startup.frames_left = 0;
}

void cart_startup_prefetch_close(void)
{
    if (startup.worker_started) {
        atomic_store_explicit(&stop_worker, 1, memory_order_relaxed);
        pthread_join(startup.worker, NULL);
    }
    if (startup.count > startup.cached_count) {
        char temporary[sizeof startup.path + sizeof ".XXXXXX"];
        snprintf(temporary, sizeof temporary, "%s.XXXXXX", startup.path);
        int fd = mkstemp(temporary);
        if (fd >= 0) {
            FILE *file = fdopen(fd, "wb");
            if (file) {
                uint32_t header[] = {CACHE_MAGIC, startup.count};
                int ok = fwrite(header, sizeof header, 1, file) == 1 &&
                    fwrite(startup.chunks, sizeof startup.chunks[0], startup.count, file) ==
                    startup.count;
                if (fclose(file) == 0 && ok)
                    (void)rename(temporary, startup.path);
            } else {
                close(fd);
            }
            unlink(temporary);
        }
    }
    memset(&startup, 0, sizeof startup);
}
#endif
