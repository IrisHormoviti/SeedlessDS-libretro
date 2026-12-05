#include "memory/dlp_stream.h"

#include <string.h>

#define LZ_HASH_BITS 10u
#define LZ_HASH_SIZE (1u << LZ_HASH_BITS)
#define LZ_WINDOW    4096u
#define LZ_MIN_MATCH 3u
#define LZ_MAX_MATCH 18u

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

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void dlp_bulk_write_hdr(uint8_t *dst, const dlp_bulk_hdr_t *h) {
    dst[0] = h->kind;
    dst[1] = h->flags;
    wr16(dst + 2, h->raw_len);
    wr32(dst + 4, h->offset);
    wr32(dst + 8, h->total_size);
    wr16(dst + 12, h->fid);
    wr16(dst + 14, h->reserved);
}

void dlp_bulk_read_hdr(const uint8_t *src, dlp_bulk_hdr_t *h) {
    h->kind = src[0];
    h->flags = src[1];
    h->raw_len = rd16(src + 2);
    h->offset = rd32(src + 4);
    h->total_size = rd32(src + 8);
    h->fid = rd16(src + 12);
    h->reserved = rd16(src + 14);
}

static uint32_t lz_hash3(const uint8_t *p) {
    return (((uint32_t)p[0] << 10) ^ ((uint32_t)p[1] << 5) ^ (uint32_t)p[2]) &
           (LZ_HASH_SIZE - 1u);
}

size_t dlp_stream_compress(const uint8_t *src, size_t src_len,
                           uint8_t *dst, size_t dst_cap) {
    if (!src || !dst || src_len == 0u || dst_cap == 0u)
        return 0u;

    int32_t head[LZ_HASH_SIZE];
    for (size_t i = 0; i < LZ_HASH_SIZE; i++)
        head[i] = -1;

    size_t sp = 0u;
    size_t dp = 0u;

    while (sp < src_len) {
        if (dp >= dst_cap || dp >= src_len)
            return 0u;
        size_t flag_pos = dp++;
        uint8_t flags = 0u;

        for (uint8_t bit = 0; bit < 8u && sp < src_len; bit++) {
            size_t best_len = 0u;
            size_t best_dist = 0u;

            if (sp + LZ_MIN_MATCH <= src_len) {
                uint32_t h = lz_hash3(src + sp);
                int32_t cand = head[h];
                head[h] = (int32_t)sp;

                if (cand >= 0) {
                    size_t dist = sp - (size_t)cand;
                    if (dist >= 1u && dist <= LZ_WINDOW) {
                        size_t max_l = src_len - sp;
                        if (max_l > LZ_MAX_MATCH)
                            max_l = LZ_MAX_MATCH;
                        size_t l = 0u;
                        while (l < max_l && src[(size_t)cand + l] == src[sp + l])
                            l++;
                        if (l >= LZ_MIN_MATCH) {
                            best_len = l;
                            best_dist = dist;
                        }
                    }
                }
            }

            if (best_len >= LZ_MIN_MATCH) {
                if (dp + 2u > dst_cap || dp + 2u >= src_len)
                    return 0u;
                flags |= (uint8_t)(1u << bit);
                uint16_t tok = (uint16_t)(((best_dist - 1u) << 4) |
                                          (best_len - LZ_MIN_MATCH));
                wr16(dst + dp, tok);
                dp += 2u;
                for (size_t k = 1u; k < best_len; k++) {
                    if (sp + k + LZ_MIN_MATCH <= src_len)
                        head[lz_hash3(src + sp + k)] = (int32_t)(sp + k);
                }
                sp += best_len;
            } else {
                if (dp + 1u > dst_cap || dp + 1u >= src_len)
                    return 0u;
                dst[dp++] = src[sp++];
            }
        }
        dst[flag_pos] = flags;
    }

    return (dp < src_len) ? dp : 0u;
}

size_t dlp_stream_decompress(const uint8_t *src, size_t src_len,
                             uint8_t *dst, size_t expected_len) {
    if (!src || !dst || src_len == 0u || expected_len == 0u)
        return 0u;

    size_t sp = 0u;
    size_t dp = 0u;

    while (sp < src_len && dp < expected_len) {
        uint8_t flags = src[sp++];
        for (uint8_t bit = 0; bit < 8u && dp < expected_len; bit++) {
            if (flags & (uint8_t)(1u << bit)) {
                if (sp + 2u > src_len)
                    return 0u;
                uint16_t tok = rd16(src + sp);
                sp += 2u;
                size_t len = (size_t)(tok & 0x0Fu) + LZ_MIN_MATCH;
                size_t dist = (size_t)(tok >> 4) + 1u;
                if (dist > dp || dp + len > expected_len)
                    return 0u;
                for (size_t k = 0; k < len; k++) {
                    dst[dp] = dst[dp - dist];
                    dp++;
                }
            } else {
                if (sp >= src_len)
                    return 0u;
                dst[dp++] = src[sp++];
            }
        }
    }

    return (dp == expected_len) ? dp : 0u;
}
