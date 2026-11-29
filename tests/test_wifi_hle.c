#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "core/nds_state.h"
#include "core_internals.h"
#include "memory/io_common.h"
#include "seedlessds/control.h"
#include "seedlessds/platform.h"

/* Minimal stubs for non-Wi-Fi symbols referenced by io_common.c */
uint32_t cart_slot2_backup_read_byte(const slot2_t *sub, uint32_t dir)
{
    (void)sub; (void)dir;
    return 0;
}

void cart_slot2_backup_write_byte(slot2_t *sub, uint32_t dir, uint32_t val)
{
    (void)sub; (void)dir; (void)val;
}

uint32_t cart_slot2_descriptor_next_field(slot2_sensor_t *sensor, uint32_t value)
{
    (void)sensor; (void)value;
    return 0;
}

void cart_slot2_gpio_set_bit1(slot2_gpio_t *gpio, uint32_t v)
{
    (void)gpio; (void)v;
}

uint32_t cart_slot2_queue_pop_2bit(slot2_sensor_t *sensor)
{
    (void)sensor;
    return 0;
}

void gpu2d_deferred_capture_queue_push(gpu2d_engine_t *engine, uint32_t a,
                                       uint32_t b, uint32_t c, uint32_t d)
{
    (void)engine; (void)a; (void)b; (void)c; (void)d;
}

/* Mock platform + virtual wireless medium */
#define MAX_MOCK_PKTS 64
#define MAX_PKT_BYTES 2048

typedef struct mock_pkt {
    nds_wireless_tx_kind_t kind;
    uint16_t aid;
    uint64_t timestamp;
    size_t length;
    uint8_t data[MAX_PKT_BYTES];
} mock_pkt_t;

typedef struct mock_net {
    mock_pkt_t tx_log[MAX_MOCK_PKTS];
    unsigned tx_count;

    mock_pkt_t host_rx_q[MAX_MOCK_PKTS];
    unsigned host_rx_head;
    unsigned host_rx_tail;

    mock_pkt_t reply_q[MAX_MOCK_PKTS];
    unsigned reply_head;
    unsigned reply_tail;

    int adaptive;
    int wire_fd; /* >= 0 in two-process fork tests */
} mock_net_t;

static mock_net_t g_net;
static nds_platform_t g_platform;

const nds_platform_t *nds_platform_default(void)
{
    return &g_platform;
}

static void mock_log(void *user, int level, const char *msg)
{
    (void)user; (void)level; (void)msg;
}

/* Wire framing for two-process socketpair tests */
typedef struct wire_hdr {
    uint32_t kind;
    uint32_t aid;
    uint32_t length;
    uint32_t reserved;
    uint64_t timestamp;
} wire_hdr_t;

static int write_all(int fd, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return -1;
        }
        p += (size_t)w;
        n -= (size_t)w;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return -1;
        }
        p += (size_t)r;
        n -= (size_t)r;
    }
    return 0;
}

static int wire_has_data(int fd, int timeout_ms)
{
    fd_set rfds;
    struct timeval tv;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select(fd + 1, &rfds, NULL, NULL, &tv) > 0;
}

static void wire_pump_into_queues(mock_net_t *m, int wait_ms)
{
    while (m->wire_fd >= 0 && wire_has_data(m->wire_fd, wait_ms)) {
        wire_hdr_t h;
        uint8_t payload[MAX_PKT_BYTES];
        if (read_all(m->wire_fd, &h, sizeof(h)) != 0)
            break;
        if (h.length > sizeof(payload))
            break;
        if (h.length > 0 && read_all(m->wire_fd, payload, h.length) != 0)
            break;
        if (h.kind == NDS_WIRELESS_TX_CLIENT_REPLY) {
            mock_pkt_t *p = &m->reply_q[m->reply_tail % MAX_MOCK_PKTS];
            p->kind = (nds_wireless_tx_kind_t)h.kind;
            p->aid = (uint16_t)h.aid;
            p->timestamp = h.timestamp;
            p->length = h.length;
            if (h.length) memcpy(p->data, payload, h.length);
            m->reply_tail++;
        } else {
            mock_pkt_t *p = &m->host_rx_q[m->host_rx_tail % MAX_MOCK_PKTS];
            p->kind = (nds_wireless_tx_kind_t)h.kind;
            p->aid = (uint16_t)h.aid;
            p->timestamp = h.timestamp;
            p->length = h.length;
            if (h.length) memcpy(p->data, payload, h.length);
            m->host_rx_tail++;
        }
        wait_ms = 0;
    }
}

static int mock_wireless_start(void *user) { (void)user; return 1; }
static void mock_wireless_stop(void *user) { (void)user; }
static int mock_adaptive_pacing(void *user) { (void)user; return g_net.adaptive; }

static int mock_wireless_send(void *user, nds_wireless_tx_kind_t kind,
                              const void *frame, size_t length,
                              uint64_t timestamp, uint16_t aid)
{
    (void)user;
    if (g_net.tx_count < MAX_MOCK_PKTS && length <= MAX_PKT_BYTES) {
        mock_pkt_t *p = &g_net.tx_log[g_net.tx_count++];
        p->kind = kind;
        p->aid = aid;
        p->timestamp = timestamp;
        p->length = length;
        if (frame && length) memcpy(p->data, frame, length);
    }
    if (g_net.wire_fd >= 0) {
        wire_hdr_t h = {
            (uint32_t)kind, (uint32_t)aid, (uint32_t)length, 0, timestamp
        };
        if (write_all(g_net.wire_fd, &h, sizeof(h)) != 0) return 0;
        if (length > 0 && write_all(g_net.wire_fd, frame, length) != 0) return 0;
    }
    return 1;
}

static int mock_wireless_receive(void *user, nds_wireless_rx_kind_t kind,
                                 void *frame, size_t capacity,
                                 uint64_t *timestamp)
{
    (void)user;
    if (g_net.wire_fd >= 0)
        wire_pump_into_queues(&g_net, 0);
    for (unsigned i = g_net.host_rx_head; i < g_net.host_rx_tail; i++) {
        mock_pkt_t *p = &g_net.host_rx_q[i % MAX_MOCK_PKTS];
        int is_cmd = (p->kind == NDS_WIRELESS_TX_HOST_COMMAND);
        if ((kind == NDS_WIRELESS_RX_HOST_COMMAND) != is_cmd)
            continue;
        if (p->length > capacity)
            return 0;
        memcpy(frame, p->data, p->length);
        if (timestamp) *timestamp = p->timestamp;
        /* Shift head if front, else swap-remove */
        for (unsigned j = i; j > g_net.host_rx_head; j--)
            g_net.host_rx_q[j % MAX_MOCK_PKTS] = g_net.host_rx_q[(j - 1) % MAX_MOCK_PKTS];
        g_net.host_rx_head++;
        return (int)p->length;
    }
    return 0;
}

static int mock_wireless_receive_host_packet(void *user, void *frame, size_t capacity,
                                             uint64_t *timestamp,
                                             nds_wireless_rx_kind_t *kind, int wait)
{
    (void)user;
    if (g_net.wire_fd >= 0) {
        if (g_net.host_rx_head == g_net.host_rx_tail)
            wire_pump_into_queues(&g_net, wait ? 200 : 0);
        else
            wire_pump_into_queues(&g_net, 0);
    }
    if (g_net.host_rx_head == g_net.host_rx_tail)
        return 0;
    mock_pkt_t *p = &g_net.host_rx_q[g_net.host_rx_head % MAX_MOCK_PKTS];
    if (p->length > capacity)
        return 0;
    g_net.host_rx_head++;
    memcpy(frame, p->data, p->length);
    if (timestamp) *timestamp = p->timestamp;
    if (kind)
        *kind = (p->kind == NDS_WIRELESS_TX_HOST_COMMAND) ?
            NDS_WIRELESS_RX_HOST_COMMAND : NDS_WIRELESS_RX_FRAME;
    return (int)p->length;
}

static uint16_t mock_wireless_collect_replies(void *user, void *frame,
                                              size_t capacity, uint64_t timestamp,
                                              uint16_t aid_mask, int wait,
                                              uint16_t *unavailable)
{
    (void)user;
    uint16_t got = 0;
    uint16_t unavail = 0;
    uint8_t *slots = (uint8_t *)frame;
    if (!aid_mask) {
        if (unavailable) *unavailable = 0;
        return 0;
    }
    for (int attempt = 0; attempt < (wait ? 50 : 1); attempt++) {
        if (g_net.wire_fd >= 0)
            wire_pump_into_queues(&g_net, (attempt == 0 && !wait) ? 0 : 10);
        unsigned remaining_write = g_net.reply_head;
        for (unsigned i = g_net.reply_head; i < g_net.reply_tail; i++) {
            mock_pkt_t *p = &g_net.reply_q[i % MAX_MOCK_PKTS];
            if (p->timestamp == timestamp && p->aid >= 1 && p->aid < 16 &&
                (aid_mask & (1u << p->aid))) {
                if (p->length == 0) {
                    unavail |= (uint16_t)(1u << p->aid);
                } else if ((size_t)(p->aid - 1u) * 8192u + p->length <= capacity) {
                    memcpy(slots + (size_t)(p->aid - 1u) * 8192u, p->data, p->length);
                    got |= (uint16_t)(1u << p->aid);
                }
            } else {
                if (remaining_write != i)
                    g_net.reply_q[remaining_write % MAX_MOCK_PKTS] = *p;
                remaining_write++;
            }
        }
        g_net.reply_tail = remaining_write;
        if (((got | unavail) & aid_mask) == aid_mask || g_net.wire_fd < 0)
            break;
    }
    if (unavailable) *unavailable = unavail;
    return got;
}

static void init_mock_platform(int wire_fd, int adaptive)
{
    memset(&g_net, 0, sizeof(g_net));
    g_net.wire_fd = wire_fd;
    g_net.adaptive = adaptive;
    memset(&g_platform, 0, sizeof(g_platform));
    g_platform.log = mock_log;
    g_platform.network.wireless_start = mock_wireless_start;
    g_platform.network.wireless_stop = mock_wireless_stop;
    g_platform.network.wireless_send = mock_wireless_send;
    g_platform.network.wireless_receive = mock_wireless_receive;
    g_platform.network.wireless_receive_host_packet = mock_wireless_receive_host_packet;
    g_platform.network.wireless_collect_replies = mock_wireless_collect_replies;
    g_platform.network.wireless_adaptive_pacing = mock_adaptive_pacing;
}

/* Helpers to set up a bus_t + nds_t instance */
static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)(v >> 8);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static nds_t g_nds;
static bus_t g_bus;
static pagetable_t g_arm7_pt;
static arm_t g_arm7_cpu;

static void init_ds(nds_t *nds, bus_t *bus, const uint8_t mac[6], const uint8_t bssid[6])
{
    memset(nds, 0, sizeof(*nds));
    memset(bus, 0, sizeof(*bus));
    memset(&g_arm7_pt, 0, sizeof(g_arm7_pt));
    memset(&g_arm7_cpu, 0, sizeof(g_arm7_cpu));
    g_arm7_pt.cpu = &g_arm7_cpu;
    bus->arm7_pagetable = &g_arm7_pt;
    bus->io_mirror[1].irq.ime = 1;
    bus->io_mirror[1].irq.ie = 1u << 24;
    bus->machine = nds;
    /* Populate minimal firmware header: console_type=0x20 (DS Lite), MAC */
    bus->firmware_image[0x1d] = 0x20;
    memcpy(bus->firmware_image + 0x36, mac, 6);
    wifi_hle_set_experiments(0u);
    wifi_hle_reset(bus);

    /* Power on Wi-Fi and configure RX ring 0x4c00..0x5f60 */
    wifi_mmio_write16(bus, 0x004, 0x0001); /* W_ModeReset */
    wifi_mmio_write16(bus, 0x036, 0x0000); /* W_PowerUS on */
    wifi_mmio_write16(bus, 0x038, 0x0003); /* W_PowerTX */
    wifi_mmio_write16(bus, 0x006, 0x0002); /* W_ModeWEP mode 2 (no auto-sleep) */
    wifi_mmio_write16(bus, 0x018, rd16(mac + 0));
    wifi_mmio_write16(bus, 0x01a, rd16(mac + 2));
    wifi_mmio_write16(bus, 0x01c, rd16(mac + 4));
    wifi_mmio_write16(bus, 0x020, rd16(bssid + 0));
    wifi_mmio_write16(bus, 0x022, rd16(bssid + 2));
    wifi_mmio_write16(bus, 0x024, rd16(bssid + 4));
    wifi_mmio_write16(bus, 0x050, 0x4c00); /* W_RXBufBegin */
    wifi_mmio_write16(bus, 0x052, 0x5f60); /* W_RXBufEnd */
    wifi_mmio_write16(bus, 0x056, 0x0600); /* W_RXBufWriteAddr = 0x0c00 >> 1 */
    wifi_mmio_write16(bus, 0x05a, 0x0600); /* W_RXBufReadCursor */
    wifi_mmio_write16(bus, 0x030, 0x8001); /* W_RXCnt: enable + latch cursor */
    wifi_mmio_write16(bus, 0x0d0, 0x0781); /* W_RXFilter: accept beacons, mgmt, MP ACK/CMD/REPLY */
    wifi_mmio_write16(bus, 0x0e0, 0x0000); /* W_RXFilter2: accept all From/To DS */
    wifi_mmio_write16(bus, 0x0e8, 0x0001); /* W_USCountCnt enable */
    wifi_mmio_write16(bus, 0x012, 0xffff); /* W_IE enable all */
    wifi_mmio_write16(bus, 0x010, 0xffff); /* W_IF clear */
}

static void advance_us(nds_t *nds, bus_t *bus, uint64_t us)
{
    /* 67.027964 MHz scheduler cycles */
    nds->sched.cycles += (us * UINT64_C(67027964) + 500000u) / 1000000u;
    wifi_hle_tick(bus);
}

static void push_mock_host_pkt(nds_wireless_tx_kind_t kind, const uint8_t *pkt,
                               size_t len, uint64_t ts)
{
    mock_pkt_t *p = &g_net.host_rx_q[g_net.host_rx_tail++ % MAX_MOCK_PKTS];
    p->kind = kind;
    p->aid = 0;
    p->timestamp = ts;
    p->length = len;
    memcpy(p->data, pkt, len);
}

static void push_mock_reply(uint16_t aid, const uint8_t *pkt, size_t len, uint64_t ts)
{
    mock_pkt_t *p = &g_net.reply_q[g_net.reply_tail++ % MAX_MOCK_PKTS];
    p->kind = NDS_WIRELESS_TX_CLIENT_REPLY;
    p->aid = aid;
    p->timestamp = ts;
    p->length = len;
    if (pkt && len) memcpy(p->data, pkt, len);
}

static size_t build_assoc_resp(uint8_t *out, const uint8_t dst[6],
                               const uint8_t bssid[6], uint16_t aid)
{
    memset(out, 0, 12 + 30);
    out[8] = 0x14;
    out[9] = 1;
    wr16(out + 10, 30);
    wr16(out + 12, 0x0010); /* Assoc Resp */
    memcpy(out + 12 + 4, dst, 6);
    memcpy(out + 12 + 10, bssid, 6);
    memcpy(out + 12 + 16, bssid, 6);
    wr16(out + 12 + 24 + 2, 0); /* status = success */
    wr16(out + 12 + 24 + 4, (uint16_t)(0xc000u | aid));
    return 12 + 30;
}

static size_t build_mp_cmd(uint8_t *out, const uint8_t bssid[6],
                           uint16_t client_time, uint16_t aid_mask,
                           uint16_t frame_len, uint8_t fill_byte)
{
    static const uint8_t mp_cmd_mac[6] = { 0x03, 0x09, 0xbf, 0x00, 0x00, 0x00 };
    assert(frame_len >= 34 && 12u + frame_len <= MAX_PKT_BYTES);
    memset(out, 0, 12u + frame_len);
    out[8] = 0x14;
    out[9] = 1;
    wr16(out + 10, frame_len);
    wr16(out + 12, 0x0228); /* Data + CF-Poll (MP CMD), FromDS=1 */
    memcpy(out + 12 + 4, mp_cmd_mac, 6);
    memcpy(out + 12 + 10, bssid, 6);
    memcpy(out + 12 + 16, bssid, 6);
    wr16(out + 12 + 24, client_time);
    wr16(out + 12 + 26, aid_mask);
    if (frame_len > 28)
        memset(out + 12 + 28, fill_byte, frame_len - 28u);
    return 12u + frame_len;
}

static size_t build_mp_ack(uint8_t *out, const uint8_t bssid[6],
                           uint16_t failed_aids, uint32_t runahead_us)
{
    static const uint8_t mp_ack_mac[6] = { 0x03, 0x09, 0xbf, 0x00, 0x00, 0x03 };
    memset(out, 0, 12 + 32);
    memcpy(out, &runahead_us, sizeof(runahead_us));
    out[8] = 0x14;
    out[9] = 1;
    wr16(out + 10, 32);
    wr16(out + 12, 0x0218); /* Data + CF-Ack (MP ACK) */
    memcpy(out + 12 + 4, mp_ack_mac, 6);
    memcpy(out + 12 + 10, bssid, 6);
    memcpy(out + 12 + 16, bssid, 6);
    wr16(out + 12 + 24, 100);
    wr16(out + 12 + 26, failed_aids);
    return 12 + 32;
}

static void arm_client_reply_slot(bus_t *bus, uint16_t ram_offset,
                                  const uint8_t client_mac[6],
                                  const uint8_t bssid[6],
                                  uint16_t frame_len, uint8_t fill_byte)
{
    static const uint8_t mp_reply_mac[6] = { 0x03, 0x09, 0xbf, 0x00, 0x00, 0x10 };
    uint8_t *p = bus->arm7_io_scratch + ram_offset;
    memset(p, 0, 12u + frame_len);
    p[8] = 0x14;
    wr16(p + 10, frame_len);
    wr16(p + 12, 0x0118); /* Data + CF-Ack (MP Reply), ToDS=1 */
    memcpy(p + 12 + 4, bssid, 6);
    memcpy(p + 12 + 10, client_mac, 6);
    memcpy(p + 12 + 16, mp_reply_mac, 6);
    if (frame_len > 24)
        memset(p + 12 + 24, fill_byte, frame_len - 24u);
    wifi_mmio_write16(bus, 0x094, (uint16_t)(0x8000u | (ram_offset >> 1)));
}

static void host_fire_mp_cmd(bus_t *bus, uint16_t ram_offset,
                             const uint8_t host_mac[6],
                             uint16_t client_time, uint16_t aid_mask,
                             uint16_t frame_len, uint8_t fill_byte)
{
    uint8_t pkt[MAX_PKT_BYTES];
    size_t n = build_mp_cmd(pkt, host_mac, client_time, aid_mask, frame_len, fill_byte);
    memcpy(bus->arm7_io_scratch + ram_offset, pkt, n);
    wifi_mmio_write16(bus, 0x0ee, 0x0001); /* W_CmdCountCnt enable */
    wifi_mmio_write16(bus, 0x118, 800);    /* W_CmdCount = 8000 us */
    wifi_mmio_write16(bus, 0x0ae, 0x0002); /* W_TXReqSet bit 1 (CMD) */
    wifi_mmio_write16(bus, 0x090, (uint16_t)(0x8000u | (ram_offset >> 1)));
}

/* =========================================================================
 * Test 1: Hardware register offsets, WEP FCS, W_TXSlotCmd guard, RX FIFO
 * ========================================================================= */
static void test_hw_registers_and_filters(void)
{
    static const uint8_t mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    static const uint8_t bssid[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    nds_t *nds = &g_nds;
    bus_t *bus = &g_bus;

    init_mock_platform(-1, 0);
    init_ds(nds, bus, mac, bssid);

    /* W_TXSlotCmd (0x090) must ignore bit 15 when W_CmdCount == 0 */
    wifi_mmio_write16(bus, 0x118, 0);
    wifi_mmio_write16(bus, 0x090, 0x8100);
    assert((io_read_port16((const uint8_t *)bus, 0x090) & 0x8000u) == 0);
    /* When W_CmdCount > 0, bit 15 latches */
    wifi_mmio_write16(bus, 0x118, 200);
    wifi_mmio_write16(bus, 0x090, 0x8100);
    assert((io_read_port16((const uint8_t *)bus, 0x090) & 0x8000u) != 0);
    /* Reset it via W_TXSlotReset bit 1 */
    wifi_mmio_write16(bus, 0x0b4, 0x0002);
    assert((io_read_port16((const uint8_t *)bus, 0x090) & 0x8000u) == 0);

    /* W_TXSlotReply1 -> W_TXSlotReply2 promotion via W_RXCnt bit 7 */
    wifi_mmio_write16(bus, 0x094, 0x8220);
    wifi_mmio_write16(bus, 0x030, 0x8080);
    assert(io_read_port16((const uint8_t *)bus, 0x098) == 0x8220);
    assert(io_read_port16((const uint8_t *)bus, 0x094) == 0x0000);
    /* W_TXSlotReset bit 6 clears bit 15 of W_TXSlotReply2 */
    wifi_mmio_write16(bus, 0x0b4, 0x0040);
    assert((io_read_port16((const uint8_t *)bus, 0x098) & 0x8000u) == 0);

    /* W_TXReqRead (0x0b0) is read-only to direct writes, set via 0x0ae, cleared via 0x0ac */
    wifi_mmio_write16(bus, 0x0ae, 0x0005);
    wifi_mmio_write16(bus, 0x0b0, 0x0000);
    assert((io_read_port16((const uint8_t *)bus, 0x0b0) & 0x0005u) == 0x0005u);
    wifi_mmio_write16(bus, 0x0ac, 0x0005);
    assert((io_read_port16((const uint8_t *)bus, 0x0b0) & 0x0005u) == 0);

    /* W_ContentFree (0x10c) counts down with elapsed_us */
    wifi_mmio_write16(bus, 0x10c, 500);
    advance_us(nds, bus, 200);
    assert(io_read_port16((const uint8_t *)bus, 0x10c) == 300);

    /* W_USCompare0 (0x0f0) masks low 10 bits and sets block_beacon_irq14 on bit 0 */
    wifi_mmio_write16(bus, 0x0f0, 0xfc01);
    assert(io_read_port16((const uint8_t *)bus, 0x0f0) == 0xfc00);

    /* W_WEPCnt (0x032) bit 15 enables WEP FCS (0x22334466) on TX */
    wifi_mmio_write16(bus, 0x032, 0x8000);
    uint8_t *txbuf = bus->arm7_io_scratch + 0x0100;
    memset(txbuf, 0, 12 + 32);
    txbuf[8] = 0x14;
    wr16(txbuf + 10, 32);
    wr16(txbuf + 12, 0x4108); /* Data + WEP bit 14 */
    memcpy(txbuf + 12 + 4, bssid, 6);
    memcpy(txbuf + 12 + 10, mac, 6);
    memcpy(txbuf + 12 + 16, bssid, 6);
    wifi_mmio_write16(bus, 0x0ae, 0x0001);
    wifi_mmio_write16(bus, 0x0a0, 0x8080); /* offset = 0x0100 */
    assert(g_net.tx_count == 1);
    uint32_t fcs_off = (0x0100u + 12u + 32u - 7u) & ~1u;
    assert(rd16(bus->arm7_io_scratch + fcs_off) == 0x4466u);
    assert(rd16(bus->arm7_io_scratch + fcs_off + 2u) == 0x2233u);

    /* W_RXBufDataRead (0x060) reads RAM, advances W_RXBufReadAddr, raises IRQ9 at count==0 */
    wr16(bus->arm7_io_scratch + 0x0c00, 0x1234);
    wr16(bus->arm7_io_scratch + 0x0c02, 0x5678);
    wifi_mmio_write16(bus, 0x058, 0x0c00);
    wifi_mmio_write16(bus, 0x05c, 2);
    wifi_mmio_write16(bus, 0x010, 0xffff);
    assert(io_read_port16((const uint8_t *)bus, 0x060) == 0x1234);
    assert((io_read_port16((const uint8_t *)bus, 0x010) & (1u << 9)) == 0);
    assert(io_read_port16((const uint8_t *)bus, 0x060) == 0x5678);
    assert((io_read_port16((const uint8_t *)bus, 0x010) & (1u << 9)) != 0);

    printf("PASS: test_hw_registers_and_filters\n");
}

/* =========================================================================
 * Test 2: wifi_hle_mp_busy() must be 0 when no host packet is buffered
 * (Regression #1 from ab8472d -> caused 70-88ms pacing spikes in 3on3)
 * ========================================================================= */
static void test_mp_busy_pacing_invariant(void)
{
    static const uint8_t cli_mac[6] = { 0x02, 0x22, 0x22, 0x22, 0x22, 0x22 };
    static const uint8_t host_mac[6] = { 0x02, 0x11, 0x11, 0x11, 0x11, 0x11 };
    nds_t *nds = &g_nds;
    bus_t *bus = &g_bus;
    uint8_t pkt[MAX_PKT_BYTES];

    init_mock_platform(-1, 1);
    init_ds(nds, bus, cli_mac, host_mac);

    /* Deliver Assoc Resp (AID=1) to enter MP client mode */
    size_t n = build_assoc_resp(pkt, cli_mac, host_mac, 1);
    push_mock_host_pkt(NDS_WIRELESS_TX_FRAME, pkt, n, 10000);
    advance_us(nds, bus, 1000);
    /* Guest configures W_AIDLow = 1 */
    wifi_mmio_write16(bus, 0x028, 1);

    /* No buffered host packet -> wifi_hle_mp_busy() MUST be 0 so pacer.c sleeps */
    if (wifi_hle_mp_busy() != 0) {
        fprintf(stderr, "FAIL: wifi_hle_mp_busy() returned %d with no buffered host packet\n",
                wifi_hle_mp_busy());
        exit(1);
    }
    printf("PASS: test_mp_busy_pacing_invariant\n");
}

/* =========================================================================
 * Test 3: Host MP_ACK must carry the MP_CMD's timestamp, not `now`
 * (Regression #2 from ab8472d -> caused client to defer ACKs & drift clock)
 * ========================================================================= */
static void test_host_ack_timestamp_matches_cmd(void)
{
    static const uint8_t host_mac[6] = { 0x02, 0x11, 0x11, 0x11, 0x11, 0x11 };
    static const uint8_t cli_mac[6] = { 0x02, 0x22, 0x22, 0x22, 0x22, 0x22 };
    nds_t *nds = &g_nds;
    bus_t *bus = &g_bus;

    init_mock_platform(-1, 1);
    init_ds(nds, bus, host_mac, host_mac);
    wifi_hle_set_experiments(1u << 2); /* adaptive_4ms */

    advance_us(nds, bus, 20000);
    host_fire_mp_cmd(bus, 0x0100, host_mac, 400, 0x0002, 34, 0xaa);
    assert(g_net.tx_count == 1);
    uint64_t cmd_ts = g_net.tx_log[0].timestamp;

    /* Advance 2000us (well past airtime) and deliver client reply */
    uint8_t reply[64] = {0};
    reply[8] = 0x14;
    reply[9] = 1;
    wr16(reply + 10, 28);
    wr16(reply + 12, 0x0118);
    memcpy(reply + 12 + 4, host_mac, 6);
    memcpy(reply + 12 + 10, cli_mac, 6);
    memcpy(reply + 12 + 16, "\x03\x09\xbf\x00\x00\x10", 6);
    push_mock_reply(1, reply, 12 + 28, cmd_ts);

    advance_us(nds, bus, 2000);
    assert(g_net.tx_count == 2);
    uint64_t ack_ts = g_net.tx_log[1].timestamp;
    if (ack_ts != cmd_ts) {
        fprintf(stderr, "FAIL: Host MP_ACK timestamp=%llu != MP_CMD timestamp=%llu (delta=%lld)\n",
                (unsigned long long)ack_ts, (unsigned long long)cmd_ts,
                (long long)(ack_ts - cmd_ts));
        exit(1);
    }
    printf("PASS: test_host_ack_timestamp_matches_cmd\n");
}

/* =========================================================================
 * Test 4: Client reply IRQ (IRQ7/IRQ1) must flush BEFORE MP_ACK delivery
 * (Regression #3 from ab8472d -> missing wifi_flush_client_reply_irq)
 * ========================================================================= */
static void test_client_reply_irq_flushed_before_ack(void)
{
    static const uint8_t cli_mac[6] = { 0x02, 0x22, 0x22, 0x22, 0x22, 0x22 };
    static const uint8_t host_mac[6] = { 0x02, 0x11, 0x11, 0x11, 0x11, 0x11 };
    nds_t *nds = &g_nds;
    bus_t *bus = &g_bus;
    uint8_t pkt[MAX_PKT_BYTES];

    init_mock_platform(-1, 1);
    init_ds(nds, bus, cli_mac, host_mac);
    wifi_mmio_write16(bus, 0x008, 0x1000); /* W_TXStatCnt: enable MP reply IRQ1 */

    /* Associate */
    size_t n = build_assoc_resp(pkt, cli_mac, host_mac, 1);
    push_mock_host_pkt(NDS_WIRELESS_TX_FRAME, pkt, n, 10000);
    advance_us(nds, bus, 1000);
    wifi_mmio_write16(bus, 0x028, 1);

    /* Arm reply slot */
    arm_client_reply_slot(bus, 0x0200, cli_mac, host_mac, 34, 0x55);

    /* Deliver MP_CMD at ts=20000 */
    n = build_mp_cmd(pkt, host_mac, 400, 0x0002, 34, 0x11);
    push_mock_host_pkt(NDS_WIRELESS_TX_HOST_COMMAND, pkt, n, 20000);
    advance_us(nds, bus, 10000);
    assert(g_net.tx_count == 1); /* reply transmitted */

    /* Clear W_IF, then make MP_ACK arrive immediately when next_sync is reached
     * WITHOUT waiting for client_reply_irq_at separately: verify IRQ1 + W_TXStat=0x0401
     * is raised when ACK is delivered. */
    wifi_mmio_write16(bus, 0x010, 0xffff);
    n = build_mp_ack(pkt, host_mac, 0, 16000);
    push_mock_host_pkt(NDS_WIRELESS_TX_FRAME, pkt, n, 20000);

    /* Advance past command airtime (~658us) to deliver ACK */
    advance_us(nds, bus, 1000);
    uint16_t wif = io_read_port16((const uint8_t *)bus, 0x010);
    uint16_t txstat = io_read_port16((const uint8_t *)bus, 0x0b8);
    if (!(wif & (1u << 1)) || txstat != 0x0401u) {
        fprintf(stderr, "FAIL: Client reply IRQ1/W_TXStat not flushed before ACK (W_IF=%04x W_TXStat=%04x)\n",
                wif, txstat);
        exit(1);
    }
    printf("PASS: test_client_reply_irq_flushed_before_ack\n");
}

/* =========================================================================
 * Test 5: 4ms reply-arm wait (NSMB cmd_len=290) + zero stall on MKDS aid=0
 * ========================================================================= */
static void test_client_4ms_reply_wait_nsmb_and_mkds_aid_toggle(void)
{
    static const uint8_t cli_mac[6] = { 0x02, 0x22, 0x22, 0x22, 0x22, 0x22 };
    static const uint8_t host_mac[6] = { 0x02, 0x11, 0x11, 0x11, 0x11, 0x11 };
    nds_t *nds = &g_nds;
    bus_t *bus = &g_bus;
    uint8_t pkt[MAX_PKT_BYTES];

    init_mock_platform(-1, 1);
    init_ds(nds, bus, cli_mac, host_mac);

    /* Associate */
    size_t n = build_assoc_resp(pkt, cli_mac, host_mac, 1);
    push_mock_host_pkt(NDS_WIRELESS_TX_FRAME, pkt, n, 10000);
    advance_us(nds, bus, 1000);
    wifi_mmio_write16(bus, 0x028, 1);

    /* First exchange arms slot so client_used_slot becomes 1 */
    arm_client_reply_slot(bus, 0x0200, cli_mac, host_mac, 34, 0x33);
    n = build_mp_cmd(pkt, host_mac, 1500, 0x0002, 34, 0x11);
    push_mock_host_pkt(NDS_WIRELESS_TX_HOST_COMMAND, pkt, n, 20000);
    advance_us(nds, bus, 10000);
    assert(g_net.tx_count == 1 && g_net.tx_log[0].length == 12 + 34);
    n = build_mp_ack(pkt, host_mac, 0, 1000);
    push_mock_host_pkt(NDS_WIRELESS_TX_FRAME, pkt, n, 20000);
    advance_us(nds, bus, 2000);

    /* NSMB transition: host sends cmd_len=290 after non-60Hz 4.2ms delta!
     * Client has NOT armed W_TXSlotReply1 yet; arms it 2500us later. */
    n = build_mp_cmd(pkt, host_mac, 1500, 0x0002, 290, 0x77);
    push_mock_host_pkt(NDS_WIRELESS_TX_HOST_COMMAND, pkt, n, 24200);
    /* Advance to 24200 + 2000us (slot still unarmed): MUST still be waiting! */
    advance_us(nds, bus, 2200);
    advance_us(nds, bus, 2000);
    if (g_net.tx_count != 1) {
        fprintf(stderr, "FAIL: Client sent empty reply after only 2000us wait (tx_count=%u, len=%zu)\n",
                g_net.tx_count, g_net.tx_count > 1 ? g_net.tx_log[1].length : 0);
        exit(1);
    }
    /* Guest now arms 290-byte reply slot at +2500us */
    arm_client_reply_slot(bus, 0x0400, cli_mac, host_mac, 290, 0x99);
    advance_us(nds, bus, 500);
    if (g_net.tx_count != 2 || g_net.tx_log[1].length != 12 + 290) {
        fprintf(stderr, "FAIL: Client did not transmit armed 290B reply (tx_count=%u, len=%zu)\n",
                g_net.tx_count, g_net.tx_count > 1 ? g_net.tx_log[1].length : 0);
        exit(1);
    }
    /* Finish ACK */
    n = build_mp_ack(pkt, host_mac, 0, 1000);
    push_mock_host_pkt(NDS_WIRELESS_TX_FRAME, pkt, n, 24200);
    advance_us(nds, bus, 3500);

    /* MKDS case: guest clears W_AIDLow = 0 to intentionally decline poll.
     * Client MUST NOT stall 4ms — must send 0-byte unavailable immediately! */
    wifi_mmio_write16(bus, 0x028, 0);
    n = build_mp_cmd(pkt, host_mac, 400, 0x0002, 34, 0x22);
    push_mock_host_pkt(NDS_WIRELESS_TX_HOST_COMMAND, pkt, n, 35000);
    advance_us(nds, bus, 6000);
    if (g_net.tx_count != 3 || g_net.tx_log[2].length != 0 || g_net.tx_log[2].aid != 1) {
        fprintf(stderr, "FAIL: MKDS W_AIDLow=0 did not immediately send unavailable (tx_count=%u, len=%zu, aid=%u)\n",
                g_net.tx_count,
                g_net.tx_count > 2 ? g_net.tx_log[2].length : 999,
                g_net.tx_count > 2 ? g_net.tx_log[2].aid : 0);
        exit(1);
    }
    printf("PASS: test_client_4ms_reply_wait_nsmb_and_mkds_aid_toggle\n");
}

/* =========================================================================
 * Test 6: Never deliver host MP_CMD early before host timestamp
 * ========================================================================= */
static void test_no_early_cmd_delivery_before_host_timestamp(void)
{
    static const uint8_t cli_mac[6] = { 0x02, 0x22, 0x22, 0x22, 0x22, 0x22 };
    static const uint8_t host_mac[6] = { 0x02, 0x11, 0x11, 0x11, 0x11, 0x11 };
    nds_t *nds = &g_nds;
    bus_t *bus = &g_bus;
    uint8_t pkt[MAX_PKT_BYTES];

    init_mock_platform(-1, 1);
    init_ds(nds, bus, cli_mac, host_mac);
    wifi_hle_set_experiments(1u << 2); /* adaptive_4ms */

    size_t n = build_assoc_resp(pkt, cli_mac, host_mac, 1);
    push_mock_host_pkt(NDS_WIRELESS_TX_FRAME, pkt, n, 10000);
    advance_us(nds, bus, 1000);
    wifi_mmio_write16(bus, 0x028, 1);
    arm_client_reply_slot(bus, 0x0200, cli_mac, host_mac, 34, 0x44);

    /* Host CMD is stamped 1500us in the future (11500 vs client ~10000) */
    n = build_mp_cmd(pkt, host_mac, 400, 0x0002, 34, 0x11);
    push_mock_host_pkt(NDS_WIRELESS_TX_HOST_COMMAND, pkt, n, 11500);
    advance_us(nds, bus, 500); /* client now ~10500 < 11500 */
    if (g_net.tx_count != 0) {
        fprintf(stderr, "FAIL: Client delivered MP_CMD early before host timestamp (tx_count=%u)\n",
                g_net.tx_count);
        exit(1);
    }
    advance_us(nds, bus, 1100); /* client now ~11600 >= 11500 */
    assert(g_net.tx_count == 1 && g_net.tx_log[0].length == 12 + 34);
    printf("PASS: test_no_early_cmd_delivery_before_host_timestamp\n");
}

/* =========================================================================
 * Test 7: Full two-process Host <-> Client integration (3on3, MKDS, NSMB)
 * ========================================================================= */
static void test_two_process_host_client_scenarios(void)
{
    static const uint8_t host_mac[6] = { 0x02, 0xaa, 0x00, 0x00, 0x00, 0x01 };
    static const uint8_t cli_mac[6] = { 0x02, 0xbb, 0x00, 0x00, 0x00, 0x02 };
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        /* Child = Client DS */
        close(sv[0]);
        nds_t *nds = &g_nds;
        bus_t *bus = &g_bus;
        init_mock_platform(sv[1], 1);
        init_ds(nds, bus, cli_mac, host_mac);

        /* 1. Wait for Assoc Resp */
        for (int i = 0; i < 50 && g_net.host_rx_tail == 0; i++)
            wire_pump_into_queues(&g_net, 20);
        advance_us(nds, bus, 1000);
        wifi_mmio_write16(bus, 0x028, 1);

        /* 2. Scenario A (3on3): 20 steady 60Hz frames */
        for (int f = 0; f < 20; f++) {
            uint16_t len = (f % 5 == 0) ? 138 : 34;
            arm_client_reply_slot(bus, 0x0200, cli_mac, host_mac, len, (uint8_t)(0x40 + f));
            /* Advance in 1ms steps through frame until reply sent and ACK delivered */
            unsigned tx_before = g_net.tx_count;
            for (int step = 0; step < 30; step++) {
                advance_us(nds, bus, 1000);
                if (g_net.tx_count > tx_before) {
                    /* Advance to receive ACK */
                    advance_us(nds, bus, 2000);
                    break;
                }
            }
            assert(g_net.tx_count == tx_before + 1);
            assert(g_net.tx_log[tx_before].length == 12u + len);
        }

        /* 3. Scenario B (MKDS): 9 polls where 2 of 3 set W_AIDLow=0 */
        for (int p = 0; p < 9; p++) {
            int want_reply = (p % 3 == 0);
            wifi_mmio_write16(bus, 0x028, want_reply ? 1 : 0);
            if (want_reply)
                arm_client_reply_slot(bus, 0x0200, cli_mac, host_mac, 34, (uint8_t)(0x80 + p));
            unsigned tx_before = g_net.tx_count;
            for (int step = 0; step < 25; step++) {
                advance_us(nds, bus, 1000);
                if (g_net.tx_count > tx_before) {
                    advance_us(nds, bus, 1500);
                    break;
                }
            }
            assert(g_net.tx_count == tx_before + 1);
            if (want_reply)
                assert(g_net.tx_log[tx_before].length == 12u + 34u);
            else
                assert(g_net.tx_log[tx_before].length == 0);
        }

        /* 4. Scenario C (NSMB): cmd_len=290 with 2ms delayed reply arming */
        wifi_mmio_write16(bus, 0x028, 1);
        for (int f = 0; f < 5; f++) {
            unsigned tx_before = g_net.tx_count;
            /* Let CMD arrive while slot is unarmed, wait 2ms, then arm 290B slot */
            for (int step = 0; step < 20; step++) {
                advance_us(nds, bus, 1000);
                if (wifi_hle_mp_busy()) {
                    advance_us(nds, bus, 2000);
                    arm_client_reply_slot(bus, 0x0400, cli_mac, host_mac, 290, (uint8_t)(0xc0 + f));
                    advance_us(nds, bus, 1000);
                    advance_us(nds, bus, 3000);
                    break;
                }
            }
            assert(g_net.tx_count == tx_before + 1);
            assert(g_net.tx_log[tx_before].length == 12u + 290u);
        }

        close(sv[1]);
        _exit(0);
    }

    /* Parent = Host DS */
    close(sv[1]);
    nds_t *nds = &g_nds;
    bus_t *bus = &g_bus;
    init_mock_platform(sv[0], 1);
    init_ds(nds, bus, host_mac, host_mac);

    /* 1. Send Assoc Resp to client */
    uint8_t assoc[64];
    size_t assoc_len = build_assoc_resp(assoc, cli_mac, host_mac, 1);
    mock_wireless_send(NULL, NDS_WIRELESS_TX_FRAME, assoc, assoc_len, 10000, 0);
    advance_us(nds, bus, 10000);

    /* 2. Scenario A (3on3): 20 steady 60Hz frames */
    for (int f = 0; f < 20; f++) {
        uint16_t len = (f % 5 == 0) ? 138 : 34;
        advance_us(nds, bus, 14000);
        host_fire_mp_cmd(bus, 0x0100, host_mac, 1500, 0x0002, len, (uint8_t)(0x10 + f));
        advance_us(nds, bus, 2715);
        /* Verify TX header status == 1 (success) and failed_aids == 0 */
        assert(rd16(bus->arm7_io_scratch + 0x0100) == 1u);
        assert(rd16(bus->arm7_io_scratch + 0x0102) == 0u);
    }

    /* 3. Scenario B (MKDS): 9 polls (1 real + 2 unavailable per group of 3) */
    for (int p = 0; p < 9; p++) {
        int want_reply = (p % 3 == 0);
        advance_us(nds, bus, 3000);
        host_fire_mp_cmd(bus, 0x0100, host_mac, 400, 0x0002, 34, (uint8_t)(0x50 + p));
        advance_us(nds, bus, 2000);
        if (want_reply) {
            assert(rd16(bus->arm7_io_scratch + 0x0100) == 1u);
            assert(rd16(bus->arm7_io_scratch + 0x0102) == 0u);
        } else {
            assert(rd16(bus->arm7_io_scratch + 0x0100) == 5u);
            assert(rd16(bus->arm7_io_scratch + 0x0102) == 0x0002u);
        }
    }

    /* 4. Scenario C (NSMB): 5 frames of cmd_len=290 */
    for (int f = 0; f < 5; f++) {
        advance_us(nds, bus, 4200);
        host_fire_mp_cmd(bus, 0x0100, host_mac, 1500, 0x0002, 290, (uint8_t)(0xa0 + f));
        advance_us(nds, bus, 3500);
        assert(rd16(bus->arm7_io_scratch + 0x0100) == 1u);
        assert(rd16(bus->arm7_io_scratch + 0x0102) == 0u);
    }

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(sv[0]);
    printf("PASS: test_two_process_host_client_scenarios (3on3 + MKDS + NSMB)\n");
}

int main(void)
{
    test_hw_registers_and_filters();
    test_mp_busy_pacing_invariant();
    test_host_ack_timestamp_matches_cmd();
    test_client_reply_irq_flushed_before_ack();
    test_client_4ms_reply_wait_nsmb_and_mkds_aid_toggle();
    test_no_early_cmd_delivery_before_host_timestamp();
    test_two_process_host_client_scenarios();
    printf("ALL REAL WIFI HLE INTEGRATION TESTS PASSED!\n");
    return 0;
}
