#ifndef SEEDLESSDS_CORE_DLP_STREAM_H
#define SEEDLESSDS_CORE_DLP_STREAM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DLP_BULK_HDR_SIZE        16u
#define DLP_BULK_RAW_MAX         4096u

enum {
    DLP_BULK_KIND_DLP_SEG   = 1,
    DLP_BULK_KIND_WBT_BATCH = 2,
};

enum {
    DLP_BULK_FLAG_COMPRESSED = 0x01u,
    DLP_BULK_FLAG_END        = 0x02u,
};

typedef struct dlp_bulk_hdr {
    uint8_t  kind;
    uint8_t  flags;
    uint16_t raw_len;
    uint32_t offset;
    uint32_t total_size;
    uint16_t fid;
    uint16_t reserved;
} dlp_bulk_hdr_t;

void dlp_bulk_write_hdr(uint8_t *dst, const dlp_bulk_hdr_t *h);
void dlp_bulk_read_hdr(const uint8_t *src, dlp_bulk_hdr_t *h);

/* Fast LZSS bitstream compression/decompression.
 * Returns compressed/decompressed byte count, or 0 on error / dst_cap overflow.
 * If compressed output would exceed src_len, dlp_stream_compress returns 0
 * so the caller can send the raw uncompressed payload instead. */
size_t dlp_stream_compress(const uint8_t *src, size_t src_len,
                           uint8_t *dst, size_t dst_cap);
size_t dlp_stream_decompress(const uint8_t *src, size_t src_len,
                             uint8_t *dst, size_t expected_len);

#ifdef __cplusplus
}
#endif

#endif
