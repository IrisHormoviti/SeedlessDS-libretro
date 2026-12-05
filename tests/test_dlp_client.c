#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "memory/dlp_client.h"
#include "memory/dlp_stream.h"
#include "seedlessds/platform.h"
#include "dlp_ui.h"

/* Mock platform wireless transport */
static uint8_t tx_packets[64][512];
static size_t tx_lens[64];
static int tx_count = 0;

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

static int mock_wireless_send(void *user, nds_wireless_tx_kind_t kind, const void *data,
                              size_t len, uint64_t ts, uint16_t aid) {
    (void)user;
    (void)kind;
    (void)ts;
    (void)aid;
    if (tx_count < 64 && len <= 512) {
        memcpy(tx_packets[tx_count], data, len);
        tx_lens[tx_count] = len;
        tx_count++;
    }
    return (int)len;
}

static int mock_wireless_recv_host(void *user, void *data, size_t cap,
                                   uint64_t *ts, nds_wireless_rx_kind_t *kind,
                                   int wait) {
    (void)user; (void)data; (void)cap; (void)ts; (void)kind; (void)wait;
    return 0;
}

static int mock_get_mac(void *user, uint8_t mac[6]) {
    (void)user;
    uint8_t m[6] = {0x00, 0x09, 0xbf, 0xaa, 0xbb, 0xcc};
    memcpy(mac, m, 6);
    return 1;
}

static nds_platform_t mock_plat;

const nds_platform_t *nds_platform_default(void) {
    mock_plat.network.wireless_send = mock_wireless_send;
    mock_plat.network.wireless_receive_host_packet = mock_wireless_recv_host;
    mock_plat.network.wireless_get_local_mac = mock_get_mac;
    return &mock_plat;
}

static void build_pwm_header(uint8_t *buf, uint8_t type, uint8_t aid, uint8_t port,
                             const uint8_t mac[6], uint32_t ggid, uint16_t tgid,
                             uint16_t plen) {
    memset(buf, 0, 40);
    buf[0] = 'P'; buf[1] = 'W'; buf[2] = 'M'; buf[3] = 0x01;
    buf[4] = type;
    buf[5] = aid;
    buf[6] = port;
    memcpy(buf + 8, mac, 6);
    wr16(buf + 20, tgid);
    wr32(buf + 24, ggid);
    wr16(buf + 36, plen);
}

static void test_beacon_reassembly_and_download(void) {
    const uint8_t host_mac[6] = {0x00, 0x09, 0xbf, 0x11, 0x22, 0x33};
    const uint32_t ggid = 0x00000178u;
    const uint16_t tgid = 0x1234u;

    tx_count = 0;
    dlp_client_init(NULL, NULL, 0, 2);
    dlp_client_start_scan();

    /* Build MBGameInfoFixed (544 icon + 22 parent + 2 + 96 name + 192 intro = 856 bytes) */
    uint8_t fixed[856];
    memset(fixed, 0, sizeof(fixed));
    /* Icon palette color 1 = bright red, pixel (0,0) = 1 */
    wr16(fixed + 2, 0x001Fu);
    fixed[32] = 0x01u;
    /* Parent nick "Host" */
    fixed[544] = 0x03;
    fixed[545] = 4;
    wr16(fixed + 546, 'H'); wr16(fixed + 548, 'o');
    wr16(fixed + 550, 's'); wr16(fixed + 552, 't');
    fixed[566] = 8; /* maxPlayerNum */
    /* Game name "Mario Kart DS" */
    const char *gname = "Mario Kart DS";
    for (int i = 0; gname[i]; i++)
        wr16(fixed + 568 + i * 2, (uint16_t)gname[i]);
    /* Game intro */
    const char *gintro = "Wireless Download Play!";
    for (int i = 0; gintro[i]; i++)
        wr16(fixed + 664 + i * 2, (uint16_t)gintro[i]);

    /* Feed 9 fragments of 98 bytes via PWM_MSG_BEACON */
    uint8_t frag_max = (uint8_t)((sizeof(fixed) + 97u) / 98u);
    for (uint8_t f = 0; f < frag_max; f++) {
        uint8_t pkt[40 + 192];
        uint8_t bss[192];
        memset(bss, 0, sizeof(bss));
        wr16(bss + 0x36, 7u);
        wr16(bss + 0x4C, 256u);
        wr16(bss + 0x4E, 16u);
        size_t off = (size_t)f * 98u;
        size_t chunk = (sizeof(fixed) - off > 98u) ? 98u : (sizeof(fixed) - off);
        uint8_t ugi_len = (uint8_t)(14u + chunk);
        bss[0x4A] = ugi_len;
        bss[0x4B] = 0x03u; /* ENTRY | MB */
        uint8_t *ugi = bss + 0x50;
        wr32(ugi + 0, ggid);
        ugi[4] = (uint8_t)((1u << 2) | 0u); /* fileNo=1, attr=FIXED_NORMAL */
        ugi[5] = 1u; /* seqFixed */
        ugi[6] = 1u; /* seqVolat */
        ugi[10] = f;
        ugi[11] = frag_max;
        ugi[12] = (uint8_t)chunk;
        memcpy(ugi + 14, fixed + off, chunk);

        build_pwm_header(pkt, 1 /* BEACON */, 0, 0, host_mac, ggid, tgid, 192);
        memcpy(pkt + 40, bss, 192);
        dlp_client_feed_packet(0, pkt, 40 + 192);
    }

    /* Also feed VOLAT beacon with nowPlayerNum=3 */
    {
        uint8_t pkt[40 + 192], bss[192];
        memset(bss, 0, sizeof(bss));
        wr16(bss + 0x36, 7u);
        wr16(bss + 0x4C, 256u);
        wr16(bss + 0x4E, 16u);
        bss[0x4A] = 16u;
        bss[0x4B] = 0x03u; /* ENTRY | MB */
        wr32(bss + 0x50, ggid);
        bss[0x54] = (uint8_t)((1u << 2) | 2u); /* VOLAT */
        bss[0x5A] = 3u;
        build_pwm_header(pkt, 1, 0, 0, host_mac, ggid, tgid, 192);
        memcpy(pkt + 40, bss, 192);
        dlp_client_feed_packet(0, pkt, 40 + 192);
    }

    dlp_status_t st;
    dlp_client_get_status(&st);
    assert(st.host_count == 1);

    dlp_host_entry_t h;
    assert(dlp_client_get_host(0, &h));
    assert(h.has_fixed == 1);
    assert(h.has_icon == 1);
    assert(h.now_players == 3);
    assert(h.max_players == 8);
    assert(h.file_no == 1);
    assert(h.game_name[0] == 'M' && h.game_name[1] == 'a');

    /* Render UI smoke test */
    uint32_t top[DLP_UI_SCREEN_W * DLP_UI_SCREEN_H];
    uint32_t bot[DLP_UI_SCREEN_W * DLP_UI_SCREEN_H];
    dlp_ui_input_t in = {0};
    dlp_ui_reset();
    dlp_ui_update_and_render(&in, top, bot);

    /* Join host 0 */
    assert(dlp_client_join(0) == 1);
    assert(tx_count == 1);

    /* Host sends JOIN_ACK (AID=2) */
    {
        uint8_t pkt[42];
        build_pwm_header(pkt, 3 /* JOIN_ACK */, 0, 0, host_mac, ggid, tgid, 2);
        wr16(pkt + 40, 2u);
        dlp_client_feed_packet(0, pkt, sizeof(pkt));
    }

    /* Host sends PARENT_SENDSTART */
    {
        uint8_t pkt[43];
        build_pwm_header(pkt, 6 /* PORT_DATA */, 0, 1 /* WM_PORT_BT */, host_mac, ggid, tgid, 3);
        wr16(pkt + 40, 0x0004u);
        pkt[42] = 1; /* MB_COMM_TYPE_PARENT_SENDSTART */
        dlp_client_feed_packet(0, pkt, sizeof(pkt));
    }
    assert(tx_count >= 2);

    /* Host sends PARENT_DL_FILEINFO: 3 segments in NitroSDK MBi_defaultLoadSegList order
     * (Header 0x160B, ARM9 300B, ARM7 200B) */
    uint8_t dlinfo[64];
    memset(dlinfo, 0, sizeof(dlinfo));
    wr32(dlinfo + 0, 0x02000800u); /* arm9Entry */
    wr32(dlinfo + 4, 0x02380000u); /* arm7Entry */
    /* Seg 0: ROM Header */
    wr32(dlinfo + 12, 0x027FFE00u); wr32(dlinfo + 16, 0x027FFE00u); wr32(dlinfo + 20, 0x160u);
    /* Seg 1: ARM9 */
    wr32(dlinfo + 28, 0x02000000u); wr32(dlinfo + 32, 0x02000000u); wr32(dlinfo + 36, 300u);
    /* Seg 2: ARM7 */
    wr32(dlinfo + 44, 0x02380000u); wr32(dlinfo + 48, 0x02380000u); wr32(dlinfo + 52, 200u);
    {
        uint8_t pkt[40 + 3 + 64];
        build_pwm_header(pkt, 6, 0, 1, host_mac, ggid, tgid, 3 + 64);
        wr16(pkt + 40, 0x0004u);
        pkt[42] = 3; /* PARENT_DL_FILEINFO */
        memcpy(pkt + 43, dlinfo, sizeof(dlinfo));
        dlp_client_feed_packet(0, pkt, sizeof(pkt));
    }

    dlp_client_get_status(&st);
    assert(st.state == DLP_STATE_DOWNLOADING);
    /* 250 bytes/block (pmax=256 - 6) -> seg0=2 blocks, seg1=2 blocks, seg2=1 block -> total=5 */
    assert(st.total_blocks == 5);

    /* Send all 5 blocks */
    uint8_t seg0[0x160], seg1[300], seg2[200];
    memset(seg0, 0, sizeof(seg0));
    memcpy(seg0, "MARIOKARTDS", 11);
    memcpy(seg0 + 12, "AMCE", 4);
    memset(seg1, 0x9Au, sizeof(seg1));
    memset(seg2, 0x7Au, sizeof(seg2));

    const uint8_t *segs[3] = {seg0, seg1, seg2};
    const uint32_t sizes[3] = {0x160u, 300u, 200u};
    uint16_t seq = 0;
    for (int s = 0; s < 3; s++) {
        for (uint32_t off = 0; off < sizes[s]; off += 250u) {
            uint16_t chunk = (sizes[s] - off > 250u) ? 250u : (uint16_t)(sizes[s] - off);
            uint8_t pkt[40 + 2 + 5 + 250];
            build_pwm_header(pkt, 6, 0, 1, host_mac, ggid, tgid, (uint16_t)(2 + 5 + chunk));
            wr16(pkt + 40, 0x0004u);
            pkt[42] = 4; /* PARENT_DATA */
            wr16(pkt + 43, 1); /* fid */
            wr16(pkt + 45, seq++);
            memcpy(pkt + 47, segs[s] + off, chunk);
            dlp_client_feed_packet(0, pkt, (size_t)(47 + chunk));
        }
    }

    /* Host sends PARENT_BOOTREQ */
    {
        uint8_t pkt[43];
        build_pwm_header(pkt, 6, 0, 1, host_mac, ggid, tgid, 3);
        wr16(pkt + 40, 0x0004u);
        pkt[42] = 5; /* PARENT_BOOTREQ */
        dlp_client_feed_packet(0, pkt, sizeof(pkt));
    }

    const uint8_t *rom = NULL;
    size_t rom_sz = 0;
    uint8_t mb_param[DLP_MBPARAM_SIZE];
    assert(dlp_client_take_boot_image(&rom, &rom_sz, mb_param) == 1);
    assert(rom != NULL && rom_sz >= 0x4000u + 300u);
    assert(memcmp(rom + 12, "AMCE", 4) == 0);
    assert(rd32(rom + 0x24) == 0x02000800u);
    assert(rd32(rom + 0x2C) == 300u);
    assert(rd32(rom + 0x34) == 0x02380000u);
    assert(rd32(rom + 0x3C) == 200u);
    assert(rd16(mb_param) == 2u); /* MB_TYPE_MULTIBOOT */
    assert(memcmp(rom + rd32(rom + 0x20), seg1, 300u) == 0);
    assert(memcmp(rom + rd32(rom + 0x30), seg2, 200u) == 0);

    dlp_client_reset();
    printf("PASS: test_dlp_client (beacon reassembly, MB_COMM transfer, UI render, boot image + MBParam)\n");
}

static void test_mkds_510_byte_blocks_and_late_disconnect(void) {
    tx_count = 0;
    dlp_client_init(&mock_plat, NULL, 0, 0);
    dlp_client_start_scan();

    const uint8_t host_mac[6] = {0x00, 0x09, 0xbf, 0x11, 0x22, 0x33};
    const uint32_t ggid = 0x00000025u;
    const uint16_t tgid = 0x0001u;

    uint8_t bss[192];
    memset(bss, 0, sizeof(bss));
    wr16(bss + 0x00, 96u);
    memcpy(bss + 0x04, host_mac, 6);
    wr16(bss + 0x36, 7u);
    wr16(bss + 0x4C, 510u); /* MKDS parent_max_size = 510 -> bsize = 504 */
    wr16(bss + 0x4E, 8u);   /* MKDS child_max_size = 8 */
    bss[0x4A] = 16u;
    bss[0x4B] = 0x03u;
    wr32(bss + 0x50, ggid);
    bss[0x54] = (uint8_t)((1u << 2) | 2u);
    bss[0x5A] = 1u;

    uint8_t pkt[600];
    build_pwm_header(pkt, 1, 0, 0, host_mac, ggid, tgid, 192);
    memcpy(pkt + 40, bss, 192);
    dlp_client_feed_packet(0, pkt, 40 + 192);

    assert(dlp_client_join(0) == 1);
    build_pwm_header(pkt, 3 /* JOIN_ACK */, 0, 0, host_mac, ggid, tgid, 2);
    wr16(pkt + 40, 1u);
    dlp_client_feed_packet(0, pkt, 42);

    build_pwm_header(pkt, 6, 0, 1, host_mac, ggid, tgid, 3);
    wr16(pkt + 40, 0x0002u);
    pkt[42] = 1; /* PARENT_SENDSTART */
    dlp_client_feed_packet(0, pkt, 43);

    uint8_t dlinfo[64];
    memset(dlinfo, 0, sizeof(dlinfo));
    wr32(dlinfo + 0, 0x02000800u);
    wr32(dlinfo + 4, 0x02380000u);
    wr32(dlinfo + 12, 0x027FFE00u); wr32(dlinfo + 16, 0x027FFE00u); wr32(dlinfo + 20, 0x160u);
    wr32(dlinfo + 28, 0x02000000u); wr32(dlinfo + 32, 0x02000000u); wr32(dlinfo + 36, 1008u);
    wr32(dlinfo + 44, 0x02380000u); wr32(dlinfo + 48, 0x02380000u); wr32(dlinfo + 52, 200u);
    build_pwm_header(pkt, 6, 0, 1, host_mac, ggid, tgid, 3 + 64);
    wr16(pkt + 40, 0x0002u);
    pkt[42] = 3; /* PARENT_DL_FILEINFO */
    memcpy(pkt + 43, dlinfo, 64);
    dlp_client_feed_packet(0, pkt, 43 + 64);

    dlp_status_t st;
    dlp_client_get_status(&st);
    assert(st.total_blocks == 4); /* seg0=1, seg1=2, seg2=1 */

    uint8_t seg0[0x160], seg1[1008], seg2[200];
    memset(seg0, 0, sizeof(seg0));
    memcpy(seg0 + 12, "AMCE", 4);
    for (size_t i = 0; i < sizeof(seg1); i++)
        seg1[i] = (uint8_t)(i ^ 0x5Au);
    memset(seg2, 0x33u, sizeof(seg2));

    /* Send block 2 (second half of seg1) BEFORE block 1 (first half of seg1) with 1-byte
     * NitroSDK MB_COMM_PARENT_HEADER_SIZE padding (0xEE) to verify clamping to bsize=504. */
    struct { uint16_t seq; const uint8_t *src; uint16_t sz; } blocks[4] = {
        {0, seg0, 0x160u},
        {2, seg1 + 504, 504u},
        {1, seg1, 504u},
        {3, seg2, 200u},
    };
    for (int i = 0; i < 4; i++) {
        uint16_t dlen = (uint16_t)(blocks[i].sz + 6u); /* 510 bytes for 504B blocks */
        build_pwm_header(pkt, 6, 0, 1, host_mac, ggid, tgid, (uint16_t)(2u + dlen));
        wr16(pkt + 40, 0x0002u);
        pkt[42] = 4; /* PARENT_DATA */
        wr16(pkt + 43, 1);
        wr16(pkt + 45, blocks[i].seq);
        memcpy(pkt + 47, blocks[i].src, blocks[i].sz);
        pkt[47 + blocks[i].sz] = 0xEEu; /* trailing pad byte */
        dlp_client_feed_packet(0, pkt, (size_t)(42 + dlen));
    }

    build_pwm_header(pkt, 6, 0, 1, host_mac, ggid, tgid, 3);
    wr16(pkt + 40, 0x0002u);
    pkt[42] = 5; /* PARENT_BOOTREQ */
    dlp_client_feed_packet(0, pkt, 43);

    /* Late PWM_MSG_DISCONNECT from host RESET must NOT clobber DLP_STATE_BOOT_READY */
    build_pwm_header(pkt, 5 /* DISCONNECT */, 0, 0, host_mac, ggid, tgid, 0);
    dlp_client_feed_packet(0, pkt, 40);

    const uint8_t *rom = NULL;
    size_t rom_sz = 0;
    uint8_t mb_param[DLP_MBPARAM_SIZE];
    assert(dlp_client_take_boot_image(&rom, &rom_sz, mb_param) == 1);
    assert(memcmp(rom + rd32(rom + 0x20), seg1, sizeof(seg1)) == 0);
    assert(memcmp(rom + rd32(rom + 0x30), seg2, sizeof(seg2)) == 0);
    dlp_client_reset();
    printf("PASS: test_mkds_510_byte_blocks_and_late_disconnect\n");
}

static void test_dlp_stream_compression_and_bulk_download(void) {
    /* 1. Bitstream LZSS compression/decompression edge cases */
    uint8_t src[DLP_BULK_RAW_MAX];
    uint8_t comp[DLP_BULK_RAW_MAX];
    uint8_t decomp[DLP_BULK_RAW_MAX];

    for (size_t i = 0; i < sizeof(src); i++)
        src[i] = (uint8_t)((i & 0x0fu) ^ ((i >> 6) & 0x03u));
    size_t clen = dlp_stream_compress(src, sizeof(src), comp, sizeof(comp));
    assert(clen > 0u && clen < sizeof(src));
    assert(dlp_stream_decompress(comp, clen, decomp, sizeof(src)) == sizeof(src));
    assert(memcmp(src, decomp, sizeof(src)) == 0);

    /* Truncated/corrupt stream must fail cleanly */
    assert(dlp_stream_decompress(comp, clen / 2u, decomp, sizeof(src)) == 0u);
    assert(dlp_stream_decompress(comp, clen, decomp, sizeof(src) + 1u) == 0u);

    /* 1-byte input */
    uint8_t one = 0x5Au;
    assert(dlp_stream_compress(&one, 1u, comp, sizeof(comp)) == 0u);

    /* Incompressible pseudo-random data returns 0 (caller sends raw) */
    uint32_t rng = 0x12345678u;
    for (size_t i = 0; i < sizeof(src); i++) {
        rng = rng * 1664525u + 1013904223u;
        src[i] = (uint8_t)(rng >> 24);
    }
    assert(dlp_stream_compress(src, sizeof(src), comp, sizeof(comp)) == 0u);

    /* 2. End-to-end DLP client bulk stream download */
    tx_count = 0;
    dlp_client_init(&mock_plat, NULL, 0, 0);
    dlp_client_start_scan();
    const uint8_t host_mac[6] = {0x00, 0x09, 0xbf, 0x44, 0x55, 0x66};
    const uint32_t ggid = 0x00000025u;
    const uint16_t tgid = 0x2233u;
    uint8_t pkt[40 + DLP_BULK_HDR_SIZE + DLP_BULK_RAW_MAX];

    uint8_t bss[192];
    memset(bss, 0, sizeof(bss));
    wr16(bss + 0x00, 96u);
    memcpy(bss + 0x04, host_mac, 6);
    wr16(bss + 0x36, 7u);
    bss[0x4A] = 16u;
    bss[0x4B] = 0x03u;
    wr16(bss + 0x4C, 510u);
    wr16(bss + 0x4E, 8u);
    wr32(bss + 0x50, ggid);
    bss[0x54] = (uint8_t)((1u << 2) | 2u); /* attr = volat */
    bss[0x5A] = 1u; /* now_players */
    build_pwm_header(pkt, 1, 0, 0, host_mac, ggid, tgid, sizeof(bss));
    memcpy(pkt + 40, bss, sizeof(bss));
    dlp_client_feed_packet(0, pkt, 40u + sizeof(bss));

    assert(dlp_client_join(0) == 1);
    build_pwm_header(pkt, 3, 0, 0, host_mac, ggid, tgid, 2u);
    wr16(pkt + 40, 1u);
    dlp_client_feed_packet(0, pkt, 42u);

    build_pwm_header(pkt, 6, 0, 1, host_mac, ggid, tgid, 3u);
    wr16(pkt + 40, 0x0002u);
    pkt[42] = 1u; /* PARENT_SENDSTART */
    dlp_client_feed_packet(0, pkt, 43u);

    uint8_t seg0[0x1000];
    uint8_t seg1[8192];
    uint8_t seg2[4096];
    memset(seg0, 0, sizeof(seg0));
    memcpy(seg0, "MARIOKARTDS", 11);
    memcpy(seg0 + 0x0C, "AMCE", 4);
    for (size_t i = 0; i < sizeof(seg1); i++)
        seg1[i] = (uint8_t)((i * 3u) ^ (i >> 5));
    for (size_t i = 0; i < sizeof(seg2); i++)
        seg2[i] = (uint8_t)(0x80u + (i & 0x3fu));

    uint8_t dlinfo[64];
    memset(dlinfo, 0, sizeof(dlinfo));
    wr32(dlinfo + 0, 0x02000800u);
    wr32(dlinfo + 4, 0x02380000u);
    wr32(dlinfo + 12 + 0x08, sizeof(seg0));
    wr32(dlinfo + 12 + 0x10 + 0x04, 0x02000000u);
    wr32(dlinfo + 12 + 0x10 + 0x08, sizeof(seg1));
    wr32(dlinfo + 12 + 0x20 + 0x04, 0x02380000u);
    wr32(dlinfo + 12 + 0x20 + 0x08, sizeof(seg2));
    build_pwm_header(pkt, 6, 0, 1, host_mac, ggid, tgid, 2u + 1u + 64u);
    wr16(pkt + 40, 0x0002u);
    pkt[42] = 3u; /* PARENT_DL_FILEINFO */
    memcpy(pkt + 43, dlinfo, sizeof(dlinfo));
    dlp_client_feed_packet(0, pkt, 43u + sizeof(dlinfo));

    uint32_t total = (uint32_t)(sizeof(seg0) + sizeof(seg1) + sizeof(seg2));
    uint8_t *full = (uint8_t *)malloc(total);
    assert(full != NULL);
    memcpy(full, seg0, sizeof(seg0));
    memcpy(full + sizeof(seg0), seg1, sizeof(seg1));
    memcpy(full + sizeof(seg0) + sizeof(seg1), seg2, sizeof(seg2));

    tx_count = 0;
    for (uint32_t off = 0; off < total; off += DLP_BULK_RAW_MAX) {
        uint16_t rlen = (total - off > DLP_BULK_RAW_MAX)
                            ? (uint16_t)DLP_BULK_RAW_MAX
                            : (uint16_t)(total - off);
        uint8_t bulk[DLP_BULK_HDR_SIZE + DLP_BULK_RAW_MAX];
        size_t c = dlp_stream_compress(full + off, rlen,
                                       bulk + DLP_BULK_HDR_SIZE, rlen);
        dlp_bulk_hdr_t bh;
        bh.kind = DLP_BULK_KIND_DLP_SEG;
        bh.flags = (off + rlen >= total) ? DLP_BULK_FLAG_END : 0u;
        bh.raw_len = rlen;
        bh.offset = off;
        bh.total_size = total;
        bh.fid = 1u;
        bh.reserved = 0u;
        size_t blen;
        if (c > 0u && c < rlen) {
            bh.flags |= DLP_BULK_FLAG_COMPRESSED;
            blen = c;
        } else {
            memcpy(bulk + DLP_BULK_HDR_SIZE, full + off, rlen);
            blen = rlen;
        }
        dlp_bulk_write_hdr(bulk, &bh);
        build_pwm_header(pkt, 9 /* PWM_MSG_BULK_STREAM */, 0, 0, host_mac,
                         ggid, tgid, (uint16_t)(DLP_BULK_HDR_SIZE + blen));
        memcpy(pkt + 40, bulk, DLP_BULK_HDR_SIZE + blen);
        dlp_client_feed_packet(0, pkt, 40u + DLP_BULK_HDR_SIZE + blen);
        if (off == 0u) {
            /* Duplicate chunk 0 must not double-count or trigger STOPREQ early */
            dlp_client_feed_packet(0, pkt, 40u + DLP_BULK_HDR_SIZE + blen);
            for (int i = 0; i < tx_count; i++)
                assert(!(tx_lens[i] >= 43u && tx_packets[i][4] == 6u && tx_packets[i][42] == 10u));
        }
    }
    free(full);

    int sent_stopreq = 0;
    for (int i = 0; i < tx_count; i++) {
        if (tx_lens[i] >= 43u && tx_packets[i][4] == 6u && tx_packets[i][42] == 10u)
            sent_stopreq = 1;
    }
    assert(sent_stopreq == 1);

    build_pwm_header(pkt, 6, 0, 1, host_mac, ggid, tgid, 3u);
    wr16(pkt + 40, 0x0002u);
    pkt[42] = 5u; /* PARENT_BOOTREQ */
    dlp_client_feed_packet(0, pkt, 43u);

    const uint8_t *rom = NULL;
    size_t rom_sz = 0;
    uint8_t mb_param[DLP_MBPARAM_SIZE];
    assert(dlp_client_take_boot_image(&rom, &rom_sz, mb_param) == 1);
    assert(memcmp(rom + rd32(rom + 0x20), seg1, sizeof(seg1)) == 0);
    assert(memcmp(rom + rd32(rom + 0x30), seg2, sizeof(seg2)) == 0);
    dlp_client_reset();
    printf("PASS: test_dlp_stream_compression_and_bulk_download\n");
}

int main(void) {
    test_beacon_reassembly_and_download();
    test_mkds_510_byte_blocks_and_late_disconnect();
    test_dlp_stream_compression_and_bulk_download();
    return 0;
}
