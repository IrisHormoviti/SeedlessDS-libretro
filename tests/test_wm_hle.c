#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cart/cart.h"
#include "core/nds_state.h"
#include "cpu/arm.h"
#include "ipc.h"
#include "memory/dlp_stream.h"
#include "memory/wm_hle.h"
#include "seedlessds/platform.h"

/* --------------------------------------------------------------------------
 * Mock Platform & Delayed Socketpair Transport
 * -------------------------------------------------------------------------- */

#define MAX_PKTS 128
#define MAX_PKT_BYTES 8192

typedef struct mock_pkt {
    nds_wireless_tx_kind_t kind;
    uint16_t aid;
    uint64_t timestamp;
    uint64_t deliver_at_ms;
    size_t length;
    uint8_t data[MAX_PKT_BYTES];
} mock_pkt_t;

typedef struct wire_hdr {
    uint32_t kind;
    uint32_t aid;
    uint32_t length;
    uint32_t reserved;
    uint64_t timestamp;
} wire_hdr_t;

static struct {
    int wire_fd;
    uint8_t mac[6];
    int is_host;
    uint64_t delay_ms;
    mock_pkt_t rx_q[MAX_PKTS];
    unsigned rx_head;
    unsigned rx_tail;
} g_net;

static nds_platform_t g_platform;

const nds_platform_t *nds_platform_default(void) {
    return &g_platform;
}

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000ull);
}

static int mock_get_mac(void *user, uint8_t mac[6]) {
    (void)user;
    memcpy(mac, g_net.mac, 6);
    return 1;
}

static int mock_start(void *user) {
    (void)user;
    return 0;
}

static void mock_stop(void *user) {
    (void)user;
}

static void mock_mp_host(void *user, int active) {
    (void)user;
    g_net.is_host = active;
}

static int mock_send(void *user, nds_wireless_tx_kind_t kind,
                     const void *frame, size_t length,
                     uint64_t timestamp, uint16_t aid) {
    (void)user;
    if (g_net.wire_fd < 0 || length > MAX_PKT_BYTES)
        return -1;
    wire_hdr_t h;
    h.kind = (uint32_t)kind;
    h.aid = aid;
    h.length = (uint32_t)length;
    h.reserved = 0;
    h.timestamp = timestamp;
    uint8_t buf[sizeof(h) + MAX_PKT_BYTES];
    memcpy(buf, &h, sizeof(h));
    if (length)
        memcpy(buf + sizeof(h), frame, length);
    ssize_t w = send(g_net.wire_fd, buf, sizeof(h) + length, 0);
    return (w > 0) ? (int)length : -1;
}

static void pump_wire_to_rx_q(void) {
    if (g_net.wire_fd < 0)
        return;
    for (;;) {
        wire_hdr_t h;
        ssize_t n = recv(g_net.wire_fd, &h, sizeof(h), MSG_DONTWAIT | MSG_PEEK);
        if (n < (ssize_t)sizeof(h))
            break;
        if (h.length > MAX_PKT_BYTES)
            break;
        uint8_t buf[sizeof(h) + MAX_PKT_BYTES];
        ssize_t total = recv(g_net.wire_fd, buf, sizeof(h) + h.length, MSG_DONTWAIT);
        if (total != (ssize_t)(sizeof(h) + h.length))
            break;
        unsigned next = (g_net.rx_tail + 1u) % MAX_PKTS;
        if (next == g_net.rx_head)
            continue;
        mock_pkt_t *p = &g_net.rx_q[g_net.rx_tail];
        p->kind = (nds_wireless_tx_kind_t)h.kind;
        p->aid = (uint16_t)h.aid;
        p->timestamp = h.timestamp;
        p->deliver_at_ms = mono_ms() + g_net.delay_ms;
        p->length = h.length;
        memcpy(p->data, buf + sizeof(h), h.length);
        g_net.rx_tail = next;
    }
}

static int mock_receive(void *user, nds_wireless_rx_kind_t kind,
                        void *frame, size_t capacity, uint64_t *timestamp) {
    (void)user;
    (void)kind;
    pump_wire_to_rx_q();
    if (g_net.rx_head == g_net.rx_tail)
        return 0;
    mock_pkt_t *p = &g_net.rx_q[g_net.rx_head];
    if (mono_ms() < p->deliver_at_ms)
        return 0;
    if (p->length > capacity)
        return -1;
    memcpy(frame, p->data, p->length);
    if (timestamp)
        *timestamp = p->timestamp;
    int len = (int)p->length;
    g_net.rx_head = (g_net.rx_head + 1u) % MAX_PKTS;
    return len;
}

static void init_mock_platform(int fd, uint8_t mac_last, uint64_t delay_ms) {
    memset(&g_net, 0, sizeof(g_net));
    memset(&g_platform, 0, sizeof(g_platform));
    g_net.wire_fd = fd;
    g_net.delay_ms = delay_ms;
    uint8_t mac[6] = {0x00, 0x09, 0xbf, 0xaa, 0xbb, mac_last};
    memcpy(g_net.mac, mac, 6);

    g_platform.network.wireless_get_local_mac = mock_get_mac;
    g_platform.network.wireless_start = mock_start;
    g_platform.network.wireless_stop = mock_stop;
    g_platform.network.wireless_mp_host = mock_mp_host;
    g_platform.network.wireless_send = mock_send;
    g_platform.network.wireless_receive = mock_receive;
}

/* --------------------------------------------------------------------------
 * Guest Bus & RAM Helpers
 * -------------------------------------------------------------------------- */

typedef struct test_env {
    nds_t nds;
    uint8_t main_ram[0x400000];
    cart_t cart;
    pagetable_t pt9;
    pagetable_t pt7;
} test_env_t;

static void init_test_env(test_env_t *env, uint32_t game_code) {
    memset(env, 0, sizeof(*env));
    bus_t *bus = &env->nds.bus;
    bus->machine = &env->nds;
    bus->main_ram = env->main_ram;
    bus->cart = &env->cart;
    env->cart.game_code = game_code;

    env->nds.arm9.is_arm9 = 1;
    env->nds.arm9.io_mirror = &bus->io_mirror[0];
    env->nds.arm7.is_arm9 = 0;
    env->nds.arm7.io_mirror = &bus->io_mirror[1];
    env->pt9.cpu = &env->nds.arm9;
    env->pt7.cpu = &env->nds.arm7;
    bus->arm9_pagetable = &env->pt9;
    bus->arm7_pagetable = &env->pt7;

    ipc_fifo_init(&bus->ipc_fifo[0], &env->nds.arm9, &bus->ipc_fifo[1]);
    ipc_fifo_init(&bus->ipc_fifo[1], &env->nds.arm7, &bus->ipc_fifo[0]);
    ipc_fifo_clear(&bus->ipc_fifo[0]);
    ipc_fifo_clear(&bus->ipc_fifo[1]);

    bus->io_mirror[0].ipc.ipcfifocnt = 0x8400u; /* enable + recv IRQ (bit 10) */
    bus->io_mirror[1].ipc.ipcfifocnt = 0x8400u;
    bus->io_mirror[0].irq.ie = 0x40000u;
    bus->io_mirror[0].irq.ime = 1u;

    wm_hle_reset(bus);
}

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

static uint32_t pxi_word(uint8_t tag, uint32_t data) {
    return ((uint32_t)tag & 0x1fu) | ((data & 0x03ffffffu) << 6);
}

static int pop_pxi_reply(test_env_t *env, uint8_t *tag, uint32_t *data) {
    bus_t *bus = &env->nds.bus;
    if (bus->ipc_fifo[0].flags & IPC_FIFO_EMPTY)
        return 0;
    uint32_t w = ipc_fifo_recv(&bus->ipc_fifo[0]);
    *tag = (uint8_t)(w & 0x1fu);
    *data = w >> 6;
    return 1;
}

static void step_frame(test_env_t *env) {
    env->nds.sched.scanline = 192;
    wm_hle_tick(&env->nds.bus);
    env->nds.sched.scanline = 193;
    wm_hle_tick(&env->nds.bus);
}

static void send_wm_cmd(test_env_t *env, uint32_t buf_addr, uint16_t apiid,
                        const uint32_t *args, int nargs) {
    uint8_t *p = env->main_ram + (buf_addr & 0x3fffffu);
    memset(p, 0, 256);
    wr16(p, apiid);
    for (int i = 0; i < nargs; i++)
        wr32(p + 4 + i * 4, args[i]);
    assert(wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, buf_addr)) == 1);
}

/* --------------------------------------------------------------------------
 * Tests
 * -------------------------------------------------------------------------- */

static test_env_t *alloc_test_env(uint32_t game_code) {
    size_t sz = (sizeof(test_env_t) + 0x3fffu) & ~(size_t)0x3fffu;
    test_env_t *env = aligned_alloc(0x4000, sz);
    assert(env != NULL);
    init_test_env(env, game_code);
    return env;
}

static void test_gating_mkds_vs_other_games(void) {
    test_env_t *env = alloc_test_env(0x45434d41u); /* AMCE */

    wm_hle_set_mode(WM_HLE_MODE_AUTO);
    assert(wm_hle_is_active(&env->nds.bus) == 1);

    env->cart.game_code = 0x50434d41u; /* AMCP */
    assert(wm_hle_is_active(&env->nds.bus) == 1);

    env->cart.game_code = 0x4a434d41u; /* AMCJ */
    assert(wm_hle_is_active(&env->nds.bus) == 1);

    env->cart.game_code = 0x4b434d41u; /* AMCK */
    assert(wm_hle_is_active(&env->nds.bus) == 1);

    env->cart.game_code = 0x45443241u; /* A2DE (NSMB) */
    assert(wm_hle_is_active(&env->nds.bus) == 0);
    assert(wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u)) == 0);

    env->cart.game_code = 0x4a4f3359u; /* Y3OJ (3on3) */
    assert(wm_hle_is_active(&env->nds.bus) == 0);

    env->nds.bus.cart = NULL;
    assert(wm_hle_is_active(&env->nds.bus) == 0);

    wm_hle_set_mode(WM_HLE_MODE_ENABLED);
    assert(wm_hle_is_active(&env->nds.bus) == 1);

    wm_hle_set_mode(WM_HLE_MODE_DISABLED);
    env->nds.bus.cart = &env->cart;
    env->cart.game_code = 0x45434d41u;
    assert(wm_hle_is_active(&env->nds.bus) == 0);

    wm_hle_set_mode(WM_HLE_MODE_AUTO);
    free(env);
    printf("PASS: test_gating_mkds_vs_other_games\n");
}

static void test_wvr_and_wm_lifecycle(void) {
    init_mock_platform(-1, 0x10, 0);
    test_env_t *env = alloc_test_env(0x50434d41u); /* AMCP */

    uint8_t tag = 0;
    uint32_t data = 0;

    /* WVR_StartUpAsync */
    assert(wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u)) == 1);
    assert(pop_pxi_reply(env, &tag, &data) == 1);
    assert(tag == 15 && data == 0x00010000u);
    assert((env->nds.bus.io_mirror[0].irq.if_pending & 0x40000u) != 0);
    /* PXI_IsCallbackReady(PXI_FIFO_TAG_WM=10, PXI_PROC_ARM7) reads 0x027fff8c */
    assert((rd32(env->main_ram + 0x3fff8cu) & (1u << 10)) != 0);

    /* WM_Initialize */
    uint32_t cmd_buf = 0x02100000u;
    uint32_t status_addr = 0x02101000u;
    uint32_t fifo7to9 = 0x02102000u;
    uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
    send_wm_cmd(env, cmd_buf, 0 /* INITIALIZE */, init_args, 4);
    assert((rd16(env->main_ram + (cmd_buf & 0x3fffffu)) & 0x8000u) != 0);
    assert(pop_pxi_reply(env, &tag, &data) == 1);
    assert(tag == 10 && data == fifo7to9);
    assert(rd16(env->main_ram + (fifo7to9 & 0x3fffffu) + 0) == 0);
    assert(rd16(env->main_ram + (fifo7to9 & 0x3fffffu) + 2) == 0);
    assert(rd16(env->main_ram + (status_addr & 0x3fffffu) + 0x000) == 2);
    assert(rd16(env->main_ram + (status_addr & 0x3fffffu) + 0x1F2) == 0x1041u);

    /* WM_MeasureChannel (>10 commands to verify WM_API_REQUEST_ACCEPTED reuse) */
    for (int i = 0; i < 12; i++) {
        uint8_t *req = env->main_ram + (cmd_buf & 0x3fffffu);
        memset(req, 0, 256);
        wr16(req + 0, 30);
        wr16(req + 6, 7);
        assert(wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf)) == 1);
        assert(rd16(req + 0) == (30u | 0x8000u));
        assert(pop_pxi_reply(env, &tag, &data) == 1);
        assert(rd16(env->main_ram + (fifo7to9 & 0x3fffffu) + 2) == 0);
        assert(rd16(env->main_ram + (fifo7to9 & 0x3fffffu) + 8) == 7);
        assert(rd16(env->main_ram + (fifo7to9 & 0x3fffffu) + 10) == 0);
    }

    /* WVR_TerminateAsync */
    assert(wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00020000u)) == 1);
    assert(pop_pxi_reply(env, &tag, &data) == 1);
    assert(tag == 15 && data == 0x00020000u);
    assert((rd32(env->main_ram + 0x3fff8cu) & (1u << 10)) == 0);

    free(env);
    printf("PASS: test_wvr_and_wm_lifecycle\n");
}

static void test_two_process_mkds_40ms_datasharing(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    pid_t pid = fork();
    assert(pid >= 0);

    if (pid == 0) {
        /* Child (Client) with 25ms one-way delay (50ms RTT) */
        close(sv[0]);
        init_mock_platform(sv[1], 0x22, 25);
        test_env_t *env = alloc_test_env(0x45434d41u);

        uint32_t cmd_buf = 0x02100000u;
        uint32_t status_addr = 0x02101000u;
        uint32_t fifo7to9 = 0x02102000u;
        uint32_t scan_buf = 0x02103000u;
        uint32_t recv_buf = 0x02104000u;
        uint32_t send_buf = 0x02105000u;
        uint32_t ds_send = 0x02106000u;
        uint8_t tag = 0;
        uint32_t data = 0;

        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
        assert(pop_pxi_reply(env, &tag, &data));
        uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
        send_wm_cmd(env, cmd_buf, 0, init_args, 4);
        assert(pop_pxi_reply(env, &tag, &data));

        uint8_t *sreq = env->main_ram + (cmd_buf & 0x3fffffu);
        memset(sreq, 0, 256);
        wr16(sreq + 0x00, 10);
        wr16(sreq + 0x02, 7);
        wr32(sreq + 0x04, scan_buf);
        memset(sreq + 0x0A, 0xff, 6);
        assert(wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf)) == 1);

        int found = 0;
        for (int f = 0; f < 250 && !found; f++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (tag == 10 && rd16(rcb + 0) == 10 && rd16(rcb + 8) == 5) {
                    found = 1;
                    break;
                }
            }
            usleep(10000);
        }
        assert(found == 1);
        const uint8_t *bss = env->main_ram + (scan_buf & 0x3fffffu);
        assert(rd16(bss + 0x3C) >= 8);
        assert(rd32(bss + 0x44) == 0x00000025u);
        assert(rd16(bss + 0x48) == 0x1234u);
        assert((bss[0x4B] & 1u) != 0);

        uint8_t *creq = env->main_ram + (cmd_buf & 0x3fffffu);
        memset(creq, 0, 256);
        wr16(creq + 0x00, 12);
        wr32(creq + 0x04, scan_buf);
        assert(wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf)) == 1);

        int connected = 0;
        uint16_t my_aid = 0;
        for (int f = 0; f < 100 && !connected; f++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (tag == 10 && rd16(rcb + 0) == 12 && rd16(rcb + 8) == 7) {
                    assert(rd16(rcb + 2) == 0);
                    my_aid = rd16(rcb + 10);
                    connected = 1;
                    break;
                }
            }
            usleep(10000);
        }
        assert(connected == 1 && my_aid == 1);

        uint8_t *mpreq = env->main_ram + (cmd_buf & 0x3fffffu);
        memset(mpreq, 0, 256);
        wr16(mpreq + 0x00, 14);
        wr32(mpreq + 0x04, recv_buf);
        wr32(mpreq + 0x08, 4096);
        wr32(mpreq + 0x0C, send_buf);
        wr32(mpreq + 0x10, 512);
        wr16(mpreq + 0x1A, 1);
        assert(wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf)) == 1);

        int ds_count = 0;
        for (int f = 0; f < 200 && ds_count < 5; f++) {
            uint8_t *in = env->main_ram + (ds_send & 0x3fffffu);
            memset(in, 0, 8);
            wr16(in + 0, (uint16_t)(0x100u + f));
            uint32_t mp_args[7] = {ds_send, 8, 1u, 12u, 3u, 0, 0};
            send_wm_cmd(env, cmd_buf, 15, mp_args, 7);

            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                uint16_t api = rd16(rcb + 0);
                uint16_t err = rd16(rcb + 2);
                assert(err == 0);
                if (api == 130 && rd16(rcb + 6) == 12) {
                    assert(rd16(rcb + 0x3C) == 0); /* reason */
                    assert(rd16(rcb + 0x3E) == 0); /* rsv */
                    assert(rd16(rcb + 0x40) == 8); /* maxSendDataSize */
                    assert(rd16(rcb + 0x42) == 20); /* maxRecvDataSize */
                    uint32_t daddr = rd32(rcb + 12);
                    uint16_t dlen = rd16(rcb + 16);
                    assert(dlen == 20);
                    const uint8_t *ds_payload = env->main_ram + (daddr & 0x3fffffu);
                    assert(rd16(ds_payload + 4) == (uint16_t)(0xA000u + ds_count));
                    ds_count++;
                }
            }
            usleep(10000);
        }
        assert(ds_count == 5);
        free(env);
        close(sv[1]);
        _exit(0);
    }

    /* Parent (Host) with 25ms one-way delay (50ms RTT) */
    close(sv[1]);
    init_mock_platform(sv[0], 0x11, 25);
    test_env_t *env = alloc_test_env(0x45434d41u);

    uint32_t cmd_buf = 0x02100000u;
    uint32_t status_addr = 0x02101000u;
    uint32_t fifo7to9 = 0x02102000u;
    uint32_t pparam_addr = 0x02103000u;
    uint32_t recv_buf = 0x02104000u;
    uint32_t send_buf = 0x02105000u;
    uint32_t ds_send = 0x02106000u;
    uint8_t *cb = env->main_ram + (fifo7to9 & 0x3fffffu);
    uint8_t tag = 0;
    uint32_t data = 0;

    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
    send_wm_cmd(env, cmd_buf, 0, init_args, 4);
    assert(pop_pxi_reply(env, &tag, &data));

    uint8_t *pp = env->main_ram + (pparam_addr & 0x3fffffu);
    memset(pp, 0, 64);
    wr32(pp + 0x08, 0x00000025u);
    wr16(pp + 0x0C, 0x1234u);
    wr16(pp + 0x0E, 1u);
    wr16(pp + 0x10, 1u);
    wr16(pp + 0x32, 7u);
    wr16(pp + 0x34, 20u);
    wr16(pp + 0x36, 8u);
    uint32_t sp_args[1] = {pparam_addr};
    send_wm_cmd(env, cmd_buf, 7, sp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));

    uint32_t startp_args[1] = {0};
    send_wm_cmd(env, cmd_buf, 8, startp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));
    assert(rd16(cb + 0) == 8 && rd16(cb + 8) == 0);

    int child_joined = 0;
    for (int f = 0; f < 100 && !child_joined; f++) {
        step_frame(env);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (tag == 10 && rd16(rcb + 0) == 8 && rd16(rcb + 8) == 7) {
                assert(rd16(rcb + 16) == 1);
                child_joined = 1;
                break;
            }
        }
        usleep(10000);
    }
    assert(child_joined == 1);

    uint8_t *mpreq = env->main_ram + (cmd_buf & 0x3fffffu);
    memset(mpreq, 0, 256);
    wr16(mpreq + 0x00, 14);
    wr32(mpreq + 0x04, recv_buf);
    wr32(mpreq + 0x08, 4096);
    wr32(mpreq + 0x0C, send_buf);
    wr32(mpreq + 0x10, 512);
    wr16(mpreq + 0x1A, 1);
    assert(wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf)) == 1);
    assert(pop_pxi_reply(env, &tag, &data));

    for (int i = 0; i < 5; i++) {
        uint8_t *ds = env->main_ram + (ds_send & 0x3fffffu);
        memset(ds, 0, 20);
        wr16(ds + 0, 0x0003u);
        wr16(ds + 4, (uint16_t)(0xA000u + i));
        uint32_t mp_args[7] = {ds_send, 20, 0x0002u, 12u, 3u, 0, 0};
        send_wm_cmd(env, cmd_buf, 15, mp_args, 7);
        step_frame(env);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            assert(rd16(rcb + 2) == 0);
        }
        usleep(10000);
    }

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    free(env);
    close(sv[0]);
    printf("PASS: test_two_process_mkds_40ms_datasharing\n");
}

static void test_port12_staged_pacing_80ms_rtt(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    pid_t pid = fork();
    assert(pid >= 0);

    if (pid == 0) {
        /* Child with 40ms one-way delay (80ms RTT) */
        close(sv[0]);
        init_mock_platform(sv[1], 0x22, 40);
        test_env_t *env = alloc_test_env(0x45434d41u);
        uint32_t cmd_buf = 0x02100000u, status_addr = 0x02101000u;
        uint32_t fifo7to9 = 0x02102000u, scan_buf = 0x02103000u;
        uint8_t *cb = env->main_ram + (fifo7to9 & 0x3fffffu);
        uint8_t tag = 0;
        uint32_t data = 0;

        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
        pop_pxi_reply(env, &tag, &data);
        uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
        send_wm_cmd(env, cmd_buf, 0, init_args, 4);
        pop_pxi_reply(env, &tag, &data);

        uint8_t *sreq = env->main_ram + (cmd_buf & 0x3fffffu);
        memset(sreq, 0, 256);
        wr16(sreq + 0x00, 10);
        wr16(sreq + 0x02, 7);
        wr32(sreq + 0x04, scan_buf);
        memset(sreq + 0x0A, 0xff, 6);
        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));

        int found = 0;
        for (int f = 0; f < 250 && !found; f++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                if (tag == 10 && rd16(cb + 0) == 10 && rd16(cb + 8) == 5)
                    found = 1;
            }
            usleep(10000);
        }
        assert(found);

        uint8_t *creq = env->main_ram + (cmd_buf & 0x3fffffu);
        memset(creq, 0, 256);
        wr16(creq + 0x00, 12);
        wr32(creq + 0x04, scan_buf);
        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));

        int connected = 0;
        for (int f = 0; f < 100 && !connected; f++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                if (tag == 10 && rd16(cb + 0) == 12 && rd16(cb + 8) == 7)
                    connected = 1;
            }
            usleep(10000);
        }
        assert(connected);

        /* Keep pumping ticks so PING/PONG completes on Parent */
        for (int f = 0; f < 25; f++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {}
            usleep(10000);
        }

        free(env);
        close(sv[1]);
        _exit(0);
    }

    close(sv[1]);
    init_mock_platform(sv[0], 0x11, 40);
    test_env_t *env = alloc_test_env(0x45434d41u);
    uint32_t cmd_buf = 0x02100000u, status_addr = 0x02101000u;
    uint32_t fifo7to9 = 0x02102000u, pparam_addr = 0x02103000u;
    uint32_t recv_buf = 0x02104000u, send_buf = 0x02105000u, ds_send = 0x02106000u;
    uint8_t *cb = env->main_ram + (fifo7to9 & 0x3fffffu);
    uint8_t tag = 0;
    uint32_t data = 0;

    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
    pop_pxi_reply(env, &tag, &data);
    uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
    send_wm_cmd(env, cmd_buf, 0, init_args, 4);
    pop_pxi_reply(env, &tag, &data);

    uint8_t *pp = env->main_ram + (pparam_addr & 0x3fffffu);
    memset(pp, 0, 64);
    wr32(pp + 0x08, 0x00000025u);
    wr16(pp + 0x0C, 0x1234u);
    wr16(pp + 0x0E, 1u);
    wr16(pp + 0x10, 1u);
    wr16(pp + 0x32, 7u);
    wr16(pp + 0x34, 20u);
    wr16(pp + 0x36, 8u);
    uint32_t sp_args[1] = {pparam_addr};
    send_wm_cmd(env, cmd_buf, 7, sp_args, 1);
    pop_pxi_reply(env, &tag, &data);

    uint32_t startp_args[1] = {0};
    send_wm_cmd(env, cmd_buf, 8, startp_args, 1);
    pop_pxi_reply(env, &tag, &data);

    int joined = 0;
    for (int f = 0; f < 250 && !joined; f++) {
        step_frame(env);
        while (pop_pxi_reply(env, &tag, &data)) {
            if (tag == 10 && rd16(cb + 0) == 8 && rd16(cb + 8) == 7)
                joined = 1;
        }
        usleep(10000);
    }
    assert(joined);

    /* Wait for PING/PONG to measure ~80ms RTT */
    for (int f = 0; f < 20; f++) {
        step_frame(env);
        while (pop_pxi_reply(env, &tag, &data)) {}
        usleep(10000);
    }

    uint8_t *mpreq = env->main_ram + (cmd_buf & 0x3fffffu);
    memset(mpreq, 0, 256);
    wr16(mpreq + 0x00, 14);
    wr32(mpreq + 0x04, recv_buf);
    wr32(mpreq + 0x08, 4096);
    wr32(mpreq + 0x0C, send_buf);
    wr32(mpreq + 0x10, 512);
    wr16(mpreq + 0x1A, 1);
    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
    pop_pxi_reply(env, &tag, &data);

    /* Simulate WM_StartDataSharing's 2 initial doubleMode SET_MP_DATA calls */
    uint8_t *ds = env->main_ram + (ds_send & 0x3fffffu);
    memset(ds, 0, 20);
    wr16(ds + 0, 0x0003u);
    uint32_t mp_args[7] = {ds_send, 20, 0x0002u, 12u, 3u, 0, 0};

    int port12_recv = 0;
    for (int i = 0; i < 2; i++) {
        send_wm_cmd(env, cmd_buf, 15, mp_args, 7);
        step_frame(env);
        for (int spin = 0; spin < 8; spin++) {
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (rd16(rcb + 0) == 130 && rd16(rcb + 6) == 12)
                    port12_recv++;
            }
            wm_hle_tick(&env->nds.bus);
        }
    }
    /* Must NOT exceed NitroSDK's 2-slot ahead window even at 80ms RTT (d_extra >= 4) */
    assert(port12_recv == 2);

    /* Next 2 SET_MP_DATA calls (from WmDataSharingSendDataSet) each release 1 more */
    for (int i = 0; i < 2; i++) {
        send_wm_cmd(env, cmd_buf, 15, mp_args, 7);
        step_frame(env);
        for (int spin = 0; spin < 8; spin++) {
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (rd16(rcb + 0) == 130 && rd16(rcb + 6) == 12)
                    port12_recv++;
            }
            wm_hle_tick(&env->nds.bus);
        }
    }
    assert(port12_recv == 4);

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    free(env);
    close(sv[0]);
    printf("PASS: test_port12_staged_pacing_80ms_rtt\n");
}

static void test_port12_client_rx_staging(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pid_t pid = fork();
    assert(pid >= 0);

    if (pid == 0) {
        close(sv[0]);
        init_mock_platform(sv[1], 0x22, 0);
        test_env_t *env = alloc_test_env(0x45434d41u);
        uint32_t cmd_buf = 0x02100000u, status_addr = 0x02101000u;
        uint32_t fifo7to9 = 0x02102000u, scan_buf = 0x02103000u;
        uint32_t recv_buf = 0x02104000u, send_buf = 0x02105000u, ds_send = 0x02106000u;
        uint8_t *cb = env->main_ram + (fifo7to9 & 0x3fffffu);
        uint8_t tag = 0;
        uint32_t data = 0;

        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
        pop_pxi_reply(env, &tag, &data);
        uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
        send_wm_cmd(env, cmd_buf, 0, init_args, 4);
        pop_pxi_reply(env, &tag, &data);

        uint8_t *sreq = env->main_ram + (cmd_buf & 0x3fffffu);
        memset(sreq, 0, 256);
        wr16(sreq + 0x00, 10);
        wr16(sreq + 0x02, 7);
        wr32(sreq + 0x04, scan_buf);
        memset(sreq + 0x0A, 0xff, 6);
        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));

        int found = 0;
        for (int f = 0; f < 250 && !found; f++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                if (tag == 10 && rd16(cb + 0) == 10 && rd16(cb + 8) == 5)
                    found = 1;
            }
            usleep(1000);
        }
        assert(found);

        uint8_t *creq = env->main_ram + (cmd_buf & 0x3fffffu);
        memset(creq, 0, 256);
        wr16(creq + 0x00, 12);
        wr32(creq + 0x04, scan_buf);
        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));

        int connected = 0;
        for (int f = 0; f < 100 && !connected; f++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                if (tag == 10 && rd16(cb + 0) == 12 && rd16(cb + 8) == 7)
                    connected = 1;
            }
            usleep(1000);
        }
        assert(connected);

        uint8_t *mpreq = env->main_ram + (cmd_buf & 0x3fffffu);
        memset(mpreq, 0, 256);
        wr16(mpreq + 0x00, 14);
        wr32(mpreq + 0x04, recv_buf);
        wr32(mpreq + 0x08, 4096);
        wr32(mpreq + 0x0C, send_buf);
        wr32(mpreq + 0x10, 512);
        wr16(mpreq + 0x1A, 1);
        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
        pop_pxi_reply(env, &tag, &data);

        /* Receive 6 Host Port 12 WMDataSets without calling SET_MP_DATA yet;
         * Client must cap delivery at 2 so NitroSDK ds[0..3] never wraps. */
        int port12_recv = 0;
        for (int f = 0; f < 20; f++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (rd16(rcb + 0) == 130 && rd16(rcb + 6) == 12)
                    port12_recv++;
            }
            usleep(2000);
        }
        assert(port12_recv == 2);

        /* Each Client SET_MP_DATA on Port 12 releases 1 more staged WMDataSet. */
        uint8_t *ds = env->main_ram + (ds_send & 0x3fffffu);
        memset(ds, 0, 8);
        uint32_t mp_args[7] = {ds_send, 8, 0x0001u, 12u, 3u, 0, 0};
        for (int i = 0; i < 4; i++) {
            send_wm_cmd(env, cmd_buf, 15, mp_args, 7);
            step_frame(env);
            for (int spin = 0; spin < 4; spin++) {
                while (pop_pxi_reply(env, &tag, &data)) {
                    const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                    if (rd16(rcb + 0) == 130 && rd16(rcb + 6) == 12)
                        port12_recv++;
                }
                wm_hle_tick(&env->nds.bus);
            }
            assert(port12_recv == 3 + i);
        }

        free(env);
        close(sv[1]);
        _exit(0);
    }

    close(sv[1]);
    init_mock_platform(sv[0], 0x11, 0);
    test_env_t *env = alloc_test_env(0x45434d41u);
    uint32_t cmd_buf = 0x02100000u, status_addr = 0x02101000u;
    uint32_t fifo7to9 = 0x02102000u, pparam_addr = 0x02103000u;
    uint32_t recv_buf = 0x02104000u, send_buf = 0x02105000u, ds_send = 0x02106000u;
    uint8_t *cb = env->main_ram + (fifo7to9 & 0x3fffffu);
    uint8_t tag = 0;
    uint32_t data = 0;

    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
    pop_pxi_reply(env, &tag, &data);
    uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
    send_wm_cmd(env, cmd_buf, 0, init_args, 4);
    pop_pxi_reply(env, &tag, &data);

    uint8_t *pp = env->main_ram + (pparam_addr & 0x3fffffu);
    memset(pp, 0, 64);
    wr32(pp + 0x08, 0x00000025u);
    wr16(pp + 0x0C, 0x1234u);
    wr16(pp + 0x0E, 1u);
    wr16(pp + 0x10, 1u);
    wr16(pp + 0x32, 7u);
    wr16(pp + 0x34, 68u);
    wr16(pp + 0x36, 8u);
    uint32_t sp_args[1] = {pparam_addr};
    send_wm_cmd(env, cmd_buf, 7, sp_args, 1);
    pop_pxi_reply(env, &tag, &data);

    uint32_t startp_args[1] = {0};
    send_wm_cmd(env, cmd_buf, 8, startp_args, 1);
    pop_pxi_reply(env, &tag, &data);

    int joined = 0;
    for (int f = 0; f < 250 && !joined; f++) {
        step_frame(env);
        while (pop_pxi_reply(env, &tag, &data)) {
            if (tag == 10 && rd16(cb + 0) == 8 && rd16(cb + 8) == 7)
                joined = 1;
        }
        usleep(1000);
    }
    assert(joined);

    uint8_t *mpreq = env->main_ram + (cmd_buf & 0x3fffffu);
    memset(mpreq, 0, 256);
    wr16(mpreq + 0x00, 14);
    wr32(mpreq + 0x04, recv_buf);
    wr32(mpreq + 0x08, 4096);
    wr32(mpreq + 0x0C, send_buf);
    wr32(mpreq + 0x10, 512);
    wr16(mpreq + 0x1A, 1);
    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
    pop_pxi_reply(env, &tag, &data);

    /* Burst 6 Host Port 12 packets of 68 bytes (WMDataSet) */
    uint8_t *ds = env->main_ram + (ds_send & 0x3fffffu);
    memset(ds, 0xAA, 68);
    uint32_t mp_args[7] = {ds_send, 68, 0x0002u, 12u, 3u, 0, 0};
    for (int i = 0; i < 6; i++) {
        send_wm_cmd(env, cmd_buf, 15, mp_args, 7);
        step_frame(env);
        while (pop_pxi_reply(env, &tag, &data)) {}
    }

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    free(env);
    close(sv[0]);
    printf("PASS: test_port12_client_rx_staging\n");
}

static void test_port1_mb_parent_bt_pacing(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    init_mock_platform(sv[0], 0x11, 0);
    test_env_t *env = alloc_test_env(0x45434d41u);
    uint32_t cmd_buf = 0x02100000u, status_addr = 0x02101000u;
    uint32_t fifo7to9 = 0x02102000u, recv_buf = 0x02104000u, send_buf = 0x02106000u;
    uint32_t mb_send = 0x02107000u;
    uint8_t tag = 0;
    uint32_t data = 0;

    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
    send_wm_cmd(env, cmd_buf, 0, init_args, 4);
    assert(pop_pxi_reply(env, &tag, &data));

    uint32_t pp[16];
    memset(pp, 0, sizeof(pp));
    pp[2] = 0x00000025u;          /* ggid (+0x08) */
    pp[3] = 0x0001u << 16;        /* tgid (+0x0C) */
    pp[13] = 510u | (8u << 16);   /* parentMaxSize=510 (+0x34), childMaxSize=8 (+0x36) */
    uint32_t sp_args[1] = {0x02100800u};
    memcpy(env->main_ram + (0x02100800u & 0x3fffffu), pp, sizeof(pp));
    send_wm_cmd(env, cmd_buf, 7, sp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t startp_args[1] = {0};
    send_wm_cmd(env, cmd_buf, 8, startp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));

    uint8_t *mpreq = env->main_ram + (cmd_buf & 0x3fffffu);
    memset(mpreq, 0, 64);
    wr16(mpreq + 0x00, 14);
    wr32(mpreq + 0x04, recv_buf);
    wr32(mpreq + 0x08, 2048);
    wr32(mpreq + 0x0C, send_buf);
    wr32(mpreq + 0x10, 512);
    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
    assert(pop_pxi_reply(env, &tag, &data));

    /* Verify WMStatus mp_maxSendSize includes WM_HEADER_PARENT_MAX_SIZE (+4)
     * so WM_SetMPDataToPortEx accepts 510-byte MB_COMM_TYPE_PARENT_DATA (510+4 <= 514). */
    const uint8_t *st = env->main_ram + (status_addr & 0x3fffffu);
    assert(rd16(st + 0x18Cu) == 514u); /* mp_sendSize */
    assert(rd16(st + 0x18Eu) == 514u); /* mp_maxSendSize */
    assert(rd16(st + 0x190u) == 10u);  /* mp_maxRecvSize = 8 + 2 */
    assert(rd16(st + 0x192u) == 10u);  /* mp_recvSize */

    /* Port 1 SET_MP_DATA (len=510) should be deferred to midframe (not immediate 5200 Hz) */
    uint8_t *mb = env->main_ram + (mb_send & 0x3fffffu);
    memset(mb, 0, 510);
    mb[0] = 0x04; /* MB_COMM_TYPE_PARENT_DATA */
    uint32_t mp_args[7] = {mb_send, 510u, 0x0002u, 1u, 3u, 0x02050000u, 0};
    send_wm_cmd(env, cmd_buf, 15, mp_args, 7);
    assert(pop_pxi_reply(env, &tag, &data) == 0);

    int got_port_send = 0;
    for (uint32_t sl = 0; sl < 263u; sl++) {
        env->nds.bus.machine->sched.scanline = sl;
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (rd16(rcb + 0) == 129u) {
                assert(data >= fifo7to9 + 84u && data < fifo7to9 + 256u);
                got_port_send++;
            }
        }
    }
    assert(got_port_send == 1);

    free(env);
    close(sv[0]);
    close(sv[1]);
    printf("PASS: test_port1_mb_parent_bt_pacing\n");
}

static void inject_wire_pkt(int fd, const void *pkt, uint32_t len) {
    wire_hdr_t wh;
    memset(&wh, 0, sizeof(wh));
    wh.kind = NDS_WIRELESS_TX_FRAME;
    wh.length = len;
    assert(write(fd, &wh, sizeof(wh)) == (ssize_t)sizeof(wh));
    assert(write(fd, pkt, len) == (ssize_t)len);
}

static void test_mkds_dlp_full_host_lifecycle(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    init_mock_platform(sv[0], 0x11, 0);
    test_env_t *env = alloc_test_env(0x45434d41u);
    uint32_t cmd_buf = 0x02100000u, status_addr = 0x02101000u;
    uint32_t fifo7to9 = 0x02102000u, recv_buf = 0x02104000u, send_buf = 0x02106000u;
    uint32_t mb_send = 0x02107000u;
    uint8_t tag = 0;
    uint32_t data = 0;

    /* Startup + Initialize + SetParentParam(pmax=510, cmax=8, mb=1) + StartParent */
    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
    send_wm_cmd(env, cmd_buf, 0, init_args, 4);
    assert(pop_pxi_reply(env, &tag, &data));

    uint32_t pp[16];
    memset(pp, 0, sizeof(pp));
    pp[2] = 0x00000025u;          /* ggid */
    pp[3] = 0x0001u | (7u << 16); /* tgid=1, maxEntry=7? Wait: +0x0C=tgid, +0x0E=entryFlag */
    wr16((uint8_t *)pp + 0x0C, 1u);
    wr16((uint8_t *)pp + 0x0E, 1u); /* entryFlag = 1 */
    wr16((uint8_t *)pp + 0x10, 7u); /* maxEntry = 7 */
    wr16((uint8_t *)pp + 0x12, 1u); /* multiBootFlag = 1 */
    wr16((uint8_t *)pp + 0x34, 510u);
    wr16((uint8_t *)pp + 0x36, 8u);
    memcpy(env->main_ram + (0x02100800u & 0x3fffffu), pp, sizeof(pp));
    uint32_t sp_args[1] = {0x02100800u};
    send_wm_cmd(env, cmd_buf, 7, sp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t startp_args[1] = {0};
    send_wm_cmd(env, cmd_buf, 8, startp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));

    /* Child sends JOIN_REQ -> host assigns AID=1 and sends JOIN_ACK */
    uint8_t cli_mac[6] = {0x00, 0x09, 0xbf, 0x22, 0x33, 0x44};
    uint8_t host_mac[6] = {0x00, 0x09, 0xbf, 0xaa, 0xbb, 0x11};
    uint8_t pkt[640];
    memset(pkt, 0, 42);
    memcpy(pkt, "PWM\x01", 4);
    pkt[4] = 2; /* PWM_MSG_JOIN_REQ */
    memcpy(pkt + 8, cli_mac, 6);
    memcpy(pkt + 14, host_mac, 6);
    wr16(pkt + 20, 1u);
    wr32(pkt + 24, 0x25u);
    wr16(pkt + 36, 2u);
    inject_wire_pkt(sv[1], pkt, 42);

    int got_connected = 0;
    for (int i = 0; i < 10; i++) {
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (rd16(rcb + 0) == 8u && rd16(rcb + 8) == 7u) {
                assert(rd16(rcb + 16) == 1u); /* aid=1 */
                got_connected = 1;
            }
        }
    }
    assert(got_connected == 1);

    /* StartMP */
    uint8_t *mpreq = env->main_ram + (cmd_buf & 0x3fffffu);
    memset(mpreq, 0, 64);
    wr16(mpreq + 0x00, 14);
    wr32(mpreq + 0x04, recv_buf);
    wr32(mpreq + 0x08, 2048);
    wr32(mpreq + 0x0C, send_buf);
    wr32(mpreq + 0x10, 512);
    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
    assert(pop_pxi_reply(env, &tag, &data));

    /* Helper lambda-like macro to inject child port-1 MB message and verify MPEND_IND + WMMpRecvHeader */
    uint8_t child_msgs[4][8] = {
        {7, 0, 0x25, 0, 0, 0, 0, 0}, /* CHILD_FILEREQ (len=8) */
        {8, 0, 0, 0, 0, 0, 0, 0},    /* CHILD_ACCEPT_FILEINFO (len=3) */
        {9, 1, 0, 0, 0, 0, 0, 0},    /* CHILD_CONTINUE (len=4) */
        {10, 0, 0, 0, 0, 0, 0, 0},   /* CHILD_STOPREQ (len=1) */
    };
    uint16_t child_lens[4] = {8u, 3u, 4u, 1u};
    for (int m = 0; m < 4; m++) {
        memset(pkt, 0, 42 + child_lens[m]);
        memcpy(pkt, "PWM\x01", 4);
        pkt[4] = 6; /* PWM_MSG_PORT_DATA */
        pkt[5] = 1; /* src_aid = 1 */
        pkt[6] = 1; /* port = 1 */
        memcpy(pkt + 8, cli_mac, 6);
        memcpy(pkt + 14, host_mac, 6);
        wr16(pkt + 36, (uint16_t)(2u + child_lens[m]));
        wr16(pkt + 40, 0x0001u); /* dest = parent */
        memcpy(pkt + 42, child_msgs[m], child_lens[m]);
        inject_wire_pkt(sv[1], pkt, (uint32_t)(42u + child_lens[m]));

        int got_mpend = 0;
        for (int t = 0; t < 10; t++) {
            wm_hle_tick(&env->nds.bus);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (rd16(rcb + 0) == 14u && rd16(rcb + 4) == 11u) {
                    const uint8_t *hdr = env->main_ram + (recv_buf & 0x3fffffu);
                    if (rd16(hdr + 0x04) == 1u) {
                        assert(rd16(hdr + 0x0A) == child_lens[m]);
                        assert(rd16(hdr + 0x0E) == 1u);
                        assert(hdr[0x14] == child_msgs[m][0]);
                        got_mpend = 1;
                    }
                }
            }
        }
        assert(got_mpend == 1);
    }

    /* Host sends 510-byte PARENT_DATA, then calls RESET before midframe -> no stale PORT_SEND */
    uint8_t *mb = env->main_ram + (mb_send & 0x3fffffu);
    memset(mb, 0, 510);
    mb[0] = 4; /* MB_COMM_TYPE_PARENT_DATA */
    uint32_t mp_args[7] = {mb_send, 510u, 0x0002u, 1u, 3u, 0x02050000u, 0};
    send_wm_cmd(env, cmd_buf, 15, mp_args, 7);
    assert(pop_pxi_reply(env, &tag, &data) == 0);

    /* Child disconnects */
    memset(pkt, 0, 40);
    memcpy(pkt, "PWM\x01", 4);
    pkt[4] = 5; /* PWM_MSG_DISCONNECT */
    pkt[5] = 1;
    memcpy(pkt + 8, cli_mac, 6);
    memcpy(pkt + 14, host_mac, 6);
    inject_wire_pkt(sv[1], pkt, 40);
    int got_disc = 0;
    for (int t = 0; t < 10; t++) {
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (rd16(rcb + 0) == 8u && rd16(rcb + 8) == 9u)
                got_disc = 1;
        }
    }
    assert(got_disc == 1);

    /* Host calls RESET then END; midframe must NOT emit stale PORT_SEND (129) */
    uint32_t no_args[1] = {0};
    send_wm_cmd(env, cmd_buf, 1 /* RESET */, no_args, 0);
    assert(pop_pxi_reply(env, &tag, &data));
    send_wm_cmd(env, cmd_buf, 2 /* END */, no_args, 0);
    assert(pop_pxi_reply(env, &tag, &data));

    for (uint32_t sl = 0; sl < 263u; sl++) {
        env->nds.bus.machine->sched.scanline = sl;
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            assert(rd16(rcb + 0) != 129u);
        }
    }

    free(env);
    close(sv[0]);
    close(sv[1]);
    printf("PASS: test_mkds_dlp_full_host_lifecycle\n");
}

static void test_mkds_post_dlp_ports(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    init_mock_platform(sv[0], 0x11, 0);
    test_env_t *env = alloc_test_env(0x45434d41u);

    const uint32_t cmd_buf     = 0x02100000u;
    const uint32_t status_addr = 0x02101000u;
    const uint32_t fifo7to9    = 0x02102000u;
    const uint32_t pparam      = 0x02100800u;
    const uint32_t recv_buf    = 0x02104000u;
    const uint32_t send_buf    = 0x02106000u;
    const uint32_t pkt_send    = 0x02107000u;

    uint8_t tag = 0; uint32_t data = 0;
    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
    send_wm_cmd(env, cmd_buf, 0 /* INITIALIZE */, init_args, 4);
    assert(pop_pxi_reply(env, &tag, &data));

    uint8_t *pp = env->main_ram + (pparam & 0x3fffffu);
    memset(pp, 0, 64);
    wr32(pp + 0x08, 0x25u);   /* ggid = MKDS */
    wr16(pp + 0x0C, 0x1234u); /* tgid */
    wr16(pp + 0x0E, 1u);      /* entryFlag */
    wr16(pp + 0x10, 7u);      /* maxEntry */
    wr16(pp + 0x34, 444u);    /* parentMaxSize = 444 */
    wr16(pp + 0x36, 54u);     /* childMaxSize = 54 */

    uint32_t sp_args[1] = {pparam};
    send_wm_cmd(env, cmd_buf, 7 /* SET_P_PARAM */, sp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t startp_args[1] = {0};
    send_wm_cmd(env, cmd_buf, 8 /* START_PARENT */, startp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));

    /* Client joins (aid=1) */
    uint8_t cli_mac[6]  = {0x02, 0x09, 0xbf, 0x11, 0x22, 0x33};
    uint8_t host_mac[6] = {0x02, 0x09, 0xbf, 0x00, 0x00, 0x01};
    uint8_t pkt[256];
    memset(pkt, 0, 42);
    memcpy(pkt, "PWM\x01", 4);
    pkt[4] = 2; /* PWM_MSG_JOIN_REQ */
    memcpy(pkt + 8, cli_mac, 6);
    memcpy(pkt + 14, host_mac, 6);
    wr16(pkt + 20, 0x1234u);
    wr32(pkt + 24, 0x25u);
    wr16(pkt + 36, 2u);
    inject_wire_pkt(sv[1], pkt, 42);
    for (int i = 0; i < 6; i++) {
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {}
    }

    /* StartMP with pmax=444, cmax=54 */
    uint8_t *mpreq = env->main_ram + (cmd_buf & 0x3fffffu);
    memset(mpreq, 0, 64);
    wr16(mpreq + 0x00, 14);
    wr32(mpreq + 0x04, recv_buf);
    wr32(mpreq + 0x08, 1024); /* halfwords = 2048 bytes */
    wr32(mpreq + 0x0C, send_buf);
    wr32(mpreq + 0x10, 512);
    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
    assert(pop_pxi_reply(env, &tag, &data));

    /* 1. Port 4 SET_MP_DATA (len=4) must be paced to midframe (sl == 96), not immediate */
    uint8_t *ps = env->main_ram + (pkt_send & 0x3fffffu);
    memset(ps, 0xAA, 4);
    uint32_t mp4_args[7] = {pkt_send, 4u, 0xffffu, 4u, 3u, 0x0204ce60u, 0};
    send_wm_cmd(env, cmd_buf, 15, mp4_args, 7);
    assert(pop_pxi_reply(env, &tag, &data) == 0);

    int got_port4_send = 0;
    for (uint32_t sl = 0; sl <= 96u; sl++) {
        env->nds.bus.machine->sched.scanline = sl;
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (rd16(rcb + 0) == 129u && rd16(rcb + 10) == 4u)
                got_port4_send++;
        }
    }
    assert(got_port4_send == 1);

    /* 1b. Port 1 SET_MP_DATA with childMaxSize=54 (>16, post-DLP) completes immediately */
    memset(ps, 0xBB, 64);
    uint32_t mp1_args[7] = {pkt_send, 64u, 0xffffu, 1u, 3u, 0x0204ce60u, 0};
    send_wm_cmd(env, cmd_buf, 15, mp1_args, 7);
    assert(pop_pxi_reply(env, &tag, &data));
    const uint8_t *p1cb = env->main_ram + (data & 0x3fffffu);
    assert(rd16(p1cb + 0) == 129u && rd16(p1cb + 10) == 1u);

    /* 2. Inject Client port=14 (len=36), port=4 (len=4), and port=1 (len=128).
     * All three must arrive via WM_APIID_PORT_RECV (130), NOT hijacked by MPEND_IND. */
    uint8_t ports[3] = {14u, 4u, 1u};
    uint16_t lens[3] = {36u, 4u, 128u};
    int got_recv[3] = {0, 0, 0};

    for (int k = 0; k < 3; k++) {
        memset(pkt, 0, 42 + lens[k]);
        memcpy(pkt, "PWM\x01", 4);
        pkt[4] = 6; /* PWM_MSG_PORT_DATA */
        pkt[5] = 1; /* src_aid = 1 */
        pkt[6] = ports[k];
        memcpy(pkt + 8, cli_mac, 6);
        memcpy(pkt + 14, host_mac, 6);
        wr16(pkt + 22, (uint16_t)(k * 2));
        wr16(pkt + 36, (uint16_t)(2u + lens[k]));
        wr16(pkt + 40, 0x0001u);
        pkt[42] = (uint8_t)(0xA0 + k);
        inject_wire_pkt(sv[1], pkt, (uint32_t)(42u + lens[k]));
    }

    for (uint32_t sl = 97u; sl < 200u; sl++) {
        env->nds.bus.machine->sched.scanline = sl;
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (rd16(rcb + 0) == 130u && rd16(rcb + 4) == 21u) {
                uint16_t port = rd16(rcb + 6);
                uint16_t len  = rd16(rcb + 16);
                uint32_t dptr = rd32(rcb + 12);
                const uint8_t *pdata = env->main_ram + (dptr & 0x3fffffu);
                for (int k = 0; k < 3; k++) {
                    if (port == ports[k] && len == lens[k] && pdata[0] == (uint8_t)(0xA0 + k))
                        got_recv[k] = 1;
                }
            }
        }
    }
    assert(got_recv[0] == 1 && got_recv[1] == 1 && got_recv[2] == 1);

    free(env);
    close(sv[0]);
    close(sv[1]);
    printf("PASS: test_mkds_post_dlp_ports\n");
}

static void test_host_dlp_bulk_rom_stream(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    init_mock_platform(sv[0], 0x11, 0);
    test_env_t *env = alloc_test_env(0x45434d41u);

    /* Build a mock cart ROM with an embedded .srl at offset 0x2000 */
    uint8_t *rom_buf = (uint8_t *)calloc(1, 0x8000u);
    assert(rom_buf != NULL);
    const uint32_t srl_off = 0x2000u;
    const uint32_t seg0_sz = 0x1000u;
    const uint32_t seg1_sz = 4096u;
    const uint32_t seg2_sz = 2048u;
    uint8_t *srl = rom_buf + srl_off;
    memcpy(srl, "MKDS_DLP_SRL", 12);
    memcpy(srl + 0x0C, "AMCE", 4);
    wr32(srl + 0x20, 0x1000u);
    wr32(srl + 0x24, 0x02000800u);
    wr32(srl + 0x28, 0x02000000u);
    wr32(srl + 0x2C, seg1_sz);
    wr32(srl + 0x30, 0x2000u);
    wr32(srl + 0x34, 0x02380000u);
    wr32(srl + 0x38, 0x02380000u);
    wr32(srl + 0x3C, seg2_sz);
    for (uint32_t i = 0; i < seg1_sz; i++)
        srl[0x1000u + i] = (uint8_t)((i * 7u) ^ (i >> 4));
    for (uint32_t i = 0; i < seg2_sz; i++)
        srl[0x2000u + i] = (uint8_t)(0x40u + (i & 0x1fu));

    rom_image_t rom_img;
    memset(&rom_img, 0, sizeof(rom_img));
    rom_img.data = rom_buf;
    rom_img.size = 0x8000u;
    env->cart.rom = &rom_img;

    const uint32_t cmd_buf     = 0x02100000u;
    const uint32_t status_addr = 0x02101000u;
    const uint32_t fifo7to9    = 0x02102000u;
    const uint32_t pparam      = 0x02100800u;
    const uint32_t recv_buf    = 0x02104000u;
    const uint32_t send_buf    = 0x02106000u;
    const uint32_t pkt_send    = 0x02107000u;
    uint8_t tag = 0;
    uint32_t data = 0;

    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
    send_wm_cmd(env, cmd_buf, 0, init_args, 4);
    assert(pop_pxi_reply(env, &tag, &data));

    uint8_t *pp = env->main_ram + (pparam & 0x3fffffu);
    memset(pp, 0, 64);
    wr32(pp + 0x08, 0x25u);
    wr16(pp + 0x0C, 0x1234u);
    wr16(pp + 0x0E, 1u);
    wr16(pp + 0x10, 7u);
    wr16(pp + 0x34, 510u);
    wr16(pp + 0x36, 8u);
    uint32_t sp_args[1] = {pparam};
    send_wm_cmd(env, cmd_buf, 7, sp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t startp_args[1] = {0};
    send_wm_cmd(env, cmd_buf, 8, startp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));

    uint8_t *mpreq = env->main_ram + (cmd_buf & 0x3fffffu);
    memset(mpreq, 0, 64);
    wr16(mpreq + 0x00, 14);
    wr32(mpreq + 0x04, recv_buf);
    wr32(mpreq + 0x08, 2048);
    wr32(mpreq + 0x0C, send_buf);
    wr32(mpreq + 0x10, 512);
    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
    assert(pop_pxi_reply(env, &tag, &data));

    /* Send MB_COMM_TYPE_PARENT_DL_FILEINFO (type 3) */
    uint8_t *ps = env->main_ram + (pkt_send & 0x3fffffu);
    memset(ps, 0, 510);
    ps[0] = 3u;
    wr32(ps + 1 + 0, 0x02000800u);
    wr32(ps + 1 + 4, 0x02380000u);
    wr32(ps + 1 + 12 + 0x08, seg0_sz);
    wr32(ps + 1 + 12 + 0x10 + 0x08, seg1_sz);
    wr32(ps + 1 + 12 + 0x20 + 0x08, seg2_sz);
    uint32_t mp_args[7] = {pkt_send, 65u, 0x0002u, 1u, 3u, 0x02050000u, 0};
    send_wm_cmd(env, cmd_buf, 15, mp_args, 7);

    /* Deliver PORT_SEND at sl=96 */
    for (uint32_t sl = 0; sl <= 96u; sl++) {
        env->nds.bus.machine->sched.scanline = sl;
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {}
    }

    /* Send MB_COMM_TYPE_PARENT_DATA (type 4, seqno=0) with srl header */
    memset(ps, 0, 510);
    ps[0] = 4u;
    wr16(ps + 1, 0u);
    wr16(ps + 3, 0u);
    memcpy(ps + 5, srl, 504u);
    mp_args[1] = 510u;
    send_wm_cmd(env, cmd_buf, 15, mp_args, 7);

    /* Pump 2 frames and collect PWM_MSG_BULK_STREAM packets */
    uint32_t total = seg0_sz + seg1_sz + seg2_sz;
    uint8_t *reasm = (uint8_t *)calloc(1, total);
    assert(reasm != NULL);
    uint32_t got_bytes = 0;
    int got_port_send = 0;

    for (int f = 0; f < 2; f++) {
        for (uint32_t sl = 0; sl < 263u; sl++) {
            env->nds.bus.machine->sched.scanline = sl;
            wm_hle_tick(&env->nds.bus);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (rd16(rcb + 0) == 129u)
                    got_port_send++;
            }
            wire_hdr_t wh;
            uint8_t wbuf[MAX_PKT_BYTES];
            while (recv(sv[1], &wh, sizeof(wh), MSG_DONTWAIT) == (ssize_t)sizeof(wh)) {
                assert(wh.length <= sizeof(wbuf));
                ssize_t r = recv(sv[1], wbuf, wh.length, MSG_WAITALL);
                assert(r == (ssize_t)wh.length);
                if (wh.length >= 40u + DLP_BULK_HDR_SIZE && wbuf[4] == 9u /* PWM_MSG_BULK_STREAM */) {
                    dlp_bulk_hdr_t bh;
                    dlp_bulk_read_hdr(wbuf + 40u, &bh);
                    assert(bh.kind == DLP_BULK_KIND_DLP_SEG);
                    assert(bh.total_size == total);
                    const uint8_t *body = wbuf + 40u + DLP_BULK_HDR_SIZE;
                    size_t blen = wh.length - 40u - DLP_BULK_HDR_SIZE;
                    if (bh.flags & DLP_BULK_FLAG_COMPRESSED) {
                        assert(dlp_stream_decompress(body, blen, reasm + bh.offset, bh.raw_len) == bh.raw_len);
                    } else {
                        memcpy(reasm + bh.offset, body, bh.raw_len);
                    }
                    got_bytes += bh.raw_len;
                }
            }
        }
    }

    assert(got_port_send >= 1);
    assert(got_bytes == total);
    assert(memcmp(reasm, srl, seg0_sz) == 0);
    assert(memcmp(reasm + seg0_sz, srl + 0x1000u, seg1_sz) == 0);
    assert(memcmp(reasm + seg0_sz + seg1_sz, srl + 0x2000u, seg2_sz) == 0);

    free(reasm);
    free(rom_buf);
    free(env);
    close(sv[0]);
    close(sv[1]);
    printf("PASS: test_host_dlp_bulk_rom_stream\n");
}

static void test_wbt_port4_prefetch_and_bulk_batch(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pid_t pid = fork();
    assert(pid >= 0);

    if (pid == 0) {
        /* Child process: Client aid=1 */
        close(sv[0]);
        init_mock_platform(sv[1], 0x22, 0);
        test_env_t *env = alloc_test_env(0x45434d41u);
        const uint32_t cmd_buf     = 0x02100000u;
        const uint32_t status_addr = 0x02101000u;
        const uint32_t fifo7to9    = 0x02102000u;
        const uint32_t scan_buf    = 0x02103000u;
        const uint32_t recv_buf    = 0x02104000u;
        const uint32_t send_buf    = 0x02106000u;
        const uint32_t pkt_send    = 0x02107000u;
        uint8_t tag = 0; uint32_t data = 0;

        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
        assert(pop_pxi_reply(env, &tag, &data));
        uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
        send_wm_cmd(env, cmd_buf, 0, init_args, 4);
        assert(pop_pxi_reply(env, &tag, &data));

        /* Scan for Host beacon (WM_APIID_START_SCAN = 10) */
        uint8_t *sb = env->main_ram + (cmd_buf & 0x3fffffu);
        memset(sb, 0, 256);
        wr16(sb + 0x00, 10);
        wr16(sb + 0x02, 7);
        wr32(sb + 0x04, scan_buf);
        memset(sb + 0x0A, 0xFF, 6);
        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
        int found = 0;
        for (int t = 0; t < 200 && !found; t++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (rd16(rcb + 0) == 10u && rd16(rcb + 8) == 5u)
                    found = 1;
            }
            usleep(1000);
        }
        assert(found == 1);

        /* Connect (WM_APIID_START_CONNECT = 12) */
        memset(sb, 0, 256);
        wr16(sb + 0, 12);
        wr32(sb + 4, scan_buf);
        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
        int connected = 0;
        for (int t = 0; t < 200 && !connected; t++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (rd16(rcb + 0) == 12u && rd16(rcb + 8) == 7u)
                    connected = 1;
            }
            usleep(1000);
        }
        assert(connected == 1);

        /* StartMP */
        memset(sb, 0, 64);
        wr16(sb + 0, 14);
        wr32(sb + 4, recv_buf);
        wr32(sb + 8, 2048);
        wr32(sb + 12, send_buf);
        wr32(sb + 16, 512);
        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
        assert(pop_pxi_reply(env, &tag, &data));

        /* Send ONE WBT_CMD_REQ_GET_BLOCK(id=0x10000, seq=0) on port 4 */
        uint8_t *ps = env->main_ram + (pkt_send & 0x3fffffu);
        memset(ps, 0, 12);
        ps[0] = 4u; /* WBT_CMD_REQ_GET_BLOCK */
        wr16(ps + 1, 0x0001u);
        ps[3] = 1u;
        wr32(ps + 4, 0x10000u);
        wr32(ps + 8, 0u);
        uint32_t mp4_args[7] = {pkt_send, 12u, 0x0001u, 4u, 3u, 0x0204ce60u, 0};
        send_wm_cmd(env, cmd_buf, 15, mp4_args, 7);

        /* Collect all 10 WBT_CMD_RES_GET_BLOCK(seq=0..9) packets; also send
         * a stale duplicate REQ_GET_BLOCK(seq=0) mid-stream to verify host
         * does not rewind prefetch or overshoot total_seqs. */
        uint16_t got_mask = 0;
        int sent_dup = 0;
        for (int t = 0; t < 600 && got_mask != 0x03FFu; t++) {
            env->nds.bus.machine->sched.scanline = (uint32_t)(t % 263);
            wm_hle_tick(&env->nds.bus);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (rd16(rcb + 0) == 130u && rd16(rcb + 4) == 21u && rd16(rcb + 6) == 4u) {
                    uint16_t len = rd16(rcb + 16);
                    const uint8_t *pdata = env->main_ram + (rd32(rcb + 12) & 0x3fffffu);
                    if (len == 12u + 432u && pdata[0] == 5u /* RES_GET_BLOCK */) {
                        uint32_t seq = rd32(pdata + 8);
                        assert(rd32(pdata + 4) == 0x10000u);
                        assert(seq < 10u);
                        assert(pdata[12] == (uint8_t)(0x30u + seq));
                        assert(pdata[12 + 431] == (uint8_t)(0x30u + seq));
                        got_mask |= (uint16_t)(1u << seq);
                        if (!sent_dup && seq >= 2u) {
                            sent_dup = 1;
                            send_wm_cmd(env, cmd_buf, 15, mp4_args, 7);
                        }
                    }
                }
            }
            usleep(500);
        }
        assert(got_mask == 0x03FFu);
        _exit(0);
    }

    /* Parent process: Host aid=0 */
    close(sv[1]);
    init_mock_platform(sv[0], 0x11, 0);
    test_env_t *env = alloc_test_env(0x45434d41u);
    const uint32_t cmd_buf     = 0x02100000u;
    const uint32_t status_addr = 0x02101000u;
    const uint32_t fifo7to9    = 0x02102000u;
    const uint32_t pparam      = 0x02100800u;
    const uint32_t recv_buf    = 0x02104000u;
    const uint32_t send_buf    = 0x02106000u;
    const uint32_t pkt_send    = 0x02107000u;
    uint8_t tag = 0; uint32_t data = 0;

    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
    send_wm_cmd(env, cmd_buf, 0, init_args, 4);
    assert(pop_pxi_reply(env, &tag, &data));

    uint8_t *pp = env->main_ram + (pparam & 0x3fffffu);
    memset(pp, 0, 64);
    wr32(pp + 0x08, 0x25u);
    wr16(pp + 0x0C, 0x1234u);
    wr16(pp + 0x0E, 1u);
    wr16(pp + 0x10, 7u);
    wr16(pp + 0x34, 444u);
    wr16(pp + 0x36, 54u);
    uint32_t sp_args[1] = {pparam};
    send_wm_cmd(env, cmd_buf, 7, sp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t startp_args[1] = {0};
    send_wm_cmd(env, cmd_buf, 8, startp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));

    /* Wait for client to connect */
    int cli_joined = 0;
    for (int t = 0; t < 300 && !cli_joined; t++) {
        env->nds.bus.machine->sched.scanline = (t & 1) ? 192u : 96u;
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (rd16(rcb + 0) == 8u && rd16(rcb + 8) == 7u)
                cli_joined = 1;
        }
        usleep(1000);
    }
    assert(cli_joined == 1);

    uint8_t *sb = env->main_ram + (cmd_buf & 0x3fffffu);
    memset(sb, 0, 64);
    wr16(sb + 0, 14);
    wr32(sb + 4, recv_buf);
    wr32(sb + 8, 2048);
    wr32(sb + 12, send_buf);
    wr32(sb + 16, 512);
    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
    assert(pop_pxi_reply(env, &tag, &data));

    /* Send WBT_CMD_RES_GET_BLOCKINFO(id=0x10000, size=4320) followed by
     * another blockinfo (id=0x10001, size=864) to verify multi-block caching. */
    uint8_t *ps = env->main_ram + (pkt_send & 0x3fffffu);
    memset(ps, 0, 444);
    ps[0] = 7u; /* WBT_CMD_RES_GET_BLOCKINFO */
    wr16(ps + 1, 0xffffu);
    wr32(ps + 4, 0u);
    wr32(ps + 8, 0u);
    wr32(ps + 12, 0x10000u);
    wr32(ps + 16, 4320u);
    uint32_t mp4_args[7] = {pkt_send, 20u, 0xffffu, 4u, 3u, 0x0204ce60u, 0};
    send_wm_cmd(env, cmd_buf, 15, mp4_args, 7);
    wr32(ps + 12, 0x10001u);
    wr32(ps + 16, 864u);
    send_wm_cmd(env, cmd_buf, 15, mp4_args, 7);
    /* Act as Host WBT: respond to each WBT_CMD_REQ_GET_BLOCK (real + prefetched) */
    int sent_count = 0;
    for (int t = 0; t < 600 && sent_count < 10; t++) {
        env->nds.bus.machine->sched.scanline = (uint32_t)(t % 263);
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (rd16(rcb + 0) == 130u && rd16(rcb + 4) == 21u && rd16(rcb + 6) == 4u) {
                const uint8_t *pdata = env->main_ram + (rd32(rcb + 12) & 0x3fffffu);
                if (pdata[0] == 4u /* WBT_CMD_REQ_GET_BLOCK */) {
                    uint32_t blk_id = rd32(pdata + 4);
                    uint32_t seq = rd32(pdata + 8);
                    memset(ps, (uint8_t)(0x30u + seq), 12u + 432u);
                    ps[0] = 5u; /* WBT_CMD_RES_GET_BLOCK */
                    wr16(ps + 1, 0xfffeu);
                    ps[3] = pdata[3];
                    wr32(ps + 4, blk_id);
                    wr32(ps + 8, seq);
                    mp4_args[1] = 12u + 432u;
                    send_wm_cmd(env, cmd_buf, 15, mp4_args, 7);
                    sent_count++;
                }
            }
        }
        usleep(500);
    }
    assert(sent_count == 10);

    /* Flush final batch */
    for (uint32_t sl = 0; sl < 263u; sl++) {
        env->nds.bus.machine->sched.scanline = sl;
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {}
    }

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    free(env);
    close(sv[0]);
    printf("PASS: test_wbt_port4_prefetch_and_bulk_batch\n");
}

static void test_wbt_large_block_and_metadata_fastpath(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(sv[0]);
        init_mock_platform(sv[1], 0x22, 0);
        test_env_t *env = alloc_test_env(0x45434d41u);
        const uint32_t cmd_buf     = 0x02100000u;
        const uint32_t status_addr = 0x02101000u;
        const uint32_t fifo7to9    = 0x02102000u;
        const uint32_t scan_buf    = 0x02103000u;
        const uint32_t recv_buf    = 0x02104000u;
        const uint32_t send_buf    = 0x02106000u;
        const uint32_t pkt_send    = 0x02107000u;
        uint8_t tag = 0; uint32_t data = 0;

        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
        assert(pop_pxi_reply(env, &tag, &data));
        uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
        send_wm_cmd(env, cmd_buf, 0, init_args, 4);
        assert(pop_pxi_reply(env, &tag, &data));

        uint8_t *sb = env->main_ram + (cmd_buf & 0x3fffffu);
        memset(sb, 0, 256);
        wr16(sb + 0x00, 10);
        wr16(sb + 0x02, 7);
        wr32(sb + 0x04, scan_buf);
        memset(sb + 0x0A, 0xFF, 6);
        wr16(sb + 0x10, 40);
        wr16(sb + 0x12, 192);
        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));

        int found = 0;
        for (int t = 0; t < 200 && !found; t++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (rd16(rcb + 0) == 10u && rd16(rcb + 8) == 5u)
                    found = 1;
            }
            usleep(1000);
        }
        assert(found == 1);

        memset(sb, 0, 256);
        wr16(sb + 0, 12);
        wr32(sb + 4, scan_buf);
        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
        int connected = 0;
        for (int t = 0; t < 200 && !connected; t++) {
            step_frame(env);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (rd16(rcb + 0) == 12u && rd16(rcb + 8) == 7u)
                    connected = 1;
            }
            usleep(1000);
        }
        assert(connected == 1);

        memset(sb, 0, 64);
        wr16(sb + 0, 14);
        wr32(sb + 4, recv_buf);
        wr32(sb + 8, 2048);
        wr32(sb + 12, send_buf);
        wr32(sb + 16, 512);
        wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
        assert(pop_pxi_reply(env, &tag, &data));

        /* Verify WBT_CMD_REQ_GET_BLOCKINFO completes PORT_SEND immediately (no midframe stall) */
        uint8_t *ps = env->main_ram + (pkt_send & 0x3fffffu);
        memset(ps, 0, 12);
        ps[0] = 6u; /* WBT_CMD_REQ_GET_BLOCKINFO */
        wr16(ps + 1, 0x0001u);
        ps[3] = 1u;
        wr32(ps + 4, 0u);
        wr32(ps + 8, 0u);
        uint32_t mp4_args[7] = {pkt_send, 12u, 0x0001u, 4u, 3u, 0x0204ce60u, 0};
        send_wm_cmd(env, cmd_buf, 15, mp4_args, 7);
        assert(pop_pxi_reply(env, &tag, &data));
        const uint8_t *fast_cb = env->main_ram + (data & 0x3fffffu);
        assert(rd16(fast_cb + 0) == 129u && rd16(fast_cb + 10) == 4u);

        /* Request 160-packet block (0x10000, size=69120) */
        memset(ps, 0, 12);
        ps[0] = 4u; /* WBT_CMD_REQ_GET_BLOCK */
        wr16(ps + 1, 0x0001u);
        ps[3] = 2u;
        wr32(ps + 4, 0x10000u);
        wr32(ps + 8, 0u);
        send_wm_cmd(env, cmd_buf, 15, mp4_args, 7);

        uint8_t got_seqs[160];
        memset(got_seqs, 0, sizeof(got_seqs));
        uint16_t got_count = 0;
        for (int t = 0; t < 2000 && got_count < 160u; t++) {
            env->nds.bus.machine->sched.scanline = (uint32_t)(t % 263);
            wm_hle_tick(&env->nds.bus);
            while (pop_pxi_reply(env, &tag, &data)) {
                const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
                if (rd16(rcb + 0) == 130u && rd16(rcb + 4) == 21u && rd16(rcb + 6) == 4u) {
                    uint16_t len = rd16(rcb + 16);
                    const uint8_t *pdata = env->main_ram + (rd32(rcb + 12) & 0x3fffffu);
                    if (len == 12u + 432u && pdata[0] == 5u /* RES_GET_BLOCK */) {
                        uint32_t seq = rd32(pdata + 8);
                        assert(rd32(pdata + 4) == 0x10000u);
                        assert(seq < 160u);
                        assert(pdata[12] == (uint8_t)(seq & 0xffu));
                        assert(pdata[12 + 431] == (uint8_t)((seq ^ 0x5Au) & 0xffu));
                        if (!got_seqs[seq]) {
                            got_seqs[seq] = 1;
                            got_count++;
                        }
                    }
                }
            }
            usleep(200);
        }
        assert(got_count == 160u);
        _exit(0);
    }

    close(sv[1]);
    init_mock_platform(sv[0], 0x11, 0);
    test_env_t *env = alloc_test_env(0x45434d41u);
    const uint32_t cmd_buf     = 0x02100000u;
    const uint32_t status_addr = 0x02101000u;
    const uint32_t fifo7to9    = 0x02102000u;
    const uint32_t pparam      = 0x02100800u;
    const uint32_t recv_buf    = 0x02104000u;
    const uint32_t send_buf    = 0x02106000u;
    const uint32_t pkt_send    = 0x02107000u;
    uint8_t tag = 0; uint32_t data = 0;

    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t init_args[4] = {0x02100400u, status_addr, fifo7to9, 0};
    send_wm_cmd(env, cmd_buf, 0, init_args, 4);
    assert(pop_pxi_reply(env, &tag, &data));

    uint8_t *pp = env->main_ram + (pparam & 0x3fffffu);
    memset(pp, 0, 64);
    wr32(pp + 0x08, 0x25u);
    wr16(pp + 0x0C, 0x1234u);
    wr16(pp + 0x0E, 1u);
    wr16(pp + 0x10, 7u);
    wr16(pp + 0x34, 444u);
    wr16(pp + 0x36, 54u);
    uint32_t sp_args[1] = {pparam};
    send_wm_cmd(env, cmd_buf, 7, sp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));
    uint32_t startp_args[1] = {0};
    send_wm_cmd(env, cmd_buf, 8, startp_args, 1);
    assert(pop_pxi_reply(env, &tag, &data));

    int cli_joined = 0;
    for (int t = 0; t < 300 && !cli_joined; t++) {
        env->nds.bus.machine->sched.scanline = (t & 1) ? 192u : 96u;
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (rd16(rcb + 0) == 8u && rd16(rcb + 8) == 7u)
                cli_joined = 1;
        }
        usleep(1000);
    }
    assert(cli_joined == 1);

    uint8_t *sb = env->main_ram + (cmd_buf & 0x3fffffu);
    memset(sb, 0, 64);
    wr16(sb + 0, 14);
    wr32(sb + 4, recv_buf);
    wr32(sb + 8, 2048);
    wr32(sb + 12, send_buf);
    wr32(sb + 16, 512);
    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(10, cmd_buf));
    assert(pop_pxi_reply(env, &tag, &data));

    /* Register 48 blockinfo entries (0x10000..0x1002F) to verify >32 entries do not evict 0x10000 */
    uint8_t *ps = env->main_ram + (pkt_send & 0x3fffffu);
    memset(ps, 0, 444);
    ps[0] = 7u; /* WBT_CMD_RES_GET_BLOCKINFO */
    wr16(ps + 1, 0xffffu);
    wr32(ps + 4, 0u);
    wr32(ps + 8, 0u);
    uint32_t mp4_args[7] = {pkt_send, 20u, 0xffffu, 4u, 3u, 0x0204ce60u, 0};
    for (uint32_t i = 0; i < 48u; i++) {
        wr32(ps + 12, 0x10000u + i);
        wr32(ps + 16, (i == 0u) ? (160u * 432u) : 864u);
        send_wm_cmd(env, cmd_buf, 15, mp4_args, 7);
        assert(pop_pxi_reply(env, &tag, &data)); /* RES_GET_BLOCKINFO PORT_SEND is immediate */
    }

    int sent_count = 0;
    int ticks_taken = 0;
    for (int t = 0; t < 2000 && sent_count < 160; t++) {
        ticks_taken = t + 1;
        env->nds.bus.machine->sched.scanline = (uint32_t)(t % 263);
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (rd16(rcb + 0) == 130u && rd16(rcb + 4) == 21u && rd16(rcb + 6) == 4u) {
                const uint8_t *pdata = env->main_ram + (rd32(rcb + 12) & 0x3fffffu);
                if (pdata[0] == 4u /* WBT_CMD_REQ_GET_BLOCK */) {
                    uint32_t blk_id = rd32(pdata + 4);
                    uint32_t seq = rd32(pdata + 8);
                    memset(ps, 0, 12u + 432u);
                    ps[0] = 5u; /* WBT_CMD_RES_GET_BLOCK */
                    wr16(ps + 1, 0xfffeu);
                    ps[3] = pdata[3];
                    wr32(ps + 4, blk_id);
                    wr32(ps + 8, seq);
                    ps[12] = (uint8_t)(seq & 0xffu);
                    ps[12 + 431] = (uint8_t)((seq ^ 0x5Au) & 0xffu);
                    mp4_args[1] = 12u + 432u;
                    send_wm_cmd(env, cmd_buf, 15, mp4_args, 7);
                    sent_count++;
                }
            }
        }
        usleep(200);
    }
    assert(sent_count == 160);
    assert(ticks_taken < 500); /* Zero-cooldown prefetch: ~1 packet per 2 scanlines */

    for (uint32_t sl = 0; sl < 263u; sl++) {
        env->nds.bus.machine->sched.scanline = sl;
        wm_hle_tick(&env->nds.bus);
        while (pop_pxi_reply(env, &tag, &data)) {}
    }

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    free(env);
    close(sv[0]);
    printf("PASS: test_wbt_large_block_and_metadata_fastpath\n");
}

static void test_generic_base_ootb_and_registry(void) {
    /* Non-MKDS title (A2DE / NSMB) falls back to LLE in AUTO mode,
     * and uses generic wm_ext_default when WM_HLE_MODE_ENABLED is set. */
    test_env_t *env = alloc_test_env(0x45443241u); /* A2DE */
    wm_hle_set_mode(WM_HLE_MODE_AUTO);
    assert(wm_hle_is_active(&env->nds.bus) == 0);

    wm_hle_set_mode(WM_HLE_MODE_ENABLED);
    assert(wm_hle_is_active(&env->nds.bus) == 1);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(sv[0]);
        init_mock_platform(sv[1], 0x55, 0);
        test_env_t *cenv = alloc_test_env(0x45443241u);

        uint32_t wm7 = 0x02100400u, st = 0x02101000u, f79 = 0x02102000u;
        uint32_t cmd_buf = 0x02100000u, scan_buf = 0x02103000u;
        uint32_t recv_buf = 0x02104000u, send_buf = 0x02106000u;
        wm_hle_handle_pxi_send(&cenv->nds.bus, pxi_word(15, 0x00010000u));
        uint8_t tag = 0; uint32_t data = 0;
        assert(pop_pxi_reply(cenv, &tag, &data));

        uint32_t init_args[4] = {wm7, st, f79, 0};
        send_wm_cmd(cenv, cmd_buf, 0, init_args, 4);
        assert(pop_pxi_reply(cenv, &tag, &data));

        /* Scan & connect as generic child */
        uint8_t *sc = cenv->main_ram + (cmd_buf & 0x3fffffu);
        memset(sc, 0, 64);
        wr16(sc + 0, 10);
        wr16(sc + 2, 7);
        wr32(sc + 4, scan_buf);
        memset(sc + 0x0A, 0xff, 6);
        wr16(sc + 0x10, 40);
        wr16(sc + 0x12, 192);
        wm_hle_handle_pxi_send(&cenv->nds.bus, pxi_word(10, cmd_buf));

        int connected = 0;
        for (int iter = 0; iter < 500 && !connected; iter++) {
            step_frame(cenv);
            while (pop_pxi_reply(cenv, &tag, &data)) {
                const uint8_t *cb = cenv->main_ram + (data & 0x3fffffu);
                uint16_t api = rd16(cb + 0);
                uint16_t scode = rd16(cb + 8);
                if (api == 10 && scode == 5) {
                    uint8_t *cn = cenv->main_ram + (cmd_buf & 0x3fffffu);
                    memset(cn, 0, 64);
                    wr16(cn + 0, 12);
                    wr32(cn + 4, scan_buf);
                    wm_hle_handle_pxi_send(&cenv->nds.bus, pxi_word(10, cmd_buf));
                } else if (api == 12 && scode == 7) {
                    connected = 1;
                }
            }
            usleep(200);
        }
        assert(connected);

        uint32_t mp_args[6] = {recv_buf, 0x200u, send_buf, 0x100u, 1u, 0x00010000u};
        send_wm_cmd(cenv, cmd_buf, 14, mp_args, 6);
        assert(pop_pxi_reply(cenv, &tag, &data));

        /* Generic Port 13 (KeySharing) TX -> immediate PORT_RECV from host */
        uint8_t *ks = cenv->main_ram + (0x02107000u & 0x3fffffu);
        ks[0] = 0x11; ks[1] = 0x22;
        uint32_t tx_args[7] = {0x02107000u, 2u, 0x0001u, 13u, 0u, 0u, 0u};
        send_wm_cmd(cenv, cmd_buf, 15, tx_args, 7);
        assert(pop_pxi_reply(cenv, &tag, &data));

        int got_ks = 0;
        for (int iter = 0; iter < 500 && !got_ks; iter++) {
            step_frame(cenv);
            while (pop_pxi_reply(cenv, &tag, &data)) {
                const uint8_t *cb = cenv->main_ram + (data & 0x3fffffu);
                if (rd16(cb + 0) == 130 && rd16(cb + 6) == 13)
                    got_ks = 1;
            }
            usleep(200);
        }
        assert(got_ks);

        free(cenv);
        close(sv[1]);
        _exit(0);
    }

    close(sv[1]);
    init_mock_platform(sv[0], 0x11, 0);

    uint32_t wm7 = 0x02100400u, st = 0x02101000u, f79 = 0x02102000u;
    uint32_t cmd_buf = 0x02100000u, pparam_addr = 0x02103000u;
    uint32_t recv_buf = 0x02104000u, send_buf = 0x02106000u;
    wm_hle_handle_pxi_send(&env->nds.bus, pxi_word(15, 0x00010000u));
    uint8_t tag = 0; uint32_t data = 0;
    assert(pop_pxi_reply(env, &tag, &data));

    uint32_t init_args[4] = {wm7, st, f79, 0};
    send_wm_cmd(env, cmd_buf, 0, init_args, 4);
    assert(pop_pxi_reply(env, &tag, &data));

    /* Verify generic NitroSDK commands: SET_PS_MODE (40), GET_W_COUNTER (32), SET_WEPKEY (20) */
    uint32_t ps_arg = 1u;
    send_wm_cmd(env, cmd_buf, 40, &ps_arg, 1);
    assert(pop_pxi_reply(env, &tag, &data));
    const uint8_t *cb = env->main_ram + (data & 0x3fffffu);
    assert(rd16(cb + 0) == 40u && rd16(cb + 2) == 0u);

    send_wm_cmd(env, cmd_buf, 32, NULL, 0);
    assert(pop_pxi_reply(env, &tag, &data));
    cb = env->main_ram + (data & 0x3fffffu);
    assert(rd16(cb + 0) == 32u && rd16(cb + 2) == 0u);

    send_wm_cmd(env, cmd_buf, 20, NULL, 0);
    assert(pop_pxi_reply(env, &tag, &data));
    cb = env->main_ram + (data & 0x3fffffu);
    assert(rd16(cb + 0) == 20u && rd16(cb + 2) == 0u);

    uint8_t *pp = env->main_ram + (pparam_addr & 0x3fffffu);
    memset(pp, 0, 64);
    wr32(pp + 0x08, 0x00000101u);
    wr16(pp + 0x0C, 0x2222u);
    wr16(pp + 0x0E, 1u);
    wr16(pp + 0x10, 4u);
    wr16(pp + 0x32, 7u);
    wr16(pp + 0x34, 64u);
    wr16(pp + 0x36, 16u);
    send_wm_cmd(env, cmd_buf, 7, &pparam_addr, 1);
    assert(pop_pxi_reply(env, &tag, &data));
    send_wm_cmd(env, cmd_buf, 8, NULL, 0);
    assert(pop_pxi_reply(env, &tag, &data));

    int child_joined = 0;
    for (int iter = 0; iter < 500 && !child_joined; iter++) {
        step_frame(env);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (rd16(rcb + 0) == 8 && rd16(rcb + 8) == 7)
                child_joined = 1;
        }
        usleep(200);
    }
    assert(child_joined);

    uint32_t mp_args[6] = {recv_buf, 0x200u, send_buf, 0x100u, 1u, 0x00010000u};
    send_wm_cmd(env, cmd_buf, 14, mp_args, 6);
    assert(pop_pxi_reply(env, &tag, &data));

    /* Receive generic Port 13 (KeySharing) immediately without MKDS ds[] staging,
     * and reply on Port 13. */
    int got_child_ks = 0;
    for (int iter = 0; iter < 500 && !got_child_ks; iter++) {
        step_frame(env);
        while (pop_pxi_reply(env, &tag, &data)) {
            const uint8_t *rcb = env->main_ram + (data & 0x3fffffu);
            if (rd16(rcb + 0) == 130 && rd16(rcb + 6) == 13)
                got_child_ks = 1;
        }
        usleep(200);
    }
    assert(got_child_ks);

    uint8_t *ks = env->main_ram + (0x02107000u & 0x3fffffu);
    ks[0] = 0xAA; ks[1] = 0xBB;
    uint32_t tx_args[7] = {0x02107000u, 2u, 0xffffu, 13u, 0u, 0u, 0u};
    send_wm_cmd(env, cmd_buf, 15, tx_args, 7);
    assert(pop_pxi_reply(env, &tag, &data));

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    wm_hle_set_mode(WM_HLE_MODE_AUTO);
    free(env);
    close(sv[0]);
    printf("PASS: test_generic_base_ootb_and_registry\n");
}

int main(void) {
    test_gating_mkds_vs_other_games();
    test_wvr_and_wm_lifecycle();
    test_two_process_mkds_40ms_datasharing();
    test_port12_staged_pacing_80ms_rtt();
    test_port12_client_rx_staging();
    test_port1_mb_parent_bt_pacing();
    test_mkds_dlp_full_host_lifecycle();
    test_mkds_post_dlp_ports();
    test_host_dlp_bulk_rom_stream();
    test_wbt_port4_prefetch_and_bulk_batch();
    test_wbt_large_block_and_metadata_fastpath();
    test_generic_base_ootb_and_registry();
    printf("ALL PXI WM HLE TESTS PASSED!\n");
    return 0;
}
