#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "hires_runtime.h"
#include "blob_symbols.h"
#include "core/nds_state.h"
#include "core_internals.h"
#include "memory/io_common.h"
#include "mem_access.h"
#include "seedlessds/platform.h"
#include "spi/firmware.h"
#include <stdlib.h>

#define WIFI_REG(bus, addr) ((bus)->wifi_regs + ((addr) & 0x3ffu))
/* Keep private RF/HLE state in the unused tail of the serialized Wi-Fi I/O
 * window. The extension at 0x400 is Seedless's baseband register table. */
#define WIFI_RF_STATE(bus) ((bus)->wifi_regs + 0x380u)
#define WIFI_HLE_STATE(bus) ((bus)->wifi_regs + 0x3e0u)
/* The unused gap before the HLE state holds the emulated Wi-Fi millisecond
 * timer accumulator. */
#define WIFI_HLE_TIMER_STATE(bus) ((bus)->wifi_regs + 0x3c0u)
#define WIFI_HLE_US_COUNTER(bus) ((bus)->wifi_regs + 0x3c8u)
#define WIFI_HLE_US_FRACTION(bus) ((bus)->wifi_regs + 0x3d0u)
#define WIFI_HLE_STARTUP_TIMER(bus) ((bus)->wifi_regs + 0x3d8u)
#define WIFI_SCHED_CYCLES_PER_SEC UINT64_C(67027964)
#define WIFI_TICK_MIN_CYCLES UINT64_C(67028)  /* 1000 us at 67.027964 MHz */
#define WIFI_MP_FRAME_US 16715u
#define WIFI_MP_FRAME_MARGIN_US 2000u
#define WIFI_MP_REPLY_WINDOW_US 4000u
#define WIFI_BEACON_MS_CYCLES UINT64_C(68637) /* 1024 us at 67.027964 MHz */
static const uint8_t ap_mac[6] = { 0x00, 0xf0, 0x77, 0x77, 0x77, 0x77 };
static void wifi_ap_management(bus_t *bus, const uint8_t *packet, size_t packet_len);
static uint16_t wifi_rd16(const uint8_t *p);
static uint64_t wifi_rd64(const uint8_t *p);
static void wifi_raise(bus_t *bus, uint16_t flags);
static void wifi_set_rf_status(bus_t *bus, uint16_t status);
static unsigned wifi_preamble_length(bus_t *bus);

enum {
    WIFI_EXP_PREFETCH_REPLY = 1u << 1,
    WIFI_EXP_ADAPTIVE_4MS = 1u << 2,
    WIFI_EXP_ADAPTIVE_8MS = 1u << 3,
    WIFI_EXP_HYBRID_PACER = 1u << 4,
    WIFI_EXP_RADIO_TRACE = 1u << 5
};

static unsigned wifi_exp_mask = 0u;
static int wifi_exp_mask_set;

void wifi_hle_set_experiments(unsigned mask)
{
    wifi_exp_mask = mask;
    wifi_exp_mask_set = 1;
}

static unsigned wifi_hle_get_experiments(void)
{
    if (!wifi_exp_mask_set) {
        const char *env = getenv("SEEDLESS_WIFI_EXPERIMENTS");
        if (env && *env) {
            char *end = NULL;
            unsigned long parsed = strtoul(env, &end, 0);
            if (end && *end == '\0')
                wifi_exp_mask = (unsigned)parsed;
        }
        wifi_exp_mask_set = 1;
    }
    return wifi_exp_mask;
}

/* Management frames use the regular receive engine. Keep one frame in flight
 * and advance it at the DS radio's halfword transfer rate from the scanline
 * scheduler. This gives the ARM7 a chance to observe RFSTATUS=RX and IRQ6
 * before the final IRQ0, instead of completing both in one HLE call. */
static struct {
    uint8_t packet[8192];
    uint16_t length;
    uint16_t flags;
    uint16_t address;
    uint16_t offset;
    uint64_t cycle_fraction;
    unsigned active;
} wifi_rx_transfer;

static struct {
    uint64_t us_compare;
    uint64_t us_timestamp;
    uint64_t next_sync;
    uint64_t client_poll_until;
    uint64_t client_reply_irq_at;
    uint64_t last_client_cmd_ts;
    uint64_t last_mp_success;
    uint64_t us_fraction;
    uint32_t mp_command_airtime;
    uint64_t mp_timeout_at;
    uint32_t cmd_counter;
    uint32_t client_sync_timeouts;
    uint16_t random;
    uint16_t mp_unavailable;
    uint8_t association_aid;
    uint8_t aid_configured;
    uint8_t client_used_slot;
    uint8_t client_steady_60hz;
    uint8_t block_beacon_irq14;
    uint8_t is_mp_client;
    uint8_t is_mp_host;
    uint8_t mp_frame_paced;
    uint8_t trace_count;
    uint8_t mp_child_mac[16][6];
} wifi_hle_ext;

static struct {
    uint8_t data[8192];
    uint64_t timestamp;
    uint64_t reply_wait_until;
    nds_wireless_rx_kind_t kind;
    int bytes;
} wifi_mp_host_packet;

int wifi_hle_mp_busy(void)
{
    return wifi_mp_host_packet.bytes > 0;
}

static void wifi_leave_mp_client(void)
{
    wifi_hle_ext.is_mp_client = 0;
    wifi_hle_ext.association_aid = 0;
    wifi_hle_ext.aid_configured = 0;
    wifi_hle_ext.client_used_slot = 0;
    wifi_hle_ext.client_steady_60hz = 0;
    wifi_hle_ext.last_client_cmd_ts = 0;
    wifi_hle_ext.next_sync = 0;
    wifi_hle_ext.client_poll_until = 0;
    wifi_hle_ext.client_reply_irq_at = 0;
    wifi_hle_ext.client_sync_timeouts = 0;
    wifi_hle_ext.trace_count = 0;
    wifi_mp_host_packet.bytes = 0;
    wifi_mp_host_packet.reply_wait_until = 0;
}

static void wifi_notify_mp_host(void)
{
    const nds_platform_network_t *net = &nds_platform_default()->network;

    if (net->wireless_mp_host)
        net->wireless_mp_host(nds_platform_default()->user,
            wifi_hle_ext.is_mp_host);
}

static struct {
    uint64_t tx;
    uint64_t tx_beacon;
    uint64_t tx_adapter_ok;
    uint64_t tx_adapter_fail;
    uint64_t beacon_due;
    uint64_t rx_net;
    uint64_t rx_channel_remap;
    uint64_t rx_beacon;
    uint64_t rx_accept;
    uint64_t tx_auth;
    uint64_t tx_assoc_req;
    uint64_t tx_assoc_resp;
    uint64_t rx_auth;
    uint64_t rx_assoc_req;
    uint64_t rx_assoc_resp;
    uint64_t rx_post_beacon_extend;
    uint64_t tx_mp_command;
    uint64_t rx_mp_command;
    uint64_t tx_mp_reply;
    uint64_t tx_mp_reply_empty;
    uint64_t tx_mp_reply_unavail;
    uint64_t rx_mp_reply;
    uint64_t mp_client_ack_wait;
    uint64_t mp_client_ack_timeout;
    uint64_t reply_wait_hit;
    uint64_t reply_wait_miss;
    uint64_t cmd_defer;
    uint64_t local_ack_hits;
    uint64_t prefetch_hits;
    uint64_t drop_off;
    uint64_t drop_bad;
    uint64_t drop_channel;
    uint64_t drop_filter;
    uint64_t drop_ring;
    uint64_t guest_rx_fifo_reads;
    uint64_t guest_rx_addr_writes;
    uint64_t guest_if_clears;
    uint64_t guest_ie_writes;
    uint64_t guest_wifi_ram_reads;
    uint64_t guest_if_reads;
    uint64_t guest_rx_cursor_reads;
    uint64_t guest_cmd_count_writes;
    uint64_t guest_aid_writes;
    uint64_t reply_arm_writes;
    uint64_t reply_promotes;
    uint64_t reply_resets;
    uint16_t guest_aid_last;
    uint16_t guest_aid_full_last;
    uint16_t guest_w006;
    uint16_t guest_w030;
    uint16_t guest_w038;
    uint16_t guest_w080;
    uint16_t guest_w08c;
    uint16_t guest_w11c;
    uint64_t last_frame;
    unsigned last_channel;
    unsigned channel_changes;
    uint16_t last_cmd_len;
} wifi_diag;

static void wifi_diag_count_management(const uint8_t *frame, int transmit)
{
    uint16_t fc = wifi_rd16(frame);
    uint64_t *auth, *assoc_req, *assoc_resp;

    if (((fc >> 2) & 3u) != 0u)
        return;
    auth = transmit ? &wifi_diag.tx_auth : &wifi_diag.rx_auth;
    assoc_req = transmit ? &wifi_diag.tx_assoc_req : &wifi_diag.rx_assoc_req;
    assoc_resp = transmit ? &wifi_diag.tx_assoc_resp : &wifi_diag.rx_assoc_resp;
    switch ((fc >> 4) & 15u) {
    case 0: (*assoc_req)++; break;
    case 1: (*assoc_resp)++; break;
    case 11: (*auth)++; break;
    default: break;
    }
}

static void wifi_diag_log(bus_t *bus, unsigned channel)
{
    const nds_platform_t *platform = nds_platform_default();
    uint64_t frame = bus->machine ? bus->machine->sched.frame : 0;
    char message[512];

    if (!platform->log || frame < wifi_diag.last_frame + 120u)
        return;
    wifi_diag.last_frame = frame;
    snprintf(message, sizeof(message),
        "SeedlessDS: wifi HLE ch=%u changes=%u tx=%llu beacon_tx=%llu beacon_due=%llu adapter(ok=%llu fail=%llu) rx_net=%llu ch_remap=%llu beacon_rx=%llu accepted=%llu drop(off=%llu bad=%llu channel=%llu filter=%llu ring=%llu) ring=%04x/%04x filter=%04x guest_rx(fifo=%llu addr=%llu ifclr=%llu iew=%llu ram=%llu ifrd=%llu cursor=%llu)",
        channel, wifi_diag.channel_changes,
        (unsigned long long)wifi_diag.tx,
        (unsigned long long)wifi_diag.tx_beacon,
        (unsigned long long)wifi_diag.beacon_due,
        (unsigned long long)wifi_diag.tx_adapter_ok,
        (unsigned long long)wifi_diag.tx_adapter_fail,
        (unsigned long long)wifi_diag.rx_net,
        (unsigned long long)wifi_diag.rx_channel_remap,
        (unsigned long long)wifi_diag.rx_beacon,
        (unsigned long long)wifi_diag.rx_accept,
        (unsigned long long)wifi_diag.drop_off,
        (unsigned long long)wifi_diag.drop_bad,
        (unsigned long long)wifi_diag.drop_channel,
        (unsigned long long)wifi_diag.drop_filter,
        (unsigned long long)wifi_diag.drop_ring,
        wifi_rd16(WIFI_REG(bus, 0x050)), wifi_rd16(WIFI_REG(bus, 0x052)),
        wifi_rd16(WIFI_REG(bus, 0x0d0)),
        (unsigned long long)wifi_diag.guest_rx_fifo_reads,
        (unsigned long long)wifi_diag.guest_rx_addr_writes,
        (unsigned long long)wifi_diag.guest_if_clears,
        (unsigned long long)wifi_diag.guest_ie_writes,
        (unsigned long long)wifi_diag.guest_wifi_ram_reads,
        (unsigned long long)wifi_diag.guest_if_reads,
        (unsigned long long)wifi_diag.guest_rx_cursor_reads);
    platform->log(platform->user, NDS_LOG_INFO, message);
    snprintf(message, sizeof(message),
        "SeedlessDS: wifi clock us=%llu enabled=%u if=%04x ie=%04x rx_cursor=%04x read_addr=%04x count=%04x rf=%u trx=%u pwr=%04x mp_host=%u w(006=%04x 030=%04x 038=%04x 080=%04x 08c=%04x 11c=%04x)",
        (unsigned long long)wifi_rd64(WIFI_HLE_US_COUNTER(bus)),
        wifi_rd16(WIFI_REG(bus, 0x0e8)) & 1u,
        wifi_rd16(WIFI_REG(bus, 0x010)), wifi_rd16(WIFI_REG(bus, 0x012)),
        wifi_rd16(WIFI_REG(bus, 0x054)), wifi_rd16(WIFI_REG(bus, 0x058)),
        wifi_rd16(WIFI_REG(bus, 0x05c)),
        wifi_rd16(WIFI_REG(bus, 0x214)),
        wifi_rd16(WIFI_REG(bus, 0x034)),
        wifi_rd16(WIFI_REG(bus, 0x03c)),
        wifi_hle_ext.is_mp_host,
        wifi_diag.guest_w006, wifi_diag.guest_w030, wifi_diag.guest_w038,
        wifi_diag.guest_w080, wifi_diag.guest_w08c, wifi_diag.guest_w11c);
    platform->log(platform->user, NDS_LOG_INFO, message);
    snprintf(message, sizeof(message),
        "SeedlessDS: wifi handshake mgmt(tx auth=%llu assoc=%llu/%llu rx auth=%llu assoc=%llu/%llu post_beacon_ext=%llu) mp(cmd=%llu/%llu reply=%llu/%llu empty=%llu unavail=%llu ack_wait=%llu timeout=%llu wait=%llu/%llu defer=%llu lack=%llu pref=%llu cmd_len=%u) exp=0x%x aid=%u assoc_aid=%u last_aid=%u/%u slots=%04x/%04x arm=%llu prom=%llu rst=%llu pending=%04x active=%u mp_client=%u cmd_cnt_wr=%llu aid_wr=%llu",
        (unsigned long long)wifi_diag.tx_auth,
        (unsigned long long)wifi_diag.tx_assoc_req,
        (unsigned long long)wifi_diag.tx_assoc_resp,
        (unsigned long long)wifi_diag.rx_auth,
        (unsigned long long)wifi_diag.rx_assoc_req,
        (unsigned long long)wifi_diag.rx_assoc_resp,
        (unsigned long long)wifi_diag.rx_post_beacon_extend,
        (unsigned long long)wifi_diag.tx_mp_command,
        (unsigned long long)wifi_diag.rx_mp_command,
        (unsigned long long)wifi_diag.tx_mp_reply,
        (unsigned long long)wifi_diag.rx_mp_reply,
        (unsigned long long)wifi_diag.tx_mp_reply_empty,
        (unsigned long long)wifi_diag.tx_mp_reply_unavail,
        (unsigned long long)wifi_diag.mp_client_ack_wait,
        (unsigned long long)wifi_diag.mp_client_ack_timeout,
        (unsigned long long)wifi_diag.reply_wait_hit,
        (unsigned long long)wifi_diag.reply_wait_miss,
        (unsigned long long)wifi_diag.cmd_defer,
        (unsigned long long)wifi_diag.local_ack_hits,
        (unsigned long long)wifi_diag.prefetch_hits,
        wifi_diag.last_cmd_len,
        wifi_hle_get_experiments(),
        wifi_rd16(WIFI_REG(bus, 0x028)) & 0x0fu,
        wifi_hle_ext.association_aid,
        wifi_diag.guest_aid_last, wifi_diag.guest_aid_full_last,
        wifi_rd16(WIFI_REG(bus, 0x094)), wifi_rd16(WIFI_REG(bus, 0x098)),
        (unsigned long long)wifi_diag.reply_arm_writes,
        (unsigned long long)wifi_diag.reply_promotes,
        (unsigned long long)wifi_diag.reply_resets,
        wifi_rd16(WIFI_HLE_STATE(bus) + 28u), WIFI_HLE_STATE(bus)[1],
        wifi_hle_ext.is_mp_client,
        (unsigned long long)wifi_diag.guest_cmd_count_writes,
        (unsigned long long)wifi_diag.guest_aid_writes);
    platform->log(platform->user, NDS_LOG_INFO, message);
    if (wifi_hle_get_experiments() & WIFI_EXP_RADIO_TRACE) {
        const nds_platform_network_t *net = &nds_platform_default()->network;
        int adaptive = net->wireless_adaptive_pacing &&
            net->wireless_adaptive_pacing(nds_platform_default()->user);
        snprintf(message, sizeof(message),
            "SeedlessDS: wifi regs slot90=%04x slot94=%04x slot98=%04x cmdcnt=%u txreq=%04x if=%04x ie=%04x rf=%u steady=%u adapt=%d exp=0x%x us=%llu",
            wifi_rd16(WIFI_REG(bus, 0x090)),
            wifi_rd16(WIFI_REG(bus, 0x094)),
            wifi_rd16(WIFI_REG(bus, 0x098)),
            wifi_hle_ext.cmd_counter,
            wifi_rd16(WIFI_REG(bus, 0x0b0)),
            wifi_rd16(WIFI_REG(bus, 0x010)),
            wifi_rd16(WIFI_REG(bus, 0x012)),
            wifi_rd16(WIFI_REG(bus, 0x214)),
            wifi_hle_ext.client_steady_60hz,
            adaptive,
            wifi_hle_get_experiments(),
            (unsigned long long)wifi_hle_ext.us_timestamp);
        platform->log(platform->user, NDS_LOG_INFO, message);
    }
    wifi_diag.tx = wifi_diag.tx_beacon = wifi_diag.beacon_due = 0;
    wifi_diag.tx_adapter_ok = wifi_diag.tx_adapter_fail = 0;
    wifi_diag.rx_net = wifi_diag.rx_beacon = wifi_diag.rx_accept = 0;
    wifi_diag.rx_channel_remap = 0;
    wifi_diag.tx_auth = wifi_diag.tx_assoc_req = wifi_diag.tx_assoc_resp = 0;
    wifi_diag.rx_auth = wifi_diag.rx_assoc_req = wifi_diag.rx_assoc_resp = 0;
    wifi_diag.rx_post_beacon_extend = 0;
    wifi_diag.tx_mp_command = wifi_diag.rx_mp_command = 0;
    wifi_diag.tx_mp_reply = wifi_diag.tx_mp_reply_empty =
        wifi_diag.tx_mp_reply_unavail = wifi_diag.rx_mp_reply = 0;
    wifi_diag.mp_client_ack_wait = wifi_diag.mp_client_ack_timeout = 0;
    wifi_diag.reply_wait_hit = wifi_diag.reply_wait_miss = 0;
    wifi_diag.cmd_defer = 0;
    wifi_diag.local_ack_hits = wifi_diag.prefetch_hits = 0;
    wifi_diag.drop_off = wifi_diag.drop_bad = wifi_diag.drop_channel = 0;
    wifi_diag.drop_filter = wifi_diag.drop_ring = 0;
    wifi_diag.guest_rx_fifo_reads = 0;
    wifi_diag.guest_rx_addr_writes = 0;
    wifi_diag.guest_if_clears = 0;
    wifi_diag.guest_ie_writes = 0;
    wifi_diag.guest_wifi_ram_reads = 0;
    wifi_diag.guest_if_reads = 0;
    wifi_diag.guest_rx_cursor_reads = 0;
    wifi_diag.guest_cmd_count_writes = 0;
    wifi_diag.guest_aid_writes = 0;
    wifi_diag.reply_arm_writes = 0;
    wifi_diag.reply_promotes = 0;
    wifi_diag.reply_resets = 0;
}

static uint16_t wifi_rd16(const uint8_t *p)
{
    uint16_t value;
    memcpy(&value, p, sizeof(value));
    return value;
}

static void wifi_wr16(uint8_t *p, uint16_t value)
{
    memcpy(p, &value, sizeof(value));
}

static uint64_t wifi_rd64(const uint8_t *p)
{
    uint64_t value;
    memcpy(&value, p, sizeof(value));
    return value;
}

static void wifi_wr64(uint8_t *p, uint64_t value)
{
    memcpy(p, &value, sizeof(value));
}

static uint8_t *wifi_hle_state(bus_t *bus)
{
    return WIFI_HLE_STATE(bus);
}

static uint16_t wifi_rx_advance(bus_t *bus, uint16_t address, unsigned bytes)
{
    uint16_t begin = wifi_rd16(WIFI_REG(bus, 0x050)) & 0x1ffeu;
    uint16_t end = wifi_rd16(WIFI_REG(bus, 0x052)) & 0x1ffeu;
    for (unsigned i = 0; i < bytes; i += 2u) {
        address = (uint16_t)((address + 2u) & 0x1ffeu);
        if (address == end)
            address = begin;
    }
    return address;
}

static uint16_t wifi_rx_start(bus_t *bus, const uint8_t *packet,
                              size_t bytes, uint16_t flags)
{
    uint16_t cursor, address, length;
    uint8_t *ram = bus->arm7_io_scratch;

    if (wifi_rx_transfer.active || bytes > sizeof(wifi_rx_transfer.packet))
        return 0;
    cursor = (uint16_t)((wifi_rd16(WIFI_REG(bus, 0x054)) << 1) & 0x1ffeu);
    address = wifi_rx_advance(bus, cursor, 12u);
    length = wifi_rd16(packet + 10u);

    memcpy(wifi_rx_transfer.packet, packet, bytes);
    wifi_rx_transfer.length = length;
    wifi_rx_transfer.flags = flags;
    wifi_rx_transfer.address = address;
    wifi_rx_transfer.offset = 0;
    wifi_rx_transfer.cycle_fraction = 0;
    wifi_rx_transfer.active = 1;

    /* melonDS StartRX points RXTXADDR past the 12-byte radio header, raises
     * IRQ6, and leaves the transceiver in state 6 until FinishRX. */
    address = cursor;
    wifi_wr16(ram + address, flags);
    address = wifi_rx_advance(bus, address, 2u);
    wifi_wr16(ram + address, 0x0040u);
    address = wifi_rx_advance(bus, address, 4u);
    /* The transport TX header stores rate in byte 8 and RF channel in byte 9.
     * The guest RX header stores only the 16-bit rate field. */
    wifi_wr16(ram + address, packet[8]);
    address = wifi_rx_advance(bus, address, 2u);
    wifi_wr16(ram + address, length);
    address = wifi_rx_advance(bus, address, 2u);
    wifi_wr16(ram + address, 0x4080u);
    wifi_wr16(WIFI_REG(bus, 0x268), wifi_rx_transfer.address >> 1);
    wifi_raise(bus, 1u << 6);
    wifi_set_rf_status(bus, 6u);
    return flags;
}

static void wifi_rx_finish(bus_t *bus)
{
    uint16_t address;
    const uint8_t *packet = wifi_rx_transfer.packet;
    uint16_t length = wifi_rx_transfer.length;
    uint16_t flags = wifi_rx_transfer.flags;

    address = wifi_rx_transfer.address;
    if (address & 2u)
        address = wifi_rx_advance(bus, address, 2u);
    wifi_wr16(WIFI_REG(bus, 0x268), address >> 1);
    wifi_rx_transfer.active = 0;
    if (!wifi_hle_state(bus)[1]) {
        if (wifi_rd16(WIFI_REG(bus, 0x03c)) & 0x0200u) {
            wifi_wr16(WIFI_REG(bus, 0x034), 0u);
            wifi_set_rf_status(bus, 9u);
        } else {
            wifi_set_rf_status(bus, 1u);
        }
    }
    wifi_wr16(WIFI_REG(bus, 0x054), (uint16_t)((address & ~3u) >> 1));
    wifi_raise(bus, 1u);

    wifi_diag.rx_accept++;
    if ((wifi_rd16(packet + 12u) & 0x00fcu) == 0x0080u)
        wifi_diag.rx_beacon++;
    if ((flags & 0x800fu) == 0x8001u) {
        uint64_t beacon_time;
        uint32_t frame_time = (uint32_t)length *
            ((packet[8] == 0x14u) ? 4u : 8u);
        frame_time = frame_time >= 76u ? frame_time - 76u : 0u;
        memcpy(&beacon_time, packet + 12u + 24u, sizeof(beacon_time));
        beacon_time += frame_time;
        wifi_wr64(WIFI_HLE_US_COUNTER(bus), beacon_time);
        wifi_wr64(WIFI_HLE_US_FRACTION(bus), 0);
        wifi_wr64(WIFI_REG(bus, 0x0f8), beacon_time);
    }
}

static void wifi_rx_progress(bus_t *bus, uint64_t elapsed_cycles)
{
    uint64_t cycles_per_halfword;
    uint8_t *ram = bus->arm7_io_scratch;

    if (!wifi_rx_transfer.active)
        return;
    cycles_per_halfword = WIFI_SCHED_CYCLES_PER_SEC *
        ((wifi_rx_transfer.packet[8] == 0x14u) ? 8u : 16u);
    wifi_rx_transfer.cycle_fraction += elapsed_cycles * UINT64_C(1000000);
    while (wifi_rx_transfer.offset < wifi_rx_transfer.length &&
           wifi_rx_transfer.cycle_fraction >= cycles_per_halfword) {
        uint16_t word = wifi_rx_transfer.packet[12u +
            wifi_rx_transfer.offset];
        if (wifi_rx_transfer.offset + 1u < wifi_rx_transfer.length)
            word |= (uint16_t)wifi_rx_transfer.packet[13u +
                wifi_rx_transfer.offset] << 8;
        wifi_wr16(ram + wifi_rx_transfer.address, word);
        wifi_rx_transfer.address = wifi_rx_advance(bus,
            wifi_rx_transfer.address, 2u);
        wifi_rx_transfer.offset = (uint16_t)(wifi_rx_transfer.offset + 2u);
        wifi_rx_transfer.cycle_fraction -= cycles_per_halfword;
        wifi_wr16(WIFI_REG(bus, 0x268), wifi_rx_transfer.address >> 1);
    }
    if (wifi_rx_transfer.offset >= wifi_rx_transfer.length)
        wifi_rx_finish(bus);
}

static int wifi_bb_readonly(unsigned id)
{
    return id == 0x00u || (id >= 0x0du && id <= 0x12u) ||
           (id >= 0x16u && id <= 0x1au) || id == 0x27u || id == 0x4du ||
           (id >= 0x5du && id <= 0x61u) || id == 0x64u || id == 0x66u ||
           id >= 0x69u;
}

static uint32_t wifi_rf_read(bus_t *bus, unsigned id)
{
    const uint8_t *fw = bus->firmware_image;
    uint8_t *rf = WIFI_RF_STATE(bus);
    if (id >= (fw[0x40] == 3u ? 64u : 32u))
        return 0;
    if (fw[0x40] == 3u)
        return rf[id];
    return (uint32_t)rf[id * 3u] |
           ((uint32_t)rf[id * 3u + 1u] << 8) |
           ((uint32_t)rf[id * 3u + 2u] << 16);
}

static void wifi_rf_write(bus_t *bus, unsigned id, uint32_t value)
{
    uint8_t *rf = WIFI_RF_STATE(bus);
    if (id >= (bus->firmware_image[0x40] == 3u ? 64u : 32u))
        return;
    if (bus->firmware_image[0x40] == 3u) {
        rf[id] = (uint8_t)value;
    } else {
        rf[id * 3u] = (uint8_t)value;
        rf[id * 3u + 1u] = (uint8_t)(value >> 8);
        rf[id * 3u + 2u] = (uint8_t)(value >> 16);
    }
}

static unsigned wifi_current_channel(bus_t *bus)
{
    const uint8_t *fw = bus->firmware_image;
    uint32_t rf0, rf1;
    /* RFChipType is at 0x40 in FirmwareHeader. 0x3c is the enabled-channel
     * mask, whose low byte is commonly 0xFE and must not select the RF layout. */
    if (fw[0x40] == 3u) {
        unsigned index0 = fw[0x116];
        unsigned index1 = fw[0x125];
        rf0 = wifi_rf_read(bus, index0);
        rf1 = wifi_rf_read(bus, index1);
        for (unsigned channel = 0; channel < 14; channel++)
            if (rf0 == fw[0x117 + channel] && rf1 == fw[0x126 + channel])
                return channel + 1u;
    } else {
        /* FirmwareHeader::Type2Config.InitialRF56Values starts at 0xF2. */
        const uint8_t *rf56 = fw + 0x0f2;
        unsigned index0 = rf56[2] >> 2;
        unsigned index1 = rf56[5] >> 2;
        rf0 = wifi_rf_read(bus, index0);
        rf1 = wifi_rf_read(bus, index1);
        for (unsigned channel = 0; channel < 14; channel++) {
            const uint8_t *entry = rf56 + channel * 6u;
            uint32_t value0 = entry[0] | ((uint32_t)entry[1] << 8) |
                              ((uint32_t)(entry[2] & 3u) << 16);
            uint32_t value1 = entry[3] | ((uint32_t)entry[4] << 8) |
                              ((uint32_t)(entry[5] & 3u) << 16);
            if (rf0 == value0 && rf1 == value1)
                return channel + 1u;
        }
    }
    return 0;
}

/* Libretro transports carry DS radio frames between peers without an actual
 * RF channel. melonDS tracks the channel from the firmware RF registers; if
 * this HLE does not recognize the firmware's register pair, use one stable
 * virtual channel so discovery and multiplayer frames still have a medium.
 * Receive paths remap this transport metadata to the local tuning channel. */
static unsigned wifi_transport_channel(bus_t *bus)
{
    unsigned channel = wifi_current_channel(bus);
    return channel ? channel : 6u;
}

static void wifi_notify_irq(bus_t *bus, uint16_t old_enabled)
{
    uint16_t pending = wifi_rd16(WIFI_REG(bus, 0x010));
    uint16_t enabled = wifi_rd16(WIFI_REG(bus, 0x012));
    arm_t *cpu;
    if (old_enabled || !(pending & enabled))
        return;
    bus->io_mirror[1].irq.if_pending |= 1u << 24;
    cpu = bus->arm7_pagetable->cpu;
    if (!((uint8_t)cpu->halt_flags & 6u) &&
        bus->io_mirror[1].irq.ime &&
        (bus->io_mirror[1].irq.ie & (1u << 24))) {
        cpu->irq_pending |= 1u << 24;
        cpu->wake_flags |= 2u;
    }
}

static void wifi_raise(bus_t *bus, uint16_t flags)
{
    uint16_t pending = wifi_rd16(WIFI_REG(bus, 0x010));
    uint16_t enabled = wifi_rd16(WIFI_REG(bus, 0x012));
    uint16_t old_enabled = pending & enabled;
    pending |= flags;
    wifi_wr16(WIFI_REG(bus, 0x010), pending);
    /* melonDS's CheckIRQ only asserts the ARM7 Wi-Fi line on a zero-to-nonzero
     * W_IF & W_IE transition. */
    wifi_notify_irq(bus, old_enabled);
}

static void wifi_set_rf_status(bus_t *bus, uint16_t status)
{
    static const uint16_t pins[10] = {
        0x0004u, 0x0084u, 0, 0x0046u, 0, 0x0084u,
        0x0087u, 0, 0x0046u, 0x0004u
    };
    if (status >= sizeof(pins) / sizeof(pins[0]))
        return;
    wifi_wr16(WIFI_REG(bus, 0x214), status);
    wifi_wr16(WIFI_REG(bus, 0x19c), pins[status]);
}

static int wifi_com_active(bus_t *bus)
{
    uint16_t status = wifi_rd16(WIFI_REG(bus, 0x214));
    return wifi_hle_state(bus)[1] || (status >= 2u && status <= 8u);
}

/* Mirror melonDS's guest-visible W_TRXPower/W_PowerState transitions while
 * leaving its scheduler and transport APIs out of the core. */
static void wifi_update_power_status(bus_t *bus, int power)
{
    uint16_t trx = wifi_rd16(WIFI_REG(bus, 0x034));
    uint16_t state = wifi_rd16(WIFI_REG(bus, 0x03c));
    uint16_t mode_reset = wifi_rd16(WIFI_REG(bus, 0x004));
    uint16_t force = wifi_rd16(WIFI_REG(bus, 0x040));
    uint16_t power_down = wifi_rd16(WIFI_REG(bus, 0x048));
    int current = (trx == 1u ? 1 : 0) | (!(state & 0x0200u) ? 2 : 0);
    int requested = current;

    if (force & 0x8000u) {
        requested = (force & 1u) ? 0 : 3;
    } else if (!(mode_reset & 1u)) {
        requested = 0;
    } else {
        if (power == 0) {
            if ((state & 0x0202u) == 0x0202u)
                power = 1;
            else if ((state & 0x0201u) == 1u)
                power = -1;
        }
        if (power == -1 && (power_down & 1u))
            power = 0;
        if (power == 1)
            requested = 3;
        else if (power == -1)
            requested = power_down ? 3 : 0;
        else if (power_down & 2u)
            requested = 3;
    }

    if (requested == current && trx != 2u)
        return;

    if (requested & 1) {
        if (!(current & 1)) {
            wifi_wr16(WIFI_REG(bus, 0x034), 1u);
            wifi_set_rf_status(bus, 1u);
        }
    } else {
        wifi_wr16(WIFI_REG(bus, 0x034), 2u);
        if (!wifi_com_active(bus)) {
            wifi_wr16(WIFI_REG(bus, 0x034), 0u);
            wifi_set_rf_status(bus, 9u);
        }
    }

    if (requested & 2) {
        state = wifi_rd16(WIFI_REG(bus, 0x03c)) | 0x0100u;
        wifi_wr16(WIFI_REG(bus, 0x03c), state);
        int32_t startup_remaining;
        memcpy(&startup_remaining, WIFI_HLE_STARTUP_TIMER(bus),
               sizeof(startup_remaining));
        if (!(current & 2) && startup_remaining == 0) {
            int32_t startup_us = -2048;
            memcpy(WIFI_HLE_STARTUP_TIMER(bus), &startup_us,
                   sizeof(startup_us));
            wifi_raise(bus, 1u << 11);
        }
    } else {
        state = wifi_rd16(WIFI_REG(bus, 0x03c));
        state &= (uint16_t)~0x0101u;
        state |= 0x0200u;
        wifi_wr16(WIFI_REG(bus, 0x03c), state);
        memset(WIFI_HLE_STARTUP_TIMER(bus), 0, sizeof(int32_t));
    }
}

static void wifi_power_tick(bus_t *bus, uint64_t elapsed_cycles)
{
    int32_t remaining;
    uint64_t elapsed_us = elapsed_cycles * UINT64_C(1000000) /
                          WIFI_SCHED_CYCLES_PER_SEC;
    uint8_t *timer = WIFI_HLE_STARTUP_TIMER(bus);
    memcpy(&remaining, timer, sizeof(remaining));
    if (remaining >= 0)
        return;
    if (elapsed_us >= (uint64_t)(-(int64_t)remaining))
        remaining = 0;
    else
        remaining += (int32_t)elapsed_us;
    memcpy(timer, &remaining, sizeof(remaining));
    if (remaining == 0) {
        wifi_wr16(WIFI_REG(bus, 0x03c), 0u);
        wifi_set_rf_status(bus, 1u);
        wifi_update_power_status(bus, 0);
    }
}

static uint32_t wifi_mp_command_airtime(const uint8_t *packet)
{
    uint16_t client_time = wifi_rd16(packet + 36u);
    uint16_t client_mask = wifi_rd16(packet + 38u) & 0xfffeu;
    uint32_t frame_time = (uint32_t)wifi_rd16(packet + 10u) *
        (packet[8] == 0x14u ? 4u : 8u);
    return frame_time + 112u + (client_time + 10u) *
        (uint32_t)__builtin_popcount((unsigned)client_mask);
}

static unsigned wifi_preamble_length(bus_t *bus)
{
    return (wifi_rd16(WIFI_REG(bus, 0x0bc)) & 4u) ? 96u : 192u;
}

static void wifi_ap_send(bus_t *bus, const uint8_t *packet, size_t packet_len)
{
    uint8_t ethernet[2048];
    const nds_platform_network_t *net = &nds_platform_default()->network;
    const uint8_t *frame = packet + 12;
    size_t frame_len = packet_len - 12;
    uint16_t control;
    size_t ethernet_len;

    if (!net->ethernet_enabled ||
        !net->ethernet_enabled(nds_platform_default()->user) ||
        packet_len < 12u + 24u || packet[9] != 6u)
        return;
    control = wifi_rd16(frame);
    if (((control >> 2) & 3u) == 0u) {
        wifi_ap_management(bus, packet, packet_len);
        return;
    }
    if (wifi_hle_state(bus)[0] < 2u || !net->ethernet_send ||
        memcmp(frame + 4u, ap_mac, 6u) != 0 ||
        packet_len < 12u + 24u + 8u + 4u ||
        ((control >> 2) & 3u) != 2u || (control & 0x0300u) != 0x0100u)
        return;
    if (memcmp(frame + 24, "\xaa\xaa\x03\x00\x00\x00", 6) != 0)
        return;

    /* Strip 802.11, LLC/SNAP and FCS, keeping the Ethernet header/payload. */
    ethernet_len = frame_len - 22u;
    if (ethernet_len > sizeof(ethernet))
        return;
    memcpy(ethernet, frame + 16, 6); /* destination: address 3 */
    memcpy(ethernet + 6, frame + 10, 6); /* source: address 2 */
    memcpy(ethernet + 12, frame + 30, ethernet_len - 12u);
    net->ethernet_send(nds_platform_default()->user, ethernet, ethernet_len);
    (void)bus;
}

static uint16_t wifi_rx_flags(bus_t *bus, const uint8_t *frame, int *cmd_dupe)
{
    static const uint8_t mp_cmd[6] = { 0x03, 0x09, 0xbf, 0, 0, 0 };
    static const uint8_t mp_reply[6] = { 0x03, 0x09, 0xbf, 0, 0, 0x10 };
    static const uint8_t mp_ack[6] = { 0x03, 0x09, 0xbf, 0, 0, 3 };
    uint16_t fc = wifi_rd16(frame), flags = 0x0010u;
    uint16_t subtype = (fc >> 4) & 15u;
    uint16_t filter = wifi_rd16(WIFI_REG(bus, 0x0d0));
    if (cmd_dupe)
        *cmd_dupe = 0;
    if (!(frame[4] & 1u) && memcmp(frame + 4, WIFI_REG(bus, 0x018), 6))
        return 0;
    if ((fc & (1u << 14)) && !(wifi_rd16(WIFI_REG(bus, 0x032)) & 0x8000u))
        return 0;
    switch ((fc >> 2) & 3u) {
    case 0:
        if (!memcmp(frame + 16, WIFI_REG(bus, 0x020), 6)) flags |= 0x8000u;
        if (subtype == 8u) {
            if (!(flags & 0x8000u) && !(filter & 1u)) return 0;
            flags |= 1u;
        } else if (((subtype <= 5u) || (subtype >= 10u && subtype <= 12u)) &&
                   !(flags & 0x8000u) && !(filter & (3u << 9))) return 0;
        break;
    case 1:
        if ((fc & 0x00f0u) != 0x00a0u) return 0;
        if (!memcmp(frame + 4, WIFI_REG(bus, 0x020), 6)) flags |= 0x8000u;
        if (!(flags & 0x8000u) && !(filter & (1u << 11))) return 0;
        flags |= 5u;
        break;
    case 2: {
        unsigned from_to = (fc >> 8) & 3u;
        if (wifi_rd16(WIFI_REG(bus, 0x0e0)) & (1u << from_to)) return 0;
        if ((from_to == 0u && !memcmp(frame + 16, WIFI_REG(bus, 0x020), 6)) ||
            (from_to == 1u && !memcmp(frame + 4, WIFI_REG(bus, 0x020), 6)) ||
            (from_to == 2u && !memcmp(frame + 10, WIFI_REG(bus, 0x020), 6)))
            flags |= 0x8000u;
        if (!(flags & 0x8000u) && !(filter & (1u << 11))) return 0;
        if ((fc & (1u << 11)) && !(filter & 1u)) return 0;
        if (!memcmp(frame + 16, mp_reply, 6)) flags |= ((fc & 0x00f0u) == 0x0050u) ? 0x000fu : 0x000eu;
        else if (!memcmp(frame + 4, mp_cmd, 6)) {
            uint16_t seq = wifi_rd16(frame + 22);
            if (seq == wifi_rd16(wifi_hle_state(bus) + 30u) && cmd_dupe)
                *cmd_dupe = 1;
            wifi_wr16(wifi_hle_state(bus) + 30u, seq);
            flags |= 0x000cu;
        } else if (!memcmp(frame + 4, mp_ack, 6)) flags |= 0x000du;
        else flags |= 0x0008u;
        if (subtype == 1u) {
            if ((flags & 15u) == 13u) {
                if (!(filter & (1u << 7))) return 0;
            } else if ((flags & 15u) != 14u && !(filter & (1u << 1))) {
                return 0;
            }
        }
        if (subtype == 2u && (flags & 15u) != 12u && !(filter & (1u << 2))) return 0;
        if (subtype == 3u && !(filter & (1u << 3))) return 0;
        if (subtype == 5u && !(filter & (((flags & 15u) == 15u) ? (1u << 8) : (1u << 4)))) return 0;
        if (subtype == 6u && !(filter & (1u << 5))) return 0;
        if (subtype == 7u && !(filter & (1u << 6))) return 0;
        if (subtype > 7u) return 0;
        break;
    }
    default:
        return 0;
    }
    return flags;
}

static uint16_t wifi_queue_rx(bus_t *bus, const uint8_t *packet, size_t bytes,
                              int timed_management)
{
    uint8_t cropped[8192];
    uint16_t begin, end, address, length;
    uint16_t flags, crop_reg;
    unsigned channel;
    uint8_t *ram = bus->arm7_io_scratch;

    if ((wifi_rd16(WIFI_REG(bus, 0x03c)) & 0x0200u) ||
        !(wifi_rd16(WIFI_REG(bus, 0x030)) & 0x8000u)) {
        wifi_diag.drop_off++;
        return 0;
    }
    if (bytes < 36 || bytes > 8192 ||
        wifi_rd16(packet + 10) != bytes - 12u) {
        wifi_diag.drop_bad++;
        return 0;
    }
    channel = wifi_transport_channel(bus);
    if (packet[9] != channel) {
        wifi_diag.drop_channel++;
        return 0;
    }
    int cmd_dupe = 0;
    flags = wifi_rx_flags(bus, packet + 12, &cmd_dupe);
    if (!flags) {
        wifi_diag.drop_filter++;
        return 0;
    }
    if (cmd_dupe)
        return flags;
    begin = wifi_rd16(WIFI_REG(bus, 0x050)) & 0x1ffeu;
    end = wifi_rd16(WIFI_REG(bus, 0x052)) & 0x1ffeu;
    if (begin == end) {
        wifi_diag.drop_ring++;
        return 0;
    }
    crop_reg = wifi_rd16(WIFI_REG(bus, 0x0da));
    if (crop_reg) {
        uint16_t fc = wifi_rd16(packet + 12u);
        int32_t cropped_len = (int32_t)wifi_rd16(packet + 10u);
        memcpy(cropped, packet, bytes);
        if (fc & (1u << 14)) {
            cropped_len -= (int32_t)((crop_reg >> 7) & 0x1feu);
            if (cropped_len < 0)
                cropped_len = 0;
            if (cropped_len > 24 && bytes > 12u + 28u) {
                size_t avail = bytes - (12u + 28u);
                size_t mv = (size_t)cropped_len < avail ? (size_t)cropped_len : avail;
                memmove(cropped + 12u + 24u, cropped + 12u + 28u, mv);
            }
        } else {
            cropped_len -= (int32_t)((crop_reg << 1) & 0x1feu);
            if (cropped_len < 0)
                cropped_len = 0;
        }
        wifi_wr16(cropped + 10u, (uint16_t)cropped_len);
        packet = cropped;
        bytes = 12u + (size_t)cropped_len;
    }
    /* Discovery, authentication, and association are ordinary 802.11
     * management frames. Let the guest observe the radio's RX phase before
     * publishing their completed packet to the receive ring. Keep the MP
     * data path below synchronous; its command/reply window is separately
     * modeled by the packet transport. */
    if (timed_management &&
        ((wifi_rd16(packet + 12u) >> 2) & 3u) == 0u)
        return wifi_rx_start(bus, packet, bytes, flags);
    address = (uint16_t)((wifi_rd16(WIFI_REG(bus, 0x054)) << 1) & 0x1ffeu);
#define WIFI_RX_ADVANCE(n) do { \
        for (unsigned step = 0; step < (n); step += 2u) { \
            address = (uint16_t)((address + 2u) & 0x1ffeu); \
            if (address == end) address = begin; \
        } \
    } while (0)
    /* Match melonDS StartRX(): the radio switches to RX and points the
     * transfer cursor just past the per-frame header before raising IRQ6. */
    WIFI_RX_ADVANCE(12);
    wifi_wr16(WIFI_REG(bus, 0x268), address >> 1);
    wifi_raise(bus, 1u << 6);
    wifi_set_rf_status(bus, 6u);
    address = (uint16_t)((wifi_rd16(WIFI_REG(bus, 0x054)) << 1) & 0x1ffeu);
    wifi_wr16(ram + address, flags);
    WIFI_RX_ADVANCE(2);
    wifi_wr16(ram + address, 0x0040u);
    WIFI_RX_ADVANCE(4);
    wifi_wr16(ram + address, packet[8]);
    WIFI_RX_ADVANCE(2);
    length = wifi_rd16(packet + 10);
    wifi_wr16(ram + address, length);
    WIFI_RX_ADVANCE(2);
    wifi_wr16(ram + address, 0x4080u);
    WIFI_RX_ADVANCE(2);
    for (unsigned i = 0; i < length; i += 2u) {
        uint16_t word = packet[12u + i];
        if (i + 1u < length)
            word |= (uint16_t)packet[13u + i] << 8;
        wifi_wr16(ram + address, word);
        WIFI_RX_ADVANCE(2);
    }
    if (address & 2u)
        WIFI_RX_ADVANCE(2);
#undef WIFI_RX_ADVANCE
    wifi_wr16(WIFI_REG(bus, 0x268), address >> 1);
    wifi_set_rf_status(bus, 1u);
    wifi_wr16(WIFI_REG(bus, 0x054), (uint16_t)((address & ~3u) >> 1));
    wifi_raise(bus, 1u);
    wifi_diag.rx_accept++;
    if ((wifi_rd16(packet + 12u) & 0x00fcu) == 0x0080u)
        wifi_diag.rx_beacon++;
    if ((flags & 0x800fu) == 0x8001u) {
        uint64_t beacon_time;
        uint32_t frame_time = (uint32_t)length *
            ((packet[8] == 0x14u) ? 4u : 8u);
        frame_time = frame_time >= 76u ? frame_time - 76u : 0u;
        memcpy(&beacon_time, packet + 12u + 24u, sizeof(beacon_time));
        beacon_time += frame_time;
        wifi_wr64(WIFI_HLE_US_COUNTER(bus), beacon_time);
        wifi_wr64(WIFI_HLE_US_FRACTION(bus), 0);
        wifi_wr64(WIFI_REG(bus, 0x0f8), beacon_time);
    }
    return flags;
}

static uint8_t wifi_mp_reply_slots[15u * 8192u];
static void wifi_ap_management(bus_t *bus, const uint8_t *packet, size_t packet_len)
{
    uint8_t reply[128];
    const uint8_t *frame = packet + 12;
    size_t input_len = packet_len - 12u;
    uint8_t *out = reply + 12;
    size_t out_len = 24;
    uint16_t fc, subtype;
    uint64_t ts;

    if (input_len < 24u)
        return;
    fc = wifi_rd16(frame);
    if (((fc >> 2) & 3u) != 0u)
        return;
    subtype = (fc >> 4) & 0x0fu;
    memset(reply, 0, sizeof(reply));
    reply[8] = 0x14;
    reply[9] = 6;
    wifi_wr16(out, subtype == 4u ? 0x0050u : subtype == 11u ? 0x00b0u : 0x0010u);
    memcpy(out + 4, frame + 10, 6);
    memcpy(out + 10, ap_mac, 6);
    memcpy(out + 16, ap_mac, 6);
    wifi_wr16(out + 22, wifi_rd16(wifi_hle_state(bus) + 2u));
    wifi_wr16(wifi_hle_state(bus) + 2u,
        (uint16_t)((wifi_rd16(wifi_hle_state(bus) + 2u) + 0x10u) & 0xfff0u));

    if (subtype == 4u) { /* probe request */
        ts = bus->machine ? bus->machine->sched.cycles * UINT64_C(1000000) / WIFI_SCHED_CYCLES_PER_SEC : 0;
        memcpy(out + out_len, &ts, 8); out_len += 8;
        wifi_wr16(out + out_len, 128); out_len += 2;
        wifi_wr16(out + out_len, 0x0021); out_len += 2;
        { const uint8_t ies[] = { 1, 2, 0x82, 0x84, 3, 1, 6, 0, 7, 'm','e','l','o','n','A','P' };
          memcpy(out + out_len, ies, sizeof(ies)); out_len += sizeof(ies); }
    } else if (subtype == 11u) { /* open-system authentication */
        if (memcmp(frame + 16, ap_mac, 6) != 0)
            return;
        wifi_hle_state(bus)[0] = 1;
        wifi_wr16(out + out_len, 0); out_len += 2;
        wifi_wr16(out + out_len, 2); out_len += 2;
        wifi_wr16(out + out_len, 0); out_len += 2;
    } else if (subtype == 0u && wifi_hle_state(bus)[0] == 1u) { /* association */
        if (memcmp(frame + 16, ap_mac, 6) != 0)
            return;
        wifi_hle_state(bus)[0] = 2;
        wifi_wr16(out + out_len, 0x0021); out_len += 2;
        wifi_wr16(out + out_len, 0); out_len += 2;
        wifi_wr16(out + out_len, 0xc001); out_len += 2;
        { const uint8_t ies[] = { 1, 2, 0x82, 0x84 };
          memcpy(out + out_len, ies, sizeof(ies)); out_len += sizeof(ies); }
    } else if (subtype == 10u || subtype == 12u) { /* deassociation/deauthentication */
        if (memcmp(frame + 16, ap_mac, 6) != 0)
            return;
        wifi_hle_state(bus)[0] = 0;
        wifi_wr16(out, subtype == 10u ? 0x00a0u : 0x00c0u);
        wifi_wr16(out + out_len, 3); out_len += 2;
    } else {
        return;
    }
    while (out_len & 3u)
        reply[12u + out_len++] = 0xffu;
    memset(reply + 12u + out_len, 0xef, 4u);
    out_len += 4u;
    wifi_wr16(reply + 10, (uint16_t)out_len);
    wifi_queue_rx(bus, reply, 12u + out_len, 0);
}

static void wifi_ap_beacon(bus_t *bus)
{
    uint8_t packet[128] = {0};
    uint8_t *frame = packet + 12;
    size_t length = 24;
    uint64_t ts = bus->machine->sched.cycles * UINT64_C(1000000) / WIFI_SCHED_CYCLES_PER_SEC;
    uint64_t frame_no = bus->machine->sched.frame;
    const nds_platform_network_t *net = &nds_platform_default()->network;
    if (!net->ethernet_enabled || !net->ethernet_enabled(nds_platform_default()->user) ||
        !(wifi_rd16(WIFI_REG(bus, 0x030)) & 0x8000u))
        return;
    if (frame_no < wifi_rd64(wifi_hle_state(bus) + 12u) + 8u)
        return;
    wifi_wr64(wifi_hle_state(bus) + 12u, frame_no);

    packet[8] = 0x14;
    packet[9] = 6;
    wifi_wr16(frame, 0x0080u);
    memset(frame + 4, 0xff, 6);
    memcpy(frame + 10, ap_mac, 6);
    memcpy(frame + 16, ap_mac, 6);
    wifi_wr16(frame + 22, wifi_rd16(wifi_hle_state(bus) + 2u));
    wifi_wr16(wifi_hle_state(bus) + 2u,
        (uint16_t)((wifi_rd16(wifi_hle_state(bus) + 2u) + 0x10u) & 0xfff0u));
    memcpy(frame + length, &ts, 8); length += 8;
    wifi_wr16(frame + length, 128); length += 2;
    wifi_wr16(frame + length, 0x0021); length += 2;
    { const uint8_t ies[] = {
        1, 2, 0x82, 0x84,
        3, 1, 6,
        5, 4, 0, 0, 0, 0,
        0, 7, 'm','e','l','o','n','A','P'
      };
      memcpy(frame + length, ies, sizeof(ies)); length += sizeof(ies); }
    while (length & 3u) frame[length++] = 0xff;
    memset(frame + length, 0xef, 4); length += 4;
    wifi_wr16(packet + 10, (uint16_t)length);
    wifi_queue_rx(bus, packet, length + 12u, 0);
}

static void wifi_apply_wep_fcs(bus_t *bus, uint8_t *ram, uint16_t offset,
                               uint16_t length)
{
    if (length >= 8u &&
        (wifi_rd16(ram + offset + 12u) & (1u << 14)) &&
        (wifi_rd16(WIFI_REG(bus, 0x032)) & 0x8000u)) {
        uint32_t wep_fcs = ((uint32_t)offset + 12u + length - 7u) & ~UINT32_C(1);
        if (wep_fcs + 4u <= 0x2000u) {
            wifi_wr16(ram + wep_fcs, 0x4466u);
            wifi_wr16(ram + wep_fcs + 2u, 0x2233u);
        }
    }
}

static void wifi_tx_slot(bus_t *bus, unsigned slot, unsigned reg, unsigned kind)
{
    uint8_t *ram = bus->arm7_io_scratch;
    uint8_t packet[8192];
    uint16_t descriptor = wifi_rd16(WIFI_REG(bus, reg));
    uint16_t offset = (uint16_t)((descriptor & 0x0fffu) << 1);
    uint16_t length;
    unsigned channel;
    const nds_platform_network_t *net = &nds_platform_default()->network;
    uint64_t timestamp = 0;

    if (!(descriptor & 0x8000u) || offset > 0x1fe0u)
        return;
    length = wifi_rd16(ram + offset + 10u) & 0x3fffu;
    if (length < 24u || length > sizeof(packet) - 12u ||
        (uint32_t)offset + 12u + length > 0x2000u)
        return;

    if (kind == NDS_WIRELESS_TX_HOST_COMMAND) {
        wifi_hle_ext.mp_timeout_at = 0;
        wifi_diag.last_cmd_len = length;
        wifi_update_power_status(bus, 1);
    }
    if (kind == NDS_WIRELESS_TX_HOST_COMMAND && length >= 28u &&
        (wifi_rd16(WIFI_REG(bus, 0x0ee)) & 1u)) {
        const uint8_t *command = ram + offset;
        unsigned byte_time = command[8] == 0x14u ? 4u : 8u;
        unsigned preamble = byte_time == 4u ? wifi_preamble_length(bus) : 192u;
        uint32_t duration = preamble + wifi_mp_command_airtime(command) + 32u * byte_time;
        if (wifi_hle_ext.cmd_counter <= duration + 100u) {
            /* The host cannot fit this exchange before the command deadline.
             * Complete the local timeout without putting a poll on the air. */
            wifi_hle_state(bus)[1] = 1;
            wifi_hle_ext.mp_timeout_at = wifi_hle_ext.us_timestamp +
                (wifi_hle_ext.cmd_counter > 100u ? wifi_hle_ext.cmd_counter - 100u : 1u);
            wifi_wr16(WIFI_REG(bus, 0x0b6), wifi_rd16(WIFI_REG(bus, 0x0b6)) | 2u);
            return;
        }
    }
    channel = wifi_transport_channel(bus);
    wifi_apply_wep_fcs(bus, ram, offset, length);
    memcpy(packet, ram + offset, 12u + length);
    if (kind != NDS_WIRELESS_TX_CLIENT_REPLY && kind != NDS_WIRELESS_TX_ACK) {
        uint16_t noseqno = ram[offset + 4u] ? 2u : 0u;
        if (kind == NDS_WIRELESS_TX_HOST_COMMAND &&
            (wifi_rd16(WIFI_REG(bus, 0x090)) & 0x4000u))
            noseqno = 1u;
        if (!noseqno) {
            uint16_t sequence = wifi_rd16(WIFI_REG(bus, 0x210)) & 0x0fffu;
            if (!(wifi_rd16(WIFI_REG(bus, 0x194)) & (1u << 2))) {
                wifi_wr16(ram + offset + 12u + 22u, (uint16_t)(sequence << 4));
                wifi_wr16(packet + 12u + 22u, (uint16_t)(sequence << 4));
            }
            wifi_wr16(WIFI_REG(bus, 0x210), (uint16_t)((sequence + 1u) & 0x0fffu));
        } else if (noseqno == 2u) {
            wifi_wr16(packet + 12u, wifi_rd16(packet + 12u) | (1u << 11));
        }
    }
    packet[9] = (uint8_t)channel;
    if (slot == 4u && length >= 32u) {
        /* The DS radio writes its USCounter into a beacon's TSF
         * field just before transmission. */
        uint64_t beacon_us = wifi_rd64(WIFI_HLE_US_COUNTER(bus));
        wifi_wr64(packet + 12u + 24u, beacon_us);
    }

    wifi_set_rf_status(bus, 3u);
    wifi_raise(bus, 1u << 7);

    if (net->wireless_start)
        net->wireless_start(nds_platform_default()->user);
    if (net->wireless_send) {
        int sent;
        uint16_t fc = wifi_rd16(packet + 12u);
        wifi_diag_count_management(packet + 12u, 1);
        if (kind == NDS_WIRELESS_TX_HOST_COMMAND)
            wifi_diag.tx_mp_command++;
        wifi_diag.tx++;
        if (slot == 4u && (fc & 0x00fcu) == 0x0080u)
            wifi_diag.tx_beacon++;
        if (slot != 4u && (fc & 0x00fcu) == 0x0010u && length >= 30u) {
            uint16_t status = wifi_rd16(packet + 12u + 24u + 2u);
            uint16_t aid = wifi_rd16(packet + 12u + 24u + 4u) & 0x000fu;
            if (status == 0u && aid >= 1u && aid < 16u)
                memcpy(wifi_hle_ext.mp_child_mac[aid], packet + 12u + 4u, 6u);
        }
        if (slot != 4u && (fc & 0x00ffu) == 0x00c0u && wifi_hle_ext.is_mp_client) {
            wifi_leave_mp_client();
        }
        timestamp = wifi_hle_ext.us_timestamp;
        if (kind == NDS_WIRELESS_TX_HOST_COMMAND && bus->machine) {
            uint64_t cycles = bus->machine->sched.cycles;
            uint64_t previous = wifi_rd64(wifi_hle_state(bus) + 4u);
            if (cycles >= previous) {
                uint64_t scaled = (cycles - previous) * UINT64_C(1000000) +
                    wifi_hle_ext.us_fraction;
                timestamp += scaled / WIFI_SCHED_CYCLES_PER_SEC;
            }
        }
        sent = net->wireless_send(nds_platform_default()->user,
            (nds_wireless_tx_kind_t)kind, packet, 12u + length,
            timestamp, wifi_rd16(WIFI_REG(bus, 0x028)) & 0x0fu);
        if (sent > 0)
            wifi_diag.tx_adapter_ok++;
        else
            wifi_diag.tx_adapter_fail++;
    }
    if (kind == NDS_WIRELESS_TX_FRAME && slot != 4u && channel && channel == 6u) {
        packet[9] = 6u;
        wifi_ap_send(bus, packet, 12u + length);
    } else if (kind == NDS_WIRELESS_TX_HOST_COMMAND && length >= 28u) {
        wifi_hle_ext.mp_unavailable = 0;
        wifi_hle_ext.mp_command_airtime = wifi_mp_command_airtime(packet);
        wifi_wr64(wifi_hle_state(bus) + 20u, timestamp);
        wifi_wr16(wifi_hle_state(bus) + 28u, wifi_rd16(packet + 12u + 26u) & 0xfffeu);
        wifi_hle_state(bus)[1] = wifi_rd16(wifi_hle_state(bus) + 28u) != 0;
        if (wifi_hle_state(bus)[1]) {
            wifi_wr16(WIFI_REG(bus, 0x0b6),
                wifi_rd16(WIFI_REG(bus, 0x0b6)) | (1u << 1));
            wifi_set_rf_status(bus, 5u);
            if (wifi_rd16(WIFI_REG(bus, 0x008)) & 0x4000u) {
                wifi_wr16(WIFI_REG(bus, 0x0b8), 0x0800u);
                wifi_raise(bus, 1u << 1);
            }
            return;
        }
    }

    if (slot == 4u) {
        if (wifi_rd16(WIFI_REG(bus, 0x008)) & 0x8000u) {
            wifi_wr16(WIFI_REG(bus, 0x0b8), 0x0301u);
            wifi_raise(bus, 1u << 1);
        }
        wifi_set_rf_status(bus, 1u);
        return;
    }

    wifi_wr16(ram + offset, 1);
    ram[offset + 5u] = 0;
    wifi_wr16(WIFI_REG(bus, 0x0b8),
        (uint16_t)(1u | (slot ? (slot - 1u) << 12 : 0u)));
    wifi_wr16(WIFI_REG(bus, 0x0b6),
        wifi_rd16(WIFI_REG(bus, 0x0b6)) & (uint16_t)~(1u << slot));
    wifi_wr16(WIFI_REG(bus, reg), descriptor & 0x7fffu);
    wifi_set_rf_status(bus, 1u);
    wifi_raise(bus, 1u << 1);
    if (slot == 1)
        wifi_raise(bus, 1u << 12);
}

static void wifi_trigger_irq14(bus_t *bus, int source)
{
    if (source != 2)
        wifi_wr16(WIFI_REG(bus, 0x11c), wifi_rd16(WIFI_REG(bus, 0x08c)));
    if (wifi_hle_ext.block_beacon_irq14 && source == 1)
        return;
    if (!(wifi_rd16(WIFI_REG(bus, 0x0ea)) & 1u))
        return;
    wifi_raise(bus, 1u << 14);
    wifi_wr16(WIFI_REG(bus, 0x134), 0xffffu);
    wifi_wr16(WIFI_REG(bus, 0x0b0),
        wifi_rd16(WIFI_REG(bus, 0x0b0)) & 0xfff2u);
    if ((wifi_rd16(WIFI_REG(bus, 0x080)) & 0x8000u) &&
        (wifi_rd16(WIFI_REG(bus, 0x030)) & 0x8000u)) {
        uint16_t busy = wifi_rd16(WIFI_REG(bus, 0x0b6));
        wifi_wr16(WIFI_REG(bus, 0x0b6), busy | 0x0010u);
        wifi_diag.beacon_due++;
        wifi_tx_slot(bus, 4, 0x080, NDS_WIRELESS_TX_FRAME);
        wifi_wr16(WIFI_REG(bus, 0x0b6),
            wifi_rd16(WIFI_REG(bus, 0x0b6)) & (uint16_t)~0x0010u);
    }
    {
        uint16_t listen = wifi_rd16(WIFI_REG(bus, 0x088));
        if (!listen)
            listen = wifi_rd16(WIFI_REG(bus, 0x08e));
        if (listen)
            listen--;
        wifi_wr16(WIFI_REG(bus, 0x088), listen);
    }
}

/* melonDS runs this counter from its 8 us Wi-Fi timer. The HLE core ticks
 * every ~1 ms, so accumulate emulated cycles and preserve the same 1024 us
 * beacon-count cadence without adding a per-instruction radio timer. */
static void wifi_beacon_tick(bus_t *bus, uint64_t elapsed_cycles, uint64_t elapsed_us)
{
    uint64_t accumulated = wifi_rd64(WIFI_HLE_TIMER_STATE(bus));
    if ((wifi_rd16(WIFI_REG(bus, 0x0ee)) & 1u) && wifi_hle_ext.cmd_counter) {
        if (elapsed_us >= wifi_hle_ext.cmd_counter)
            wifi_hle_ext.cmd_counter = 0;
        else
            wifi_hle_ext.cmd_counter -= (uint32_t)elapsed_us;
    }
    {
        uint16_t cf = wifi_rd16(WIFI_REG(bus, 0x10c));
        if (cf) {
            cf = (elapsed_us >= cf) ? 0u : (uint16_t)(cf - (uint16_t)elapsed_us);
            wifi_wr16(WIFI_REG(bus, 0x10c), cf);
        }
    }
    if (wifi_rd16(WIFI_REG(bus, 0x0e8)) & 1u) {
        uint64_t scaled = elapsed_cycles * UINT64_C(1000000) +
            wifi_rd64(WIFI_HLE_US_FRACTION(bus));
        uint64_t old_us = wifi_rd64(WIFI_HLE_US_COUNTER(bus));
        uint64_t us = old_us + scaled / WIFI_SCHED_CYCLES_PER_SEC;
        wifi_wr64(WIFI_HLE_US_FRACTION(bus),
            scaled % WIFI_SCHED_CYCLES_PER_SEC);
        wifi_wr64(WIFI_HLE_US_COUNTER(bus), us);
        wifi_wr64(WIFI_REG(bus, 0x0f8), us);
        if (wifi_rd16(WIFI_REG(bus, 0x0ea)) & 1u) {
            uint32_t pre = wifi_rd16(WIFI_REG(bus, 0x110));
            uint32_t bc1 = wifi_rd16(WIFI_REG(bus, 0x11c));
            uint32_t old_beacon_us = (bc1 << 10) | (0x3ffu - (uint32_t)(old_us & 0x3ffu));
            uint32_t new_beacon_us = (bc1 << 10) | (0x3ffu - (uint32_t)(us & 0x3ffu));
            if (pre <= old_beacon_us && pre >= new_beacon_us) {
                wifi_raise(bus, 1u << 15);
                if (wifi_rd16(WIFI_REG(bus, 0x038)) & 1u)
                    wifi_update_power_status(bus, 1);
            }
        }
    } else {
        wifi_wr64(WIFI_HLE_US_FRACTION(bus), 0);
    }
    accumulated += elapsed_cycles;
    while (accumulated >= WIFI_BEACON_MS_CYCLES) { /* 1024 us at 67.027964 MHz */
        uint16_t count;
        accumulated -= WIFI_BEACON_MS_CYCLES;
        if (!(wifi_rd16(WIFI_REG(bus, 0x0e8)) & 1u))
            continue;
        if (wifi_rd16(WIFI_REG(bus, 0x0ea)) & 1u) {
            uint64_t us_ms = wifi_rd64(WIFI_HLE_US_COUNTER(bus)) & ~UINT64_C(0x3ff);
            if (us_ms == wifi_hle_ext.us_compare ||
                (wifi_hle_ext.block_beacon_irq14 &&
                 wifi_hle_ext.us_compare != 0 &&
                 us_ms >= wifi_hle_ext.us_compare &&
                 (us_ms - wifi_hle_ext.us_compare) < UINT64_C(10000000))) {
                wifi_hle_ext.block_beacon_irq14 = 0;
                wifi_trigger_irq14(bus, 0);
            }
        }
        count = wifi_rd16(WIFI_REG(bus, 0x11c));
        if (count) {
            count--;
            wifi_wr16(WIFI_REG(bus, 0x11c), count);
            if (!count)
                wifi_trigger_irq14(bus, 1);
        }
        if (!wifi_rd16(WIFI_REG(bus, 0x11c)))
            wifi_wr16(WIFI_REG(bus, 0x11c), wifi_rd16(WIFI_REG(bus, 0x08c)));

        /* W_BeaconCount2 is the post-beacon awake countdown. melonDS extends
         * it when delayed auth/association frames arrive so a packet that
         * crossed the host's beacon window can still be processed. */
        count = wifi_rd16(WIFI_REG(bus, 0x134));
        if (count) {
            count--;
            wifi_wr16(WIFI_REG(bus, 0x134), count);
            if (!count) {
                unsigned mode = wifi_rd16(WIFI_REG(bus, 0x006)) & 7u;
                int apassoc = memcmp(WIFI_REG(bus, 0x020), ap_mac, 6) == 0;
                int autosleep;

                wifi_raise(bus, 1u << 13);
                if (mode == 3u ||
                    (wifi_hle_ext.is_mp_host && !wifi_hle_ext.is_mp_client))
                    autosleep = 0;
                else if (apassoc)
                    autosleep = mode == 0u;
                else if (mode == 2u &&
                         !(wifi_rd16(WIFI_REG(bus, 0x038)) & 1u))
                    autosleep = 0;
                else
                    autosleep = 1;
                if (autosleep &&
                    !(wifi_rd16(WIFI_REG(bus, 0x038)) & (1u << 1)))
                    wifi_update_power_status(bus, -1);
            }
        }
    }
    wifi_wr64(WIFI_HLE_TIMER_STATE(bus), accumulated);
}

static void wifi_finish_mp_command(bus_t *bus, uint16_t failed_aids)
{
    uint8_t *ram = bus->arm7_io_scratch;
    uint16_t descriptor = wifi_rd16(WIFI_REG(bus, 0x090));
    uint16_t offset = (uint16_t)((descriptor & 0x0fffu) << 1);
    for (unsigned aid = 1; aid < 16; aid++) {
        if (failed_aids & (1u << aid))
            bus->wifi_regs[0x1d0u + aid]++;
    }
    if ((descriptor & 0x8000u) && offset <= 0x1fe0u) {
        wifi_wr16(ram + offset, failed_aids ? 5u : 1u);
        wifi_wr16(ram + offset + 2u, failed_aids);
        ram[offset + 5u] = 0;
        if (!failed_aids && ram[offset + 4u] != 0xffu)
            ram[offset + 4u]++;
    }
    wifi_wr16(WIFI_REG(bus, 0x210),
        (uint16_t)((wifi_rd16(WIFI_REG(bus, 0x210)) + 1u) & 0x0fffu));
    wifi_wr16(WIFI_REG(bus, 0x0b8), 0x0b01u);
    wifi_wr16(WIFI_REG(bus, 0x0b6),
        wifi_rd16(WIFI_REG(bus, 0x0b6)) & (uint16_t)~(1u << 1));
    wifi_wr16(WIFI_REG(bus, 0x090), descriptor & 0x7fffu);
    wifi_hle_state(bus)[1] = 0;
    wifi_set_rf_status(bus, 1u);
    wifi_update_power_status(bus, 0);
    if (wifi_rd16(WIFI_REG(bus, 0x008)) & 0x2000u) {
        wifi_wr16(WIFI_REG(bus, 0x0b8), 0x0b01u);
        wifi_raise(bus, 1u << 1);
    }
    wifi_raise(bus, 1u << 12);
}

static void wifi_flush_client_reply_irq(bus_t *bus)
{
    if (!wifi_hle_ext.client_reply_irq_at)
        return;
    wifi_hle_ext.client_reply_irq_at = 0;
    wifi_raise(bus, 1u << 7);
    if (wifi_rd16(WIFI_REG(bus, 0x008)) & 0x1000u) {
        wifi_wr16(WIFI_REG(bus, 0x0b8), 0x0401u);
        wifi_raise(bus, 1u << 1);
    }
}

static int wifi_mp_client_reply(bus_t *bus, const uint8_t *command,
                                size_t command_bytes, uint64_t timestamp)
{
    uint8_t reply[8192] = {0};
    uint8_t *ram = bus->arm7_io_scratch;
    const uint8_t *frame = command + 12u;
    uint16_t aid = wifi_rd16(WIFI_REG(bus, 0x028)) & 0x0fu;
    uint16_t mask;
    uint16_t client_time;
    uint16_t descriptor;
    size_t bytes = 12u + 28u;
    int use_slot = 0;
    const nds_platform_network_t *net = &nds_platform_default()->network;

    if (command_bytes < 12u + 28u || memcmp(frame + 4u, "\x03\x09\xbf\x00\x00\x00", 6))
        return 0;
    client_time = wifi_rd16(frame + 24u);
    mask = wifi_rd16(frame + 26u);
    if (!net->wireless_send)
        return 0;
    if (!aid || !(mask & (1u << aid))) {
        /* An associated station can decline a poll while the guest AID is
         * unset. Identify that empty response using the association result. */
        uint16_t associated = wifi_hle_ext.association_aid;
        uint16_t unavailable = (mask & (1u << associated)) ? associated : 0;
        wifi_diag.tx_mp_reply++;
        wifi_diag.tx_mp_reply_unavail++;
        net->wireless_send(nds_platform_default()->user,
            NDS_WIRELESS_TX_CLIENT_REPLY, NULL, 0, timestamp, unavailable);
        return 0;
    }

    descriptor = wifi_rd16(WIFI_REG(bus, 0x098));
    if (descriptor & 0x8000u) {
        uint16_t previous_offset = (uint16_t)((descriptor & 0x0fffu) << 1);
        if (previous_offset <= 0x1fe0u)
            wifi_wr16(ram + previous_offset, 1u);
    }
    descriptor = wifi_rd16(WIFI_REG(bus, 0x094));
    wifi_wr16(WIFI_REG(bus, 0x098), descriptor);
    wifi_wr16(WIFI_REG(bus, 0x094), 0);
    if (descriptor & 0x8000u) {
        uint16_t offset = (uint16_t)((descriptor & 0x0fffu) << 1);
        if (offset <= 0x1fe0u) {
            uint16_t length = wifi_rd16(ram + offset + 10u) & 0x3fffu;
            if (length >= 24u &&
                wifi_preamble_length(bus) + (unsigned)length * 4u <= client_time &&
                (uint32_t)offset + 12u + length <= 0x2000u &&
                12u + length <= sizeof(reply)) {
                bytes = 12u + length;
                wifi_apply_wep_fcs(bus, ram, offset, length);
                memcpy(reply, ram + offset, bytes);
                use_slot = 1;
                reply[8] = 0x14u;
                if (ram[offset + 4u]) {
                    wifi_wr16(reply + 12u,
                        wifi_rd16(reply + 12u) | (1u << 11));
                } else {
                    if (!(wifi_rd16(WIFI_REG(bus, 0x194)) & (1u << 2))) {
                        uint16_t sequence = wifi_rd16(WIFI_REG(bus, 0x210)) & 0x0fffu;
                        wifi_wr16(ram + offset + 12u + 22u,
                            (uint16_t)(sequence << 4));
                        wifi_wr16(reply + 12u + 22u, (uint16_t)(sequence << 4));
                    }
                    wifi_wr16(WIFI_REG(bus, 0x210),
                        (uint16_t)((wifi_rd16(WIFI_REG(bus, 0x210)) + 1u) & 0x0fffu));
                }
                if (ram[offset + 4u] != 0xffu)
                    ram[offset + 4u]++;
                ram[offset + 5u] = 0;
            }
        }
    }

    if (!use_slot) {
        /* melonDS's default MP reply frame for a client with no reply slot. */
        reply[8] = 0x14;
        reply[9] = command[9];
        wifi_wr16(reply + 10, 28);
        wifi_wr16(reply + 12, 0x0158);
        wifi_wr16(reply + 14, 0x00f0);
        memcpy(reply + 16, WIFI_REG(bus, 0x020), 6);
        memcpy(reply + 22, WIFI_REG(bus, 0x018), 6);
        memcpy(reply + 28, "\x03\x09\xbf\x00\x00\x10", 6);
        wifi_wr16(reply + 34, wifi_rd16(WIFI_REG(bus, 0x210)) << 4);
    }
    reply[9] = command[9];
    wifi_diag.tx_mp_reply++;
    if (!use_slot)
        wifi_diag.tx_mp_reply_empty++;
    net->wireless_send(nds_platform_default()->user,
        NDS_WIRELESS_TX_CLIENT_REPLY, reply, bytes, timestamp, aid);
    if (use_slot) {
        wifi_hle_ext.client_used_slot = 1u;
        if (wifi_hle_ext.is_mp_client) {
            wifi_hle_ext.client_reply_irq_at = wifi_hle_ext.us_timestamp + 64u;
        } else {
            wifi_raise(bus, 1u << 7);
            if (wifi_rd16(WIFI_REG(bus, 0x008)) & 0x1000u) {
                wifi_wr16(WIFI_REG(bus, 0x0b8), 0x0401u);
                wifi_raise(bus, 1u << 1);
            }
        }
    } else {
        wifi_raise(bus, 1u << 7);
        wifi_wr16(WIFI_REG(bus, 0x210),
            (uint16_t)((wifi_rd16(WIFI_REG(bus, 0x210)) + 1u) & 0x0fffu));
    }
    return use_slot ? 2 : 1;
}

static int wifi_mp_frame_interval(uint64_t timestamp)
{
    if (!wifi_hle_ext.last_mp_success || timestamp <= wifi_hle_ext.last_mp_success)
        return 0;
    uint64_t interval = timestamp - wifi_hle_ext.last_mp_success;
    return interval >= WIFI_MP_FRAME_US - WIFI_MP_FRAME_MARGIN_US &&
        interval <= WIFI_MP_FRAME_US + WIFI_MP_FRAME_MARGIN_US;
}

static void wifi_mp_collect_replies(bus_t *bus)
{
    const nds_platform_network_t *net = &nds_platform_default()->network;
    uint16_t received;
    uint16_t unavailable = 0;
    uint8_t *state = wifi_hle_state(bus);
    uint8_t *ram = bus->arm7_io_scratch;
    uint16_t pending;
    uint64_t timestamp;
    uint64_t now = wifi_hle_ext.us_timestamp;
    uint64_t elapsed;
    int single_reply;
    int within_reply_window;
    int adaptive;
    int wait = 1;
    int is_dlp_parent_data = 0;
    uint16_t dlp_next_seq = 0;

    if (!state[1]) {
        if (net->wireless_collect_replies)
            net->wireless_collect_replies(nds_platform_default()->user,
                wifi_mp_reply_slots, sizeof(wifi_mp_reply_slots), 0, 0, 0, NULL);
        return;
    }
    if (wifi_hle_ext.mp_timeout_at) {
        if (now < wifi_hle_ext.mp_timeout_at)
            return;
        uint16_t descriptor = wifi_rd16(WIFI_REG(bus, 0x090));
        uint16_t offset = (descriptor & 0x0fffu) << 1;
        wifi_wr16(ram + offset, 5u);
        wifi_wr16(WIFI_REG(bus, 0x090), descriptor & 0x7fffu);
        wifi_wr16(WIFI_REG(bus, 0x0b6), wifi_rd16(WIFI_REG(bus, 0x0b6)) & ~2u);
        wifi_wr16(WIFI_REG(bus, 0x210), (wifi_rd16(WIFI_REG(bus, 0x210)) + 1u) & 0x0fffu);
        wifi_hle_ext.mp_timeout_at = 0;
        state[1] = 0;
        wifi_set_rf_status(bus, 1u);
        wifi_raise(bus, 1u << 12);
        return;
    }
    pending = wifi_rd16(state + 28u);
    timestamp = wifi_rd64(state + 20u);
    elapsed = now >= timestamp ? now - timestamp : 0;
    adaptive = net->wireless_adaptive_pacing &&
        net->wireless_adaptive_pacing(nds_platform_default()->user);
    if (elapsed < wifi_hle_ext.mp_command_airtime)
        return;
    {
        uint16_t descriptor = wifi_rd16(WIFI_REG(bus, 0x090));
        uint16_t cmd_offset = (uint16_t)((descriptor & 0x0fffu) << 1);
        if ((descriptor & 0x8000u) && cmd_offset <= 0x1fe0u) {
            uint16_t cmd_len = wifi_rd16(ram + cmd_offset + 10u) & 0x3fffu;
            if (cmd_len >= 35u && (uint32_t)cmd_offset + 12u + cmd_len <= 0x2000u) {
                const uint8_t *mac = ram + cmd_offset + 12u;
                if (memcmp(mac + 4, "\x03\x09\xbf\x00\x00\x00", 6) == 0 &&
                    (mac[29] & 0x0fu) == 1u &&
                    mac[30] == 4u) { /* WM_PORT_BT + MB_COMM_TYPE_PARENT_DATA */
                    is_dlp_parent_data = 1;
                    dlp_next_seq = (uint16_t)(wifi_rd16(mac + 33u) + 1u);
                }
            }
        }
    }
    unsigned exp = wifi_hle_get_experiments();
    uint32_t reply_window = 0;
	if (!is_dlp_parent_data && adaptive &&
		(exp & (WIFI_EXP_ADAPTIVE_4MS | WIFI_EXP_ADAPTIVE_8MS))) {
		reply_window = WIFI_MP_REPLY_WINDOW_US;
		if ((exp & WIFI_EXP_ADAPTIVE_8MS) &&
			wifi_hle_ext.mp_frame_paced &&
			pending && !(pending & (pending - 1u)) &&
			wifi_hle_ext.cmd_counter > 5000u) {
			uint32_t ext = wifi_hle_ext.cmd_counter - 500u;
			if (ext > 8000u)
				ext = 8000u;
			if (ext > reply_window)
				reply_window = ext;
		}
	}
    within_reply_window = elapsed < reply_window;
    single_reply = pending && !(pending & (pending - 1u));
    /* During frame-paced two-player exchanges, overlap the existing radio
     * reply window with transport latency. Keep the full blocking wait at the
     * end of the window, and collect any reply already available immediately. */
    if (is_dlp_parent_data ||
        (within_reply_window && single_reply &&
         (!(wifi_rd16(WIFI_REG(bus, 0x0ee)) & 1u) ||
          wifi_hle_ext.cmd_counter >= reply_window - elapsed) &&
         wifi_hle_ext.mp_frame_paced && wifi_mp_frame_interval(timestamp) &&
         adaptive))
        wait = 0;
    received = net->wireless_collect_replies ?
        net->wireless_collect_replies(nds_platform_default()->user,
            wifi_mp_reply_slots, sizeof(wifi_mp_reply_slots), timestamp,
            pending & (uint16_t)~wifi_hle_ext.mp_unavailable, wait, &unavailable) : 0;
    wifi_hle_ext.mp_unavailable |= unavailable;
    for (unsigned aid = 1; aid < 16; aid++)
        if (received & (1u << aid))
            wifi_diag.rx_mp_reply++;
    pending &= (uint16_t)~received;
    wifi_wr16(state + 28u, pending);
    for (unsigned aid = 1; aid < 16; aid++) {
        uint8_t *reply = wifi_mp_reply_slots + (aid - 1u) * 8192u;
        uint16_t length;
        if (!(received & (1u << aid)))
            continue;
        length = wifi_rd16(reply + 10u);
        if (length >= 24u)
            memcpy(wifi_hle_ext.mp_child_mac[aid], reply + 12u + 10u, 6u);
        if (length <= 8180u)
            wifi_queue_rx(bus, reply, 12u + length, 0);
    }
    /* Lagless DLP: during MB_COMM_TYPE_PARENT_DATA streaming, synthesize an
     * immediate CHILD_CONTINUE reply for any child that hasn't replied in 0ms
     * so the host never stalls on per-block lockstep. */
    if (is_dlp_parent_data) {
        uint16_t synth = pending & (uint16_t)~wifi_hle_ext.mp_unavailable;
        for (unsigned aid = 1; aid < 16; aid++) {
            uint8_t fake_reply[12u + 34u];
            uint8_t *fmac = fake_reply + 12u;
            int has_mac = 0;
            if (!(synth & (1u << aid)))
                continue;
            for (int b = 0; b < 6; b++)
                has_mac |= wifi_hle_ext.mp_child_mac[aid][b];
            memset(fake_reply, 0, sizeof(fake_reply));
            fake_reply[8] = 0x14u;
            fake_reply[9] = (uint8_t)wifi_transport_channel(bus);
            wifi_wr16(fake_reply + 10u, 34u);
            wifi_wr16(fmac + 0u, 0x0158u);
            wifi_wr16(fmac + 2u, 0x00f0u);
            memcpy(fmac + 4u, WIFI_REG(bus, 0x020), 6u);
            if (has_mac) {
                memcpy(fmac + 10u, wifi_hle_ext.mp_child_mac[aid], 6u);
            } else {
                memcpy(fmac + 10u, "\x02\x09\xbf\x00\x00\x00", 5u);
                fmac[15] = (uint8_t)aid;
            }
            memcpy(fmac + 16u, "\x03\x09\xbf\x00\x00\x10", 6u);
            fmac[24] = 4u;
            fmac[25] = 0x11u; /* 0x10 | WM_PORT_BT (1) */
            fmac[26] = 9u;    /* MB_COMM_TYPE_CHILD_CONTINUE */
            wifi_wr16(fmac + 27u, dlp_next_seq);
            fmac[29] = 0u;
            memset(fmac + 30u, 0xef, 4u);
            wifi_queue_rx(bus, fake_reply, sizeof(fake_reply), 0);
            wifi_diag.rx_mp_reply++;
            pending &= (uint16_t)~(1u << aid);
        }
        wifi_wr16(state + 28u, pending);
    }

    /* Return the hardware MP acknowledgement after replies arrive, or when
     * the peers have had time to answer over a frontend packet session. */
    {
        if (!pending || pending == wifi_hle_ext.mp_unavailable ||
            !within_reply_window) {
            uint8_t ack[12u + 32u] = {0};
            uint8_t *frame = ack + 12u;
            uint16_t descriptor = wifi_rd16(WIFI_REG(bus, 0x090));
            uint16_t command_offset = (uint16_t)((descriptor & 0x0fffu) << 1);
            uint32_t runahead;
            ack[8] = (descriptor & 0x8000u) && command_offset <= 0x1fe0u &&
                     ram[command_offset + 8u] != 0x14u ? 0x0au : 0x14u;
            ack[9] = (uint8_t)wifi_transport_channel(bus);
            wifi_wr16(ack + 10u, 32u);
            wifi_wr16(frame, 0x0218u);
            memcpy(frame + 4u, "\x03\x09\xbf\x00\x00\x03", 6);
            memcpy(frame + 10u, WIFI_REG(bus, 0x020), 6);
            memcpy(frame + 16u, WIFI_REG(bus, 0x018), 6);
            wifi_wr16(frame + 22u, (uint16_t)(wifi_rd16(WIFI_REG(bus, 0x210)) << 4));
            wifi_wr16(frame + 24u, (uint16_t)((wifi_hle_ext.cmd_counter + 9u) / 10u));
            wifi_wr16(frame + 26u, pending);
            if (!pending) {
                uint16_t bc1 = wifi_rd16(WIFI_REG(bus, 0x11c));
                uint32_t next_beacon = (wifi_rd16(WIFI_REG(bus, 0x0b6)) & 0x0010u) ? 0u :
                    (((uint32_t)(bc1 ? bc1 - 1u : 0u)) << 10) +
                    (0x400u - (uint32_t)(wifi_rd64(WIFI_HLE_US_COUNTER(bus)) & 0x3ffu));
                uint32_t ack_dur = 32u * (ack[8] == 0x14u ? 4u : 8u);
                runahead = (wifi_hle_ext.cmd_counter && wifi_hle_ext.cmd_counter < next_beacon)
                    ? wifi_hle_ext.cmd_counter : next_beacon;
                if (wifi_hle_ext.cmd_counter && wifi_hle_ext.cmd_counter < 1000u && runahead >= 210u)
                    runahead -= 210u;
                runahead = runahead > ack_dur ? runahead - ack_dur : 0u;
            } else {
                runahead = wifi_preamble_length(bus);
            }
            memcpy(ack, &runahead, sizeof(runahead));
            wifi_set_rf_status(bus, 8u);
            wifi_raise(bus, 1u << 7);
            if (net->wireless_send && ack[9])
                net->wireless_send(nds_platform_default()->user,
                    NDS_WIRELESS_TX_FRAME, ack, sizeof(ack), timestamp,
                    wifi_rd16(WIFI_REG(bus, 0x028)) & 0x0fu);
            int successful_single_reply = !pending && single_reply;
            wifi_hle_ext.mp_frame_paced = successful_single_reply &&
                wifi_mp_frame_interval(timestamp);
            wifi_hle_ext.last_mp_success = successful_single_reply ? timestamp : 0;
            wifi_finish_mp_command(bus, pending);
        }
    }
}

static void wifi_fire_tx(bus_t *bus)
{
    uint16_t request = wifi_rd16(WIFI_REG(bus, 0x0b0));
    if (wifi_hle_state(bus)[1] || !(wifi_rd16(WIFI_REG(bus, 0x030)) & 0x8000u))
        return;
    if ((request & 8u) && (wifi_rd16(WIFI_REG(bus, 0x0a8)) & 0x8000u))
        wifi_tx_slot(bus, 3, 0x0a8, NDS_WIRELESS_TX_FRAME);
    else if ((request & 4u) && (wifi_rd16(WIFI_REG(bus, 0x0a4)) & 0x8000u))
        wifi_tx_slot(bus, 2, 0x0a4, NDS_WIRELESS_TX_FRAME);
    else if ((request & 2u) && (wifi_rd16(WIFI_REG(bus, 0x090)) & 0x8000u))
        wifi_tx_slot(bus, 1, 0x090, NDS_WIRELESS_TX_HOST_COMMAND);
    else if ((request & 1u) && (wifi_rd16(WIFI_REG(bus, 0x0a0)) & 0x8000u))
        wifi_tx_slot(bus, 0, 0x0a0, NDS_WIRELESS_TX_FRAME);
}

static void wifi_receive_one(bus_t *bus, nds_wireless_rx_kind_t kind)
{
    uint8_t packet[8192];
    uint64_t timestamp = 0;
    const nds_platform_network_t *net = &nds_platform_default()->network;
    int bytes;

    if (wifi_rx_transfer.active || wifi_com_active(bus) ||
        !net->wireless_receive ||
        (wifi_rd16(WIFI_REG(bus, 0x03c)) & 0x0200u) ||
        !(wifi_rd16(WIFI_REG(bus, 0x030)) & 0x8000u))
        return;
    bytes = net->wireless_receive(nds_platform_default()->user, kind,
        packet, sizeof(packet), &timestamp);
    if (bytes > 0) {
        unsigned local_channel;
        wifi_diag.rx_net++;
        if (kind == NDS_WIRELESS_RX_HOST_COMMAND)
            wifi_diag.rx_mp_command++;
        else if (bytes >= 12 + 24)
            wifi_diag_count_management(packet + 12u, 0);
        /*
         * Libretro netpacket is the shared virtual medium. The sender's DS
         * RF channel is transport metadata, not part of the game-visible
         * 802.11 frame. Present each received frame on the guest's currently
         * tuned channel so independently timed DS scans can discover peers;
         * preserve every byte of the authentic frame itself.
         */
        local_channel = wifi_transport_channel(bus);
        if (bytes > 9 && packet[9] != local_channel) {
            wifi_diag.rx_channel_remap++;
            packet[9] = (uint8_t)local_channel;
        }
        uint16_t flags = wifi_queue_rx(bus, packet, (size_t)bytes, 1);
        if (flags && timestamp && bytes >= 12 + 24) {
            uint16_t frame_type = wifi_rd16(packet + 12u) & 0x00ffu;
            if (frame_type == 0x00b0u || frame_type == 0x0010u ||
                frame_type == 0x0000u) {
                uint16_t post_beacon = wifi_rd16(WIFI_REG(bus, 0x134));
                if (post_beacon) {
                    wifi_wr16(WIFI_REG(bus, 0x134),
                              (uint16_t)(post_beacon + 10u));
                    wifi_diag.rx_post_beacon_extend++;
                }
            }
            if (frame_type == 0x0010u && bytes >= 12 + 30) {
                uint16_t aid = wifi_rd16(packet + 12u + 24u + 4u) & 0x3fffu;
                if (aid && aid < 16 && !wifi_rd16(packet + 12u + 26u)) {
                    uint32_t frame_dur = (uint32_t)wifi_rd16(packet + 10u) *
                        (packet[8] == 0x14u ? 4u : 8u);
                    wifi_hle_ext.is_mp_client = 1u;
                    wifi_hle_ext.association_aid = (uint8_t)aid;
                    wifi_hle_ext.client_sync_timeouts = 0;
                    wifi_mp_host_packet.bytes = 0;
    wifi_mp_host_packet.reply_wait_until = 0;
                    wifi_hle_ext.us_timestamp = timestamp;
                    wifi_hle_ext.next_sync = timestamp + frame_dur;
                    wifi_hle_ext.client_poll_until = 0;
                }
            }
        }
        if (kind == NDS_WIRELESS_RX_HOST_COMMAND &&
            (flags & 0x800fu) == 0x800cu &&
            wifi_mp_client_reply(bus, packet, (size_t)bytes, timestamp)) {
            if (net->wireless_wait_for_mp_ack) {
                wifi_diag.mp_client_ack_wait++;
                if (!net->wireless_wait_for_mp_ack(
                        nds_platform_default()->user, timestamp))
                    wifi_diag.mp_client_ack_timeout++;
            }
        }
    }
}

static int wifi_is_wire_mp_ack(const uint8_t *packet, int bytes)
{
    return bytes >= 12 + 32 && wifi_rd16(packet + 12u) == 0x0218u &&
        memcmp(packet + 12u + 4u, "\x03\x09\xbf\x00\x00\x03", 6) == 0;
}

static uint16_t wifi_client_deliver_rx(bus_t *bus, uint8_t *packet, int bytes,
                                       nds_wireless_rx_kind_t kind)
{
    unsigned local_channel;

    wifi_hle_ext.client_sync_timeouts = 0;
    wifi_diag.rx_net++;
    if (kind == NDS_WIRELESS_RX_HOST_COMMAND)
        wifi_diag.rx_mp_command++;
    else if (bytes >= 12 + 24)
        wifi_diag_count_management(packet + 12u, 0);

    local_channel = wifi_transport_channel(bus);
    if (bytes > 9 && packet[9] != local_channel) {
        wifi_diag.rx_channel_remap++;
        packet[9] = (uint8_t)local_channel;
    }
    return wifi_queue_rx(bus, packet, (size_t)bytes, 0);
}

static void wifi_receive_host_lockstep(bus_t *bus)
{
    uint8_t *packet = wifi_mp_host_packet.data;
    uint64_t timestamp;
    nds_wireless_rx_kind_t kind;
    const nds_platform_network_t *net = &nds_platform_default()->network;
    uint16_t flags;
    int bytes;

    if (wifi_hle_ext.us_timestamp < wifi_hle_ext.next_sync ||
        wifi_rx_transfer.active || wifi_com_active(bus) ||
        !net->wireless_receive_host_packet ||
        (wifi_rd16(WIFI_REG(bus, 0x03c)) & 0x0200u) ||
        !(wifi_rd16(WIFI_REG(bus, 0x030)) & 0x8000u))
        return;

    /* During association the guest has no active reply slot yet. Follow
     * the host clock until the guest first programs the negotiated AID,
     * then keep lockstep time-sync even if the guest toggles W_AID_LOW. */
    if (wifi_hle_ext.association_aid &&
        (wifi_rd16(WIFI_REG(bus, 0x028)) & 15u) == wifi_hle_ext.association_aid)
        wifi_hle_ext.aid_configured = 1u;
    int associated = wifi_hle_ext.aid_configured != 0u;
    int use_adaptive_window =
        (wifi_hle_get_experiments() & (WIFI_EXP_ADAPTIVE_4MS | WIFI_EXP_ADAPTIVE_8MS)) != 0u &&
        net->wireless_adaptive_pacing &&
        net->wireless_adaptive_pacing(nds_platform_default()->user);
    for (int pulls = 0; pulls < 4 && !wifi_mp_host_packet.bytes; pulls++) {
        int slot_armed = (wifi_rd16(WIFI_REG(bus, 0x094)) & 0x8000u) != 0;
        int poll_nonblock = associated && use_adaptive_window &&
            wifi_hle_ext.us_timestamp < wifi_hle_ext.client_poll_until &&
            (!wifi_hle_ext.client_used_slot || !slot_armed ||
             wifi_hle_ext.us_timestamp + 3200u < wifi_hle_ext.client_poll_until);
        int wait = !poll_nonblock;
        bytes = net->wireless_receive_host_packet(
            nds_platform_default()->user, packet, sizeof(wifi_mp_host_packet.data),
            &wifi_mp_host_packet.timestamp, &wifi_mp_host_packet.kind, wait);
        if (bytes <= 0) {
            if (!wait && !bytes)
                return;
            wifi_hle_ext.next_sync = wifi_hle_ext.us_timestamp + 20000u;
            if (++wifi_hle_ext.client_sync_timeouts >= 10u)
                wifi_leave_mp_client();
            return;
        }
        wifi_mp_host_packet.bytes = bytes;
        wifi_mp_host_packet.reply_wait_until = 0;
    }
    if (!wifi_mp_host_packet.bytes)
        return;
    timestamp = wifi_mp_host_packet.timestamp;
    if (associated && timestamp > wifi_hle_ext.us_timestamp) {
        /* The host is ahead in emulated time. Let the guest execute until the
         * packet is due, keeping the rest of the receive queue in order. */
        wifi_diag.cmd_defer++;
        wifi_hle_ext.next_sync = timestamp;
        return;
    }
    if (associated && wifi_hle_ext.client_used_slot &&
        wifi_mp_host_packet.kind == NDS_WIRELESS_RX_HOST_COMMAND) {
        uint16_t cur_aid = wifi_rd16(WIFI_REG(bus, 0x028)) & 0x0fu;
        uint16_t mask = wifi_mp_host_packet.bytes >= 12 + 28 ?
            wifi_rd16(packet + 12u + 26u) : 0;
        if (cur_aid && (mask & (1u << cur_aid))) {
            int slot_armed = (wifi_rd16(WIFI_REG(bus, 0x094)) & 0x8000u) != 0;
            if (!slot_armed) {
                if (!wifi_mp_host_packet.reply_wait_until)
                    wifi_mp_host_packet.reply_wait_until =
                        wifi_hle_ext.us_timestamp + 4000u;
                if (wifi_hle_ext.us_timestamp < wifi_mp_host_packet.reply_wait_until) {
                    wifi_hle_ext.next_sync = wifi_hle_ext.us_timestamp + 64u;
                    return;
                }
                wifi_diag.reply_wait_miss++;
            } else if (wifi_mp_host_packet.reply_wait_until) {
                wifi_diag.reply_wait_hit++;
            }
        }
    }
    kind = wifi_mp_host_packet.kind;
    bytes = wifi_mp_host_packet.bytes;
    wifi_mp_host_packet.bytes = 0;
    wifi_mp_host_packet.reply_wait_until = 0;

    if (bytes >= 12 + 24 && (wifi_rd16(packet + 12u) & 0x00ffu) != 0x0080u)
        wifi_hle_ext.client_poll_until = 0;

    wifi_flush_client_reply_irq(bus);
    flags = wifi_client_deliver_rx(bus, packet, bytes, kind);
    if (bytes >= 12 + 24) {
        uint16_t fc = wifi_rd16(packet + 12u);
        uint16_t frame_type = fc & 0x00ffu;
        if (frame_type == 0x00c0u) {
            wifi_leave_mp_client();
            return;
        }
        uint64_t rx_ts = timestamp > wifi_hle_ext.us_timestamp ?
            timestamp : wifi_hle_ext.us_timestamp;
        wifi_hle_ext.us_timestamp = rx_ts;
        uint32_t frame_dur = (uint32_t)wifi_rd16(packet + 10u) *
            (packet[8] == 0x14u ? 4u : 8u);
        uint64_t next_sync = rx_ts + frame_dur;
        if (kind == NDS_WIRELESS_RX_HOST_COMMAND && bytes >= 12 + 28 &&
            (flags & 0x800fu) == 0x800cu) {
            uint64_t delta = (wifi_hle_ext.last_client_cmd_ts &&
                timestamp > wifi_hle_ext.last_client_cmd_ts) ?
                (timestamp - wifi_hle_ext.last_client_cmd_ts) : 0;
            uint8_t prev_steady = wifi_hle_ext.client_steady_60hz;
            wifi_hle_ext.client_steady_60hz =
                (delta >= 14000u && delta <= 19500u) ? 1u : 0u;
            wifi_hle_ext.last_client_cmd_ts = timestamp;
            if ((wifi_hle_get_experiments() & WIFI_EXP_RADIO_TRACE) &&
                prev_steady != wifi_hle_ext.client_steady_60hz &&
                wifi_hle_ext.trace_count < 48u) {
                char trace_msg[128];
                wifi_hle_ext.trace_count++;
                snprintf(trace_msg, sizeof(trace_msg),
                    "SeedlessDS: wifi trace steady=%u delta=%llu",
                    wifi_hle_ext.client_steady_60hz,
                    (unsigned long long)delta);
                nds_platform_default()->log(nds_platform_default()->user,
                                            NDS_LOG_INFO, trace_msg);
            }

            (void)wifi_mp_client_reply(bus, packet, (size_t)bytes, timestamp);
            next_sync = rx_ts + wifi_mp_command_airtime(packet);
        } else if (wifi_is_wire_mp_ack(packet, bytes)) {
            uint32_t runahead = 0;
            memcpy(&runahead, packet, sizeof(runahead));
            if (runahead > 200000u)
                runahead = 200000u;
            /* Allow the client to listen again within one DS frame after a
             * successful exchange. A retry keeps the host's original timing. */
            if (runahead > WIFI_MP_FRAME_US && !wifi_rd16(packet + 12u + 26u) &&
                net->wireless_adaptive_pacing &&
                net->wireless_adaptive_pacing(nds_platform_default()->user))
                runahead = WIFI_MP_FRAME_US;
            next_sync += runahead;
            /* After a successful ACK the client can execute while listening
             * for the next command. Bound drift against host time, even when
             * successive packets arrive late. Never speculate on an ACK. */
            if (!wifi_rd16(packet + 12u + 26u))
                wifi_hle_ext.client_poll_until = timestamp + WIFI_MP_FRAME_US;
        }
        wifi_hle_ext.next_sync = next_sync;
    }
}

static void wifi_ap_receive(bus_t *bus)
{
    uint8_t ethernet[2048];
    uint8_t packet[2048];
    const nds_platform_network_t *net = &nds_platform_default()->network;
    int bytes;
    uint8_t *frame = packet + 12;
    size_t frame_len;

    if (!net->ethernet_enabled || !net->ethernet_enabled(nds_platform_default()->user) ||
        !net->ethernet_receive || wifi_hle_state(bus)[0] < 2u ||
        !(wifi_rd16(WIFI_REG(bus, 0x030)) & 0x8000u))
        return;
    bytes = net->ethernet_receive(nds_platform_default()->user,
                                  ethernet, sizeof(ethernet));
    if (bytes < 14 || bytes > (int)sizeof(ethernet) - 34)
        return;

    /* Synthetic From-DS data frame with the DS SNAP encapsulation. */
    memset(packet, 0, sizeof(packet));
    packet[8] = 0x14;
    packet[9] = 6;
    frame_len = (size_t)bytes + 22u;
    wifi_wr16(packet + 10, (uint16_t)frame_len);
    wifi_wr16(frame, 0x0208u);
    memcpy(frame + 4, ethernet, 6);       /* destination */
    memcpy(frame + 10, ap_mac, 6);        /* BSSID */
    memcpy(frame + 16, ethernet + 6, 6);  /* source */
    wifi_wr16(frame + 22, wifi_rd16(wifi_hle_state(bus) + 2u));
    wifi_wr16(wifi_hle_state(bus) + 2u,
        (uint16_t)((wifi_rd16(wifi_hle_state(bus) + 2u) + 0x10u) & 0xfff0u));
    memcpy(frame + 24, "\xaa\xaa\x03\x00\x00\x00", 6);
    memcpy(frame + 30, ethernet + 12, (size_t)bytes - 12u);
    memset(frame + 30u + ((size_t)bytes - 12u), 0xef, 4u);
    wifi_queue_rx(bus, packet, 12u + frame_len, 0);
}

void wifi_hle_tick(bus_t *bus)
{
    uint64_t cycles = bus->machine ? bus->machine->sched.cycles : 0;
    uint64_t previous = wifi_rd64(wifi_hle_state(bus) + 4u);
    uint64_t elapsed_cycles;
    uint64_t elapsed_us;
    /* Back-to-back multiplayer slots are shorter than a millisecond. */
    if (cycles >= previous && cycles - previous < WIFI_TICK_MIN_CYCLES &&
        !(wifi_rd16(WIFI_REG(bus, 0x030)) & 0x8000u) &&
        !(wifi_rd16(WIFI_REG(bus, 0x0e8)) & 1u) &&
        !wifi_hle_ext.is_mp_client && !wifi_hle_state(bus)[1])
        return;
    elapsed_cycles = cycles >= previous ? cycles - previous : 0;
    uint64_t scaled = elapsed_cycles * UINT64_C(1000000) +
        (cycles >= previous ? wifi_hle_ext.us_fraction : 0);
    elapsed_us = scaled / WIFI_SCHED_CYCLES_PER_SEC;
    wifi_hle_ext.us_fraction = scaled % WIFI_SCHED_CYCLES_PER_SEC;
    wifi_hle_ext.us_timestamp += elapsed_us;
    if (wifi_hle_ext.client_reply_irq_at &&
        wifi_hle_ext.us_timestamp >= wifi_hle_ext.client_reply_irq_at)
        wifi_flush_client_reply_irq(bus);
    if (cycles >= previous) {
        wifi_rx_progress(bus, elapsed_cycles);
        wifi_power_tick(bus, elapsed_cycles);
    }
    wifi_wr64(wifi_hle_state(bus) + 4u, cycles);
    wifi_beacon_tick(bus, elapsed_cycles, elapsed_us);
    if (wifi_hle_ext.is_mp_client) {
        wifi_receive_host_lockstep(bus);
    } else {
        wifi_receive_one(bus, NDS_WIRELESS_RX_FRAME);
        wifi_receive_one(bus, NDS_WIRELESS_RX_HOST_COMMAND);
    }
    wifi_mp_collect_replies(bus);
    /* Requests written while an MP command is outstanding stay in
     * W_TXReqRead. Re-run the hardware arbiter after command completion so
     * those deferred slots can start without requiring another guest write. */
    wifi_fire_tx(bus);
    wifi_ap_beacon(bus);
    wifi_ap_receive(bus);
    {
        unsigned channel = wifi_current_channel(bus);
        if (wifi_diag.last_channel && channel != wifi_diag.last_channel)
            wifi_diag.channel_changes++;
        wifi_diag.last_channel = channel;
        wifi_diag_log(bus, channel);
    }
}

void wifi_hle_reset(bus_t *bus)
{
    const firmware_header_t *fw =
        (const firmware_header_t *)bus->firmware_image;
    uint16_t id = 0x1440;
    if (fw->console_type == 0x20)
        id = 0xc340;
    memset(bus->arm7_io_scratch, 0, 0x2000);
    memset(bus->wifi_regs, 0, sizeof(bus->wifi_regs));
    memset(&wifi_diag, 0, sizeof(wifi_diag));
    memset(&wifi_rx_transfer, 0, sizeof(wifi_rx_transfer));
    memset(&wifi_hle_ext, 0, sizeof(wifi_hle_ext));
    wifi_mp_host_packet.bytes = 0;
    wifi_mp_host_packet.reply_wait_until = 0;
    wifi_hle_ext.random = 1u;
    memset(WIFI_HLE_TIMER_STATE(bus), 0, 32u);
    (bus->wifi_regs + 0x400u)[0x00] = 0x6d;
    (bus->wifi_regs + 0x400u)[0x5d] = 0x01;
    (bus->wifi_regs + 0x400u)[0x64] = 0xff;
    memset(wifi_hle_state(bus), 0, 32u);
    wifi_wr16(wifi_hle_state(bus) + 2u, 0x0120u);
    wifi_wr16(wifi_hle_state(bus) + 30u, 0xffffu);
    wifi_wr16(WIFI_REG(bus, 0x000), id);
    wifi_wr16(WIFI_REG(bus, 0x036), 1);
    memset(WIFI_REG(bus, 0x018), 0xff, 6);
    memset(WIFI_REG(bus, 0x020), 0xff, 6);
    memcpy(WIFI_REG(bus, 0x018), fw->mac_address, 6);
}

void wifi_mmio_write16(bus_t *bus, uint32_t off, uint16_t value)
{
    uint16_t mid = value;
    if (off >= sizeof(bus->wifi_regs) - 1u)
        return;
    if (off >= 0x380u && off < 0x400u)
        return;
    if (off == 0x158u && (value & 0x3000u) == 0x1000u) {
        unsigned id = value & 0x7fu;
        if (!wifi_bb_readonly(id))
            bus->wifi_regs[0x400u + id] = bus->wifi_regs[0x15au];
    }
    if (off == 0x17cu) { /* W_RFData2: execute the RF serial transaction. */
        uint8_t *fw = bus->firmware_image;
        uint16_t data1 = wifi_rd16(WIFI_REG(bus, 0x17e));
        wifi_wr16(WIFI_REG(bus, 0x17c), mid);
        if (fw[0x40] == 3u) {
            unsigned id = (data1 >> 8) & 0x3fu;
            unsigned command = mid & 0x0fu;
            if (command == 6u) {
                wifi_wr16(WIFI_REG(bus, 0x17e),
                    (uint16_t)((data1 & 0xff00u) | (wifi_rf_read(bus, id) & 0xffu)));
            } else if (command == 5u) {
                wifi_rf_write(bus, id, data1 & 0xffu);
            }
        } else {
            unsigned id = (mid >> 2) & 0x1fu;
            if (mid & 0x0080u) {
                uint32_t data = wifi_rf_read(bus, id);
                wifi_wr16(WIFI_REG(bus, 0x17e), (uint16_t)data);
                wifi_wr16(WIFI_REG(bus, 0x17c),
                    (uint16_t)((mid & 0xfffcu) | ((data >> 16) & 3u)));
            } else {
                wifi_rf_write(bus, id, data1 | ((uint32_t)(mid & 3u) << 16));
            }
        }
        return;
    }
    if (off < 0x400u) {
        switch (off) {
        case 0x006: wifi_diag.guest_w006 = value; break;
        case 0x030: wifi_diag.guest_w030 = value; break;
        case 0x038: wifi_diag.guest_w038 = value; break;
        case 0x080: wifi_diag.guest_w080 = value; break;
        case 0x08c: wifi_diag.guest_w08c = value; break;
        case 0x11c: wifi_diag.guest_w11c = value; break;
        default: break;
        }
        switch (off & 0x3ffeu) {
        case 0x000: return; /* W_ID is read only. */
        case 0x004: {
            uint16_t old = wifi_rd16(WIFI_REG(bus, 0x004));
            wifi_wr16(WIFI_REG(bus, 0x004), mid & 1u);
            if (!(old & 1u) && (mid & 1u))
                wifi_wr16(WIFI_REG(bus, 0x27c), 5u);
            else if ((old & 1u) && !(mid & 1u))
                wifi_wr16(WIFI_REG(bus, 0x27c), 10u);
            if ((old ^ mid) & 1u)
                wifi_update_power_status(bus, 0);
            if (mid & 0x2000u) {
                wifi_wr16(WIFI_REG(bus, 0x056), 0);
                wifi_wr16(WIFI_REG(bus, 0x0c0), 0);
                wifi_wr16(WIFI_REG(bus, 0x0c4), 0);
                wifi_wr16(WIFI_REG(bus, 0x1a4), 0);
                wifi_wr16(WIFI_REG(bus, 0x278), 0x000fu);
            }
            if (mid & 0x4000u) {
                static const struct { uint16_t reg, value; } defaults[] = {
                    { 0x006, 0 }, { 0x008, 0 }, { 0x00a, 0 },
                    { 0x018, 0 }, { 0x01a, 0 }, { 0x01c, 0 },
                    { 0x020, 0 }, { 0x022, 0 }, { 0x024, 0 },
                    { 0x028, 0 }, { 0x02a, 0 }, { 0x02c, 0x0707 },
                    { 0x02e, 0 }, { 0x050, 0x4000 }, { 0x052, 0x4800 },
                    { 0x084, 0 }, { 0x0bc, 1 }, { 0x0d0, 0x0401 },
                    { 0x0d4, 1 }, { 0x0e0, 8 }, { 0x0ec, 0x3f03 },
                    { 0x194, 0 }, { 0x198, 0 }, { 0x1a2, 1 },
                    { 0x224, 3 }, { 0x230, 0x0047 }
                };
                for (unsigned i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++)
                    wifi_wr16(WIFI_REG(bus, defaults[i].reg), defaults[i].value);
                wifi_hle_ext.block_beacon_irq14 = 0;
                wifi_leave_mp_client();
                wifi_rx_transfer.active = 0;
                wifi_hle_state(bus)[1] = 0;
                wifi_wr16(wifi_hle_state(bus) + 30u, 0xffffu);
            }
            return;
        }
        case 0x006: {
            mid &= 0x007fu;
            wifi_wr16(WIFI_REG(bus, 0x006), mid);
            if (wifi_rd16(WIFI_REG(bus, 0x038)) & 2u) {
                unsigned mode = mid & 7u;
                uint16_t down = wifi_rd16(WIFI_REG(bus, 0x048));
                if (mode == 1u)
                    down |= 2u;
                else if (mode == 2u)
                    down = 3u;
                wifi_wr16(WIFI_REG(bus, 0x048), down);
                if (mode != 3u)
                    wifi_wr16(WIFI_REG(bus, 0x03c),
                              wifi_rd16(WIFI_REG(bus, 0x03c)) & 0x0300u);
                wifi_update_power_status(bus, 0);
            }
            return;
        }
        case 0x028:
            wifi_diag.guest_aid_writes++;
            wifi_diag.guest_aid_last = mid & 0x000fu;
            if (wifi_hle_ext.is_mp_client && wifi_hle_ext.association_aid &&
                (mid & 0x000fu) == wifi_hle_ext.association_aid)
                wifi_hle_ext.aid_configured = 1u;
            wifi_wr16(WIFI_REG(bus, 0x028), mid & 0x000fu);
            return;
        case 0x02a:
            wifi_diag.guest_aid_full_last = mid & 0x07ffu;
            wifi_wr16(WIFI_REG(bus, 0x02a), mid & 0x07ffu);
            return;
        case 0x0e8:
            wifi_wr16(WIFI_REG(bus, 0x0e8), mid & 1u);
            return;
        case 0x0ea:
            if (mid & 2u)
                wifi_trigger_irq14(bus, 2);
            wifi_wr16(WIFI_REG(bus, 0x0ea), mid & 1u);
            return;
        case 0x0f8: case 0x0fa: case 0x0fc: case 0x0fe: {
            uint64_t counter = wifi_rd64(WIFI_HLE_US_COUNTER(bus));
            unsigned shift = (off - 0x0f8u) * 8u;
            counter = (counter & ~(UINT64_C(0xffff) << shift)) |
                ((uint64_t)mid << shift);
            wifi_wr64(WIFI_HLE_US_COUNTER(bus), counter);
            wifi_wr64(WIFI_HLE_US_FRACTION(bus), 0);
            wifi_wr64(WIFI_REG(bus, 0x0f8), counter);
            return;
        }
        case 0x0f0:
            wifi_hle_ext.us_compare =
                (wifi_hle_ext.us_compare & ~UINT64_C(0xffff)) |
                (uint64_t)(mid & 0xfc00u);
            if (mid & 1u)
                wifi_hle_ext.block_beacon_irq14 = 1u;
            wifi_wr16(WIFI_REG(bus, 0x0f0), mid & 0xfc00u);
            return;
        case 0x0f2: case 0x0f4: case 0x0f6: {
            unsigned shift = (off - 0x0f0u) * 8u;
            wifi_hle_ext.us_compare =
                (wifi_hle_ext.us_compare & ~(UINT64_C(0xffff) << shift)) |
                ((uint64_t)mid << shift);
            wifi_wr16(WIFI_REG(bus, off), mid);
            return;
        }
        case 0x118:
            wifi_diag.guest_cmd_count_writes++;
            wifi_hle_ext.cmd_counter = (uint32_t)mid * 10u;
            wifi_wr16(WIFI_REG(bus, 0x118), mid);
            return;
        case 0x080: /* W_TXSlotBeacon is scheduled by W_BeaconCount1. */
            wifi_wr16(WIFI_REG(bus, 0x080), mid);
            wifi_hle_ext.is_mp_host = (mid & 0x8000u) != 0;
            wifi_notify_mp_host();
            return;
        case 0x058: case 0x062:
            if (off == 0x058u)
                wifi_diag.guest_rx_addr_writes++;
            wifi_wr16(WIFI_REG(bus, off), mid & 0x1ffeu);
            return;
        case 0x056: case 0x05a: case 0x05c: case 0x064: case 0x06c:
        case 0x076:
            wifi_wr16(WIFI_REG(bus, off), mid & 0x0fffu);
            return;
        case 0x068:
            wifi_wr16(WIFI_REG(bus, 0x068), mid & 0x1ffeu);
            return;
        case 0x074:
            wifi_wr16(WIFI_REG(bus, 0x074), mid & 0x1ffeu);
            return;
        case 0x010: /* W_IF: write one to clear. */
            wifi_diag.guest_if_clears++;
            wifi_wr16(WIFI_REG(bus, 0x010), wifi_rd16(WIFI_REG(bus, 0x010)) & (uint16_t)~mid);
            return;
        case 0x012:
            wifi_diag.guest_ie_writes++;
            {
                uint16_t old_enabled = wifi_rd16(WIFI_REG(bus, 0x010)) &
                                       wifi_rd16(WIFI_REG(bus, 0x012));
            wifi_wr16(WIFI_REG(bus, 0x012), mid);
                wifi_notify_irq(bus, old_enabled);
            }
            return;
        case 0x21c:
            {
                uint16_t old_enabled = wifi_rd16(WIFI_REG(bus, 0x010)) &
                                       wifi_rd16(WIFI_REG(bus, 0x012));
            wifi_wr16(WIFI_REG(bus, 0x010),
                wifi_rd16(WIFI_REG(bus, 0x010)) | (mid & 0xfbffu));
                wifi_notify_irq(bus, old_enabled);
            }
            return;
        case 0x030:
            if (mid & 1u) wifi_wr16(WIFI_REG(bus, 0x054), wifi_rd16(WIFI_REG(bus, 0x056)));
            if (mid & 0x0080u) {
                wifi_diag.reply_promotes++;
                wifi_wr16(WIFI_REG(bus, 0x098), wifi_rd16(WIFI_REG(bus, 0x094)));
                wifi_wr16(WIFI_REG(bus, 0x094), 0);
            }
            wifi_wr16(WIFI_REG(bus, 0x030), mid & 0xff0eu);
            if (mid & 0x8000u) wifi_fire_tx(bus);
            return;
        case 0x070: {
            uint16_t address = wifi_rd16(WIFI_REG(bus, 0x068)) & 0x1ffeu;
            wifi_wr16(bus->arm7_io_scratch + address, mid);
            address = (uint16_t)((address + 2u) & 0x1ffeu);
            if (address == (wifi_rd16(WIFI_REG(bus, 0x074)) & 0x1ffeu))
                address = (uint16_t)((address + ((wifi_rd16(WIFI_REG(bus, 0x076)) & 0x0fffu) << 1)) & 0x1ffeu);
            wifi_wr16(WIFI_REG(bus, 0x068), address);
            if (wifi_rd16(WIFI_REG(bus, 0x06c))) {
                uint16_t count = wifi_rd16(WIFI_REG(bus, 0x06c)) - 1u;
                wifi_wr16(WIFI_REG(bus, 0x06c), count);
                if (!count) wifi_raise(bus, 1u << 8);
            }
            return;
        }
        case 0x0ac:
            wifi_wr16(WIFI_REG(bus, 0x0b0), wifi_rd16(WIFI_REG(bus, 0x0b0)) & (uint16_t)~mid);
            return;
        case 0x0ae:
            wifi_wr16(WIFI_REG(bus, 0x0b0), wifi_rd16(WIFI_REG(bus, 0x0b0)) | mid);
            wifi_fire_tx(bus);
            return;
        case 0x090:
            if (!wifi_hle_ext.cmd_counter)
                mid = (mid & 0x7fffu) | (wifi_rd16(WIFI_REG(bus, 0x090)) & 0x8000u);
            /* fall through */
        case 0x0a0: case 0x0a4: case 0x0a8:
            wifi_wr16(WIFI_REG(bus, off), mid);
            wifi_fire_tx(bus);
            return;
        case 0x094:
            if (mid & 0x8000u) wifi_diag.reply_arm_writes++;
            wifi_wr16(WIFI_REG(bus, 0x094), mid);
            return;
        case 0x098: case 0x0b0: case 0x0b6: case 0x0b8:
        case 0x054: case 0x15c: case 0x15e: case 0x180:
        case 0x19c: case 0x1a8: case 0x1ac: case 0x1c4:
        case 0x210: case 0x214: case 0x268:
            return;
        case 0x0b4:
            if (mid & 1u) wifi_wr16(WIFI_REG(bus, 0x0a0), wifi_rd16(WIFI_REG(bus, 0x0a0)) & 0x7fffu);
            if (mid & 2u) wifi_wr16(WIFI_REG(bus, 0x090), wifi_rd16(WIFI_REG(bus, 0x090)) & 0x7fffu);
            if (mid & 4u) wifi_wr16(WIFI_REG(bus, 0x0a4), wifi_rd16(WIFI_REG(bus, 0x0a4)) & 0x7fffu);
            if (mid & 8u) wifi_wr16(WIFI_REG(bus, 0x0a8), wifi_rd16(WIFI_REG(bus, 0x0a8)) & 0x7fffu);
            if (mid & 0x40u) wifi_wr16(WIFI_REG(bus, 0x098), wifi_rd16(WIFI_REG(bus, 0x098)) & 0x7fffu);
            if (mid & 0x80u) {
                wifi_wr16(WIFI_REG(bus, 0x094), wifi_rd16(WIFI_REG(bus, 0x094)) & 0x7fffu);
                wifi_diag.reply_resets++;
            }
            wifi_wr16(WIFI_REG(bus, 0x0b4), 0);
            return;
        case 0x060:
            if (wifi_rd16(WIFI_REG(bus, 0x05c))) {
                uint16_t count = wifi_rd16(WIFI_REG(bus, 0x05c)) - 1u;
                wifi_wr16(WIFI_REG(bus, 0x05c), count);
                if (!count) wifi_raise(bus, 1u << 9);
            }
            return;
        case 0x036:
            wifi_wr16(WIFI_REG(bus, 0x036), mid & 3u);
            if (!(mid & 1u) && nds_platform_default()->network.wireless_start)
                nds_platform_default()->network.wireless_start(nds_platform_default()->user);
            else if ((mid & 1u) && nds_platform_default()->network.wireless_stop) {
                wifi_leave_mp_client();
                nds_platform_default()->network.wireless_stop(nds_platform_default()->user);
            }
            return;
        case 0x038: {
            wifi_wr16(WIFI_REG(bus, 0x038), mid & 3u);
            if (mid & 2u) {
                unsigned mode = wifi_rd16(WIFI_REG(bus, 0x006)) & 7u;
                uint16_t down = wifi_rd16(WIFI_REG(bus, 0x048));
                if (mode == 1u)
                    down |= 2u;
                else if (mode == 2u)
                    down = 3u;
                wifi_wr16(WIFI_REG(bus, 0x048), down);
                wifi_update_power_status(bus, 0);
            }
            return;
        }
        case 0x03c: {
            uint16_t state = wifi_rd16(WIFI_REG(bus, 0x03c));
            if ((wifi_rd16(WIFI_REG(bus, 0x006)) & 7u) != 3u)
                return;
            mid = (state & 0x0300u) | (mid & 3u);
            if ((mid & 0x0300u) == 0x0200u)
                mid &= (uint16_t)~1u;
            else
                mid &= (uint16_t)~2u;
            if (!(mid & 0x0200u))
                mid &= (uint16_t)~0x0100u;
            wifi_wr16(WIFI_REG(bus, 0x03c), mid);
            wifi_update_power_status(bus, 0);
            return;
        }
        case 0x040:
            wifi_wr16(WIFI_REG(bus, 0x040), mid & 0x8001u);
            wifi_update_power_status(bus, 0);
            return;
        case 0x048: {
            uint16_t down = mid & 3u;
            wifi_wr16(WIFI_REG(bus, 0x048), down);
            if (wifi_rd16(WIFI_REG(bus, 0x038)) & 2u) {
                unsigned mode = wifi_rd16(WIFI_REG(bus, 0x006)) & 7u;
                if (mode == 1u)
                    down |= 2u;
                else if (mode == 2u)
                    down = 3u;
                wifi_wr16(WIFI_REG(bus, 0x048), down);
            }
            wifi_update_power_status(bus, 0);
            return;
        }
        default: break;
        }
    }
    wifi_wr16(bus->wifi_regs + (off & 0x3ffeu), mid);
}

static void *const io_cache_write_handlers[3] = {
    (void *)io_reg_cache_write8,
    (void *)io_reg_cache_write16,
    (void *)io_reg_cache_write32,
};

void io_write_port16(unsigned char *state, uint32_t dir, uint32_t value)
{
    bus_t *bus = (bus_t *)state;
    uint32_t addr = dir & 0x7ffeu;
    uint16_t mid = (uint16_t)value;

    if (addr >= 0x4000u && addr < 0x6000u) {
        memcpy(bus->arm7_io_scratch + (addr & 0x1ffeu), &mid, 2);
        return;
    }
    if (addr >= 0x2000u && addr < 0x4000u)
        return;

    wifi_mmio_write16(bus, addr & 0x0fffu, mid);
}

void io_write_port32(unsigned char *state, uint32_t dir, uint32_t value)
{
    io_write_port16(state, dir, value & 0xffffu);
    io_write_port16(state, dir + 2u, value >> 16);
}

int io_reg_read_returns_zero(long a0, long a1, long a2, long a3, long a4, long a5, long a6, long a7) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    (void)a4; (void)a5; (void)a6; (void)a7;
    return 0;
}

#define PORTS_TABLE  0xfb5b8
#define REG_15C    0xfb710
#define TABLE_15C      0xfb9b8

unsigned int io_read_port16(const uint8_t *state, unsigned int dir) {

    unsigned addr = dir & 0x7ffeu;
    unsigned off = addr & 0x0fffu;
    int activeread = addr < 0x1000u;

    if (addr >= 0x4000u && addr < 0x6000u) {
        uint16_t v;
        wifi_diag.guest_wifi_ram_reads++;
        __builtin_memcpy(&v, ((const bus_t *)state)->arm7_io_scratch + (addr & 0x1ffeu), 2);
        return v;
    }
    if (addr >= 0x2000u && addr < 0x4000u)
        return 0xffffu;

    if ((int)off > 0x15b) {
        if (off == 0x180) return 0;
        if (off == 0x15e) return 0;
        if (off == 0x15c) {
            uint16_t v;
            __builtin_memcpy(&v, state + REG_15C, 2);
            if ((v & 0x7000) != 0x6000) return 0;
            return state[TABLE_15C + (v & 0x7f)];
        }
    }

    if (off < 0x400u) {
        if (off >= 0x380u)
            return 0;
        if (off == 0x044u) {
            uint16_t r = wifi_hle_ext.random;
            if (!r) r = 1u;
            r = (uint16_t)((r & 1u) ^ (((r & 0x3ffu) << 1) | (r >> 10)));
            wifi_hle_ext.random = r;
            return r;
        }
        if (off == 0x0b6u)
            return wifi_rd16(WIFI_REG((const bus_t *)state, 0x0b6u)) & 0x001fu;
        if (off == 0x0bcu)
            return wifi_rd16(WIFI_REG((const bus_t *)state, 0x0bcu)) & 0x0003u;
        if (off == 0x118u)
            return (wifi_hle_ext.cmd_counter + 9u) / 10u;
        if (off >= 0x1d0u && off <= 0x1deu && !(off & 1u)) {
            bus_t *bus = (bus_t *)state;
            uint16_t value = wifi_rd16(WIFI_REG(bus, off));
            wifi_wr16(WIFI_REG(bus, off), 0);
            return value;
        }
        if (off == 0x060u && activeread) {
            bus_t *bus = (bus_t *)state;
            wifi_diag.guest_rx_fifo_reads++;
            uint16_t address = wifi_rd16(WIFI_REG(bus, 0x058)) & 0x1ffeu;
            uint16_t begin = wifi_rd16(WIFI_REG(bus, 0x050)) & 0x1ffeu;
            uint16_t end = wifi_rd16(WIFI_REG(bus, 0x052)) & 0x1ffeu;
            uint16_t value = wifi_rd16(bus->arm7_io_scratch + address);
            address = (uint16_t)((address + 2u) & 0x1ffeu);
            if (address == end) address = begin;
            if (address == (wifi_rd16(WIFI_REG(bus, 0x062)) & 0x1ffeu)) {
                address = (uint16_t)(address +
                    ((wifi_rd16(WIFI_REG(bus, 0x064)) & 0x0fffu) << 1));
                if (address >= end) address = (uint16_t)(address + begin - end);
            }
            wifi_wr16(WIFI_REG(bus, 0x058), address & 0x1ffeu);
            wifi_wr16(WIFI_REG(bus, 0x060), value);
            if (wifi_rd16(WIFI_REG(bus, 0x05c))) {
                uint16_t count = wifi_rd16(WIFI_REG(bus, 0x05c)) - 1u;
                wifi_wr16(WIFI_REG(bus, 0x05c), count);
                if (!count) wifi_raise(bus, 1u << 9);
            }
            return value;
        }
        if (off == 0x010u)
            wifi_diag.guest_if_reads++;
        else if (off == 0x054u)
            wifi_diag.guest_rx_cursor_reads++;
        uint16_t v;
        __builtin_memcpy(&v, ((const bus_t *)state)->wifi_regs + off, 2);
        return v;
    }
    {
        uint16_t v;
        __builtin_memcpy(&v, state + PORTS_TABLE + off, 2);
        return v;
    }
}

uint32_t io_read_port32(const uint8_t *state, uint32_t dir)
{
    uint32_t lo = io_read_port16(state, dir) & 0xffffu;
    uint32_t hi = io_read_port16(state, dir + 2u) & 0xffffu;
    return lo | (hi << 16);
}
#undef PORTS_TABLE
#undef REG_15C
#undef TABLE_15C

int io_read32_unmapped_zero(long a0, long a1, long a2, long a3, long a4, long a5, long a6, long a7) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    (void)a4; (void)a5; (void)a6; (void)a7;
    return 0;
}

int32_t io_exmemcnt_gba_slot_arm9_mask_byte(const unsigned char *obj, uint32_t dir) {
    (void)dir;
    uint32_t b = obj[0x1b274];
    return (int32_t)((b >> 7) - 1u);
}

int io_exmemcnt_gba_slot_arm9_mask_word(unsigned char *cpu, uint32_t dir) {
    (void)dir;
    uint32_t v = *(uint32_t *)&((bus_t *)cpu)->io_mirror[0].exmemcnt;
    return (int32_t)((v >> 7) & 1) - 1;
}

int32_t io_exmemcnt_gba_slot_arm7_mask(const unsigned char *obj, uint32_t dir) {
    (void)dir;
    uint32_t v;
    memcpy(&v, &((const bus_t *)obj)->io_mirror[0].exmemcnt, 4);
    return -(int32_t)((v >> 7) & 1u);
}

int io_exmemcnt_gba_slot_arm7_mask_clone(unsigned char *cpu, uint32_t dir) {
    (void)dir;
    uint32_t v = *(uint32_t *)&((bus_t *)cpu)->io_mirror[0].exmemcnt;
    return (int32_t)(v << 24) >> 31;
}

int io_exmemcnt_gba_slot_arm9_mask(unsigned char *cpu, uint32_t dir) {
    (void)dir;
    uint32_t v = ((bus_t *)cpu)->io_mirror[0].exmemcnt;
    return (int32_t)((v >> 7) & 1) - 1;
}

int32_t io_exmemcnt_gba_slot_arm7_mask_clone2(const unsigned char *obj, uint32_t dir) {
    (void)dir;
    uint32_t v;
    memcpy(&v, &((const bus_t *)obj)->io_mirror[0].exmemcnt, 4);
    return -(int32_t)((v >> 7) & 1u);
}

uint64_t io_slot2_backup_read8(const unsigned char *ctx, uint32_t dir) {
    unsigned char *sub;
    sub = (uint8_t *)((bus_t *)ctx)->cart;
    return cart_slot2_backup_read_byte(&((cart_t *)sub)->slot2, dir);
}

int io_slot2_backup_read16_zero(long a0, long a1, long a2, long a3, long a4, long a5, long a6, long a7) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    (void)a4; (void)a5; (void)a6; (void)a7;
    return 0;
}

int io_slot2_backup_read32_zero(long a0, long a1, long a2, long a3, long a4, long a5, long a6, long a7) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    (void)a4; (void)a5; (void)a6; (void)a7;
    return 0;
}

void io_slot2_backup_write8(uint8_t *ctx, uint32_t dir, uint32_t value) {

    uint8_t *sub;
    sub = (uint8_t *)((bus_t *)ctx)->cart;

    cart_slot2_backup_write_byte(&((cart_t *)sub)->slot2, dir, value);
}

uint64_t io_slot2_backup_write16_ignore(uint64_t x0)
{
    return x0;
}

uint64_t io_slot2_backup_write32_ignore(uint64_t x0)
{
    return x0;
}

int32_t io_slot2_gpio_read8_idle(uint64_t param_1, uint32_t param_2) {
    (void)param_1;

    if ((param_2 & 1) != 0) {
        return -1;
    }
    return -3;
}

int io_slot2_gpio_read16_idle(long a0, long a1, long a2, long a3, long a4, long a5, long a6, long a7) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    (void)a4; (void)a5; (void)a6; (void)a7;
    return 0xfffd;
}

int io_slot2_gpio_read32_idle(long a0, long a1, long a2, long a3, long a4, long a5, long a6, long a7) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    (void)a4; (void)a5; (void)a6; (void)a7;
    return (int)0xfffdfffd;
}


void io_slot2_gpio_write8(uint8_t *ctx, uint64_t param_2, uint32_t param_3) {
    (void)param_2;

    uint8_t *sub;
    sub = (uint8_t *)((bus_t *)ctx)->cart;

    cart_slot2_gpio_set_bit1(&((cart_t *)sub)->slot2.gpio, param_3);
}


void io_slot2_gpio_write16(uint8_t *ctx, uint64_t param_2, uint32_t param_3) {
    (void)param_2;

    uint8_t *sub;
    sub = (uint8_t *)((bus_t *)ctx)->cart;

    cart_slot2_gpio_set_bit1(&((cart_t *)sub)->slot2.gpio, param_3);
}


void io_slot2_gpio_write32(uint8_t *ctx, uint64_t param_2, uint32_t param_3) {
    (void)param_2;

    uint8_t *sub1;
    sub1 = (uint8_t *)((bus_t *)ctx)->cart;

    cart_slot2_gpio_set_bit1(&((cart_t *)sub1)->slot2.gpio, param_3);

    uint8_t *sub2;
    sub2 = (uint8_t *)((bus_t *)ctx)->cart;

    cart_slot2_gpio_set_bit1(&((cart_t *)sub2)->slot2.gpio, param_3 >> 16);
}

int32_t io_slot2_serial_read8_idle(uint64_t param_1, uint32_t param_2) {

    (void)param_1;

    if ((param_2 & 1u) != 0u)
        return (int32_t)0xfffffffc;

    return (int32_t)0xffffffff;
}

uint32_t io_slot2_serial_read16_idle(void)
{
    return 0xfcffu;
}

unsigned int io_slot2_serial_read32_idle(void) {
    return 0xfcfffcffu;
}

uint64_t io_slot2_serial_read8_pop(const unsigned char *ctx) {
    unsigned char *sub;
    sub = (uint8_t *)((bus_t *)ctx)->cart;
    return cart_slot2_queue_pop_2bit(&((cart_t *)sub)->slot2.sensor);
}


uint32_t io_slot2_serial_read16_pop(uint8_t *ctx) {

    uint8_t *sub;
    sub = (uint8_t *)((bus_t *)ctx)->cart;

    uint32_t r = cart_slot2_queue_pop_2bit(&((cart_t *)sub)->slot2.sensor);
    return r & 0xffu;
}


uint32_t io_slot2_serial_read32_pop(uint8_t *ctx) {

    uint8_t *sub;
    sub = (uint8_t *)((bus_t *)ctx)->cart;

    uint32_t r = cart_slot2_queue_pop_2bit(&((cart_t *)sub)->slot2.sensor);

    return r & 0xffu;
}

uint32_t io_slot2_open_bus_read8(void)
{
    return 0xffu;
}

unsigned int io_slot2_open_bus_read16(void)
{
    return 0xffffu;
}

int io_slot2_open_bus_read32(long a0, long a1, long a2, long a3, long a4, long a5, long a6, long a7) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    (void)a4; (void)a5; (void)a6; (void)a7;
    return -1;
}


uint32_t io_slot2_serial_read8_field(uint8_t *ctx, uint32_t param_2) {

    uint8_t *sub;
    sub = (uint8_t *)((bus_t *)ctx)->cart;

    uint32_t v = param_2 & 0xfu;
    return cart_slot2_descriptor_next_field(&((cart_t *)sub)->slot2.sensor, v);
}

typedef uint32_t (*fn_queue)(slot2_sensor_t *);


uint32_t io_slot2_serial_read32_pop_pair(uint8_t *ctx) {

    fn_queue queue_pop = cart_slot2_queue_pop_2bit;

    uint32_t r1 = queue_pop(&((bus_t *)ctx)->cart->slot2.sensor) & 0xffu;

    uint32_t r2 = queue_pop(&((bus_t *)ctx)->cart->slot2.sensor) & 0xffu;

    return r1 | (r2 << 16);
}

#define CACHE_OFF    0x15870
#define POINTERS_OFF 0xfba68
#define WRITER_OFF 0x50014
typedef void (*fn_writer)(gpu2d_engine_t *, uint32_t, uint32_t, uint32_t, uint32_t);

void io_reg_cache_write8(unsigned char *state, uint32_t dir, uint32_t value) {

    uint32_t idx = dir & 0x7ff;
    unsigned char *cache = state + CACHE_OFF + idx;

    if (*cache == (uint8_t)value) return;

    unsigned char **pointers = (unsigned char **)(state + POINTERS_OFF);
    unsigned char *first = pointers[0];
    unsigned char *second = pointers[1];

    uint16_t extra;
    __builtin_memcpy(&extra, first + 20, 2);

    gpu2d_engine_t *dest = (dir & 0x400) ? &((gpu_t *)second)->engine[1]
                                            : &((gpu_t *)second)->engine[0];

    fn_writer write_fn = gpu2d_deferred_capture_queue_push;
    write_fn(dest, idx | 0x200000u, (uint8_t)value, 1u, extra);

    *cache = (uint8_t)value;
}
#undef CACHE_OFF
#undef POINTERS_OFF
#undef WRITER_OFF

#define MARK_OFF     0xfbff8
#define SENTINEL_OFF 0x27874
#define ORIGIN_OFF    0x15070
#define CACHE_OFF     0x15870
#define TABLE_SIZE     0x800
#define AUX_OFF       0xfbfe0
#define TEMPLATE_OFF 0x133a60
#define POINTERS_OFF  0xfba68
#define MARK_ADDR     0x200000u

void io_reg_cache_write8_init(uint8_t *state, unsigned dir, unsigned value) {

    void *mark;
    memcpy(&mark, state + MARK_OFF, 8);

    if (mark != (void *)io_reg_cache_write8) {
        uint8_t *table = state + CACHE_OFF;
        memcpy(table, state + ORIGIN_OFF, TABLE_SIZE);

        const uint8_t *template =
            (const uint8_t *)io_cache_write_handlers;
        uint8_t *aux = state + AUX_OFF;

        aux[80] = 0;
        memcpy(aux, &table, 8);
        memcpy(state + MARK_OFF + 16, template + 16, 8);
        memcpy(state + MARK_OFF, template, 16);

    }

    unsigned idx = dir & 0x7ff;
    uint8_t *cache = state + CACHE_OFF + idx;

    uint8_t prev = *cache;
    if (prev == (uint8_t)value) return;

    uint8_t original = (uint8_t)value;

    void **pointers = (void **)(state + POINTERS_OFF);
    uint8_t *first = (uint8_t *)pointers[0];
    uint8_t *second = (uint8_t *)pointers[1];

    uint16_t extra;
    memcpy(&extra, first + 20, 2);

    uint8_t *dest = ((dir & 0x400) == 0) ? (uint8_t *)&((gpu_t *)second)->engine[0]
                                            : (uint8_t *)&((gpu_t *)second)->engine[1];

    gpu2d_deferred_capture_queue_push((gpu2d_engine_t *)((gpu2d_engine_t *)(dest)), (uint32_t)idx | MARK_ADDR,
                       (uint32_t)(value & 0xffu), 1u, (uint32_t)extra);

    *cache = original;
}
#undef MARK_OFF
#undef SENTINEL_OFF
#undef ORIGIN_OFF
#undef CACHE_OFF
#undef TABLE_SIZE
#undef AUX_OFF
#undef TEMPLATE_OFF
#undef POINTERS_OFF
#undef MARK_ADDR

#define MARK_OFF   0xfbff8u
#define OFF_VT16    0xfc000u
#define OFF_VT32    0xfc008u
#define SELF_OFF    0xfbfe0u
#define FLAG_OFF    0xfc030u
#define CACHE_OFF   0x15870u
#define DEFAULT_OFF 0x15070u
#define CACHE_SIZE   0x800u
#define FIXED_TABLE  0x133a60u
#define MARK_874   0x27874u

uint32_t io_reg_cache_read8_init(unsigned char *state, uint32_t dir)
{

    void *mark = rd_ptr(state + MARK_OFF);

    if (mark != (void *)io_reg_cache_write8) {

        memcpy(state + CACHE_OFF, state + DEFAULT_OFF, CACHE_SIZE);

        state[FLAG_OFF] = 0;

        wr_ptr(state + SELF_OFF, state + CACHE_OFF);

        wr64(state + OFF_VT32,
            rd64((const void *)((const uint8_t *)io_cache_write_handlers + 16)));

        wr64(state + MARK_OFF,
            rd64((const void *)io_cache_write_handlers));
        wr64(state + OFF_VT16,
            rd64((const void *)((const uint8_t *)io_cache_write_handlers + 8)));
    }

    return state[(dir & 0x7ffu) + CACHE_OFF];
}
#undef MARK_OFF
#undef OFF_VT16
#undef OFF_VT32
#undef SELF_OFF
#undef FLAG_OFF
#undef CACHE_OFF
#undef DEFAULT_OFF
#undef CACHE_SIZE
#undef FIXED_TABLE
#undef MARK_874

#define CACHE_OFF    0x15870
#define POINTERS_OFF 0xfba68
#define WRITER_OFF 0x50014
typedef void (*fn_writer_35)(gpu2d_engine_t *, uint32_t, uint32_t, uint32_t, uint32_t);

void io_reg_cache_write16(uint8_t *state, unsigned dir, unsigned value) {

    unsigned idx = dir & 0x7ff;
    uint8_t *cache = state + CACHE_OFF + idx;

    uint16_t prev;
    __builtin_memcpy(&prev, cache, 2);
    if (prev == (uint16_t)value) return;

    void **pointers = (void **)(state + POINTERS_OFF);
    uint8_t *first = (uint8_t *)pointers[0];
    uint8_t *second = (uint8_t *)pointers[1];

    uint16_t extra;
    __builtin_memcpy(&extra, first + 20, 2);

    gpu2d_engine_t *dest = (dir & 0x400) ? &((gpu_t *)second)->engine[1]
                                      : &((gpu_t *)second)->engine[0];

    fn_writer_35 write_fn = gpu2d_deferred_capture_queue_push;
    write_fn(dest, idx | 0x200000u, value & 0xffffu, 2u, extra);

    uint16_t updated = (uint16_t)value;
    __builtin_memcpy(cache, &updated, 2);
}
#undef CACHE_OFF
#undef POINTERS_OFF
#undef WRITER_OFF

#define MARK_OFF     0xfbff8
#define SENTINEL_OFF 0x27874
#define ORIGIN_OFF    0x15070
#define CACHE_OFF     0x15870
#define TABLE_SIZE     0x800
#define AUX_OFF       0xfbfe0
#define TEMPLATE_OFF 0x133a60
#define POINTERS_OFF  0xfba68
#define MARK_ADDR     0x200000u
#define WRITER_OFF  0x50014
typedef void (*fn_writer_36)(gpu2d_engine_t *, uint32_t, uint32_t, uint32_t, uint32_t);

void io_reg_cache_write16_init(uint8_t *state, unsigned dir, unsigned value) {

    void *mark;
    memcpy(&mark, state + MARK_OFF, 8);
    if (mark != (void *)io_reg_cache_write8) {
        uint8_t *table = state + CACHE_OFF;
        memcpy(table, state + ORIGIN_OFF, TABLE_SIZE);

        const uint8_t *template = (const uint8_t *)io_cache_write_handlers;
        uint8_t *aux = state + AUX_OFF;

        aux[80] = 0;
        memcpy(aux, &table, 8);
        memcpy(state + MARK_OFF + 16, template + 16, 8);
        memcpy(state + MARK_OFF, template, 16);
    }

    unsigned idx = dir & 0x7ff;
    uint8_t *cache = state + CACHE_OFF + idx;

    uint16_t prev;
    memcpy(&prev, cache, 2);
    if (prev == (uint16_t)value) return;

    void **pointers = (void **)(state + POINTERS_OFF);
    uint8_t *first = (uint8_t *)pointers[0];
    uint8_t *second = (uint8_t *)pointers[1];

    uint16_t extra;
    memcpy(&extra, first + 20, 2);

    void *dest = (dir & 0x400) ? (void *)&((gpu_t *)second)->engine[1]
                                  : (void *)&((gpu_t *)second)->engine[0];

    fn_writer_36 write_fn = gpu2d_deferred_capture_queue_push;
    write_fn(dest, idx | MARK_ADDR, value & 0xffffu, 2u, extra);

    uint16_t updated = (uint16_t)value;
    memcpy(cache, &updated, 2);
}
#undef MARK_OFF
#undef SENTINEL_OFF
#undef ORIGIN_OFF
#undef CACHE_OFF
#undef TABLE_SIZE
#undef AUX_OFF
#undef TEMPLATE_OFF
#undef POINTERS_OFF
#undef MARK_ADDR
#undef WRITER_OFF

#define MARK_OFF   0xfbff8u
#define OFF_VT16    0xfc000u
#define OFF_VT32    0xfc008u
#define SELF_OFF    0xfbfe0u
#define FLAG_OFF    0xfc030u
#define CACHE_OFF   0x15870u
#define DEFAULT_OFF 0x15070u
#define CACHE_SIZE   0x800u
#define FIXED_TABLE  0x133a60u
#define MARK_874   0x27874u

uint32_t io_reg_cache_read16_init(unsigned char *state, uint32_t dir)
{

    static void *(*s_memcpy)(void *, const void *, size_t);
    if (!s_memcpy)
        s_memcpy = (void *(*)(void *, const void *, size_t))sym_libc_memcpy;

    void *mark = rd_ptr(state + MARK_OFF);

    if (mark != (void *)io_reg_cache_write8) {

        s_memcpy(state + CACHE_OFF, state + DEFAULT_OFF, CACHE_SIZE);

        uint64_t t0 = rd64((const void *)io_cache_write_handlers);
        uint64_t t8 = rd64((const void *)((const uint8_t *)io_cache_write_handlers + 8));
        uint64_t t16 = rd64((const void *)((const uint8_t *)io_cache_write_handlers + 16));

        state[FLAG_OFF] = 0;

        wr_ptr(state + SELF_OFF, state + CACHE_OFF);

        wr64(state + OFF_VT32, t16);

        wr64(state + MARK_OFF, t0);
        wr64(state + OFF_VT16, t8);
    }

    uint32_t idx = dir & 0x7ffu;

    return (uint32_t)rd16(state + CACHE_OFF + idx);
}
#undef MARK_OFF
#undef OFF_VT16
#undef OFF_VT32
#undef SELF_OFF
#undef FLAG_OFF
#undef CACHE_OFF
#undef DEFAULT_OFF
#undef CACHE_SIZE
#undef FIXED_TABLE
#undef MARK_874

#define CACHE_OFF    0x15870
#define POINTERS_OFF 0xfba68
#define WRITER_OFF 0x50014
typedef void (*fn_writer_38)(gpu2d_engine_t *, uint32_t, uint32_t, uint32_t, uint32_t);

void io_reg_cache_write32(uint8_t *state, unsigned dir, unsigned value) {

    unsigned idx = dir & 0x7ff;
    uint8_t *cache = state + CACHE_OFF + idx;

    uint32_t prev;
    __builtin_memcpy(&prev, cache, 4);
    if (prev == value) return;

    void **pointers = (void **)(state + POINTERS_OFF);
    uint8_t *first = (uint8_t *)pointers[0];
    uint8_t *second = (uint8_t *)pointers[1];

    uint16_t extra;
    __builtin_memcpy(&extra, first + 20, 2);

    void *dest = (dir & 0x400) ? (void *)&((gpu_t *)second)->engine[1]
                                  : (void *)&((gpu_t *)second)->engine[0];

    fn_writer_38 write_fn = gpu2d_deferred_capture_queue_push;
    write_fn(dest, idx | 0x200000u, value, 4u, extra);

    __builtin_memcpy(cache, &value, 4);
}
#undef CACHE_OFF
#undef POINTERS_OFF
#undef WRITER_OFF

#define MARK_OFF    0xfbff8
#define SENTINEL_OFF 0x27874
#define ORIGIN_OFF   0x15070
#define CACHE_OFF    0x15870
#define TABLE_SIZE    0x800
#define AUX_OFF      0xfbfe0
#define TEMPLATE_OFF 0x133a60
#define POINTERS_OFF 0xfba68
#define WRITER_OFF 0x50014
typedef void (*fn_writer_39)(gpu2d_engine_t *, uint32_t, uint32_t, uint32_t, uint32_t);

void io_reg_cache_write32_init(uint8_t *state, unsigned dir, unsigned value) {

    void *mark;
    memcpy(&mark, state + MARK_OFF, 8);
    if (mark != (void *)io_reg_cache_write8) {
        uint8_t *table = state + CACHE_OFF;
        memcpy(table, state + ORIGIN_OFF, TABLE_SIZE);

        const uint8_t *template = (const uint8_t *)io_cache_write_handlers;
        uint8_t *aux = state + AUX_OFF;

        aux[80] = 0;
        memcpy(aux, &table, 8);
        memcpy(state + MARK_OFF + 16, template + 16, 8);
        memcpy(state + MARK_OFF, template, 16);
    }

    unsigned idx = dir & 0x7ff;
    uint8_t *cache = state + CACHE_OFF + idx;

    uint32_t prev;
    memcpy(&prev, cache, 4);
    if (prev == value) return;

    void **pointers = (void **)(state + POINTERS_OFF);
    uint8_t *first = (uint8_t *)pointers[0];
    uint8_t *second = (uint8_t *)pointers[1];

    uint16_t extra;
    memcpy(&extra, first + 20, 2);

    void *dest = (dir & 0x400) ? (void *)&((gpu_t *)second)->engine[1]
                                  : (void *)&((gpu_t *)second)->engine[0];

    fn_writer_39 write_fn = gpu2d_deferred_capture_queue_push;
    write_fn(dest, idx | 0x200000u, value, 4u, extra);

    memcpy(cache, &value, 4);
}
#undef MARK_OFF
#undef SENTINEL_OFF
#undef ORIGIN_OFF
#undef CACHE_OFF
#undef TABLE_SIZE
#undef AUX_OFF
#undef TEMPLATE_OFF
#undef POINTERS_OFF
#undef WRITER_OFF

#define MARK_OFF   0xfbff8u
#define OFF_VT16    0xfc000u
#define OFF_VT32    0xfc008u
#define SELF_OFF    0xfbfe0u
#define FLAG_OFF    0xfc030u
#define CACHE_OFF   0x15870u
#define DEFAULT_OFF 0x15070u
#define CACHE_SIZE   0x800u
#define FIXED_TABLE  0x133a60u
#define MARK_874   0x27874u

uint32_t io_bank15870_read32_lazy_init(unsigned char *state, uint32_t dir)
{

    static void *(*s_memcpy)(void *, const void *, size_t);
    if (!s_memcpy)
        s_memcpy = (void *(*)(void *, const void *, size_t))sym_libc_memcpy;

    void *mark = rd_ptr(state + MARK_OFF);

    if (mark != (void *)io_reg_cache_write8) {

        s_memcpy(state + CACHE_OFF, state + DEFAULT_OFF, CACHE_SIZE);

        uint64_t t0  = rd64((const void *)io_cache_write_handlers);
        uint64_t t8  = rd64((const void *)((const uint8_t *)io_cache_write_handlers + 8));
        uint64_t t16 = rd64((const void *)((const uint8_t *)io_cache_write_handlers + 16));

        state[FLAG_OFF] = 0;

        wr_ptr(state + SELF_OFF, state + CACHE_OFF);

        wr64(state + OFF_VT32, t16);

        wr64(state + MARK_OFF, t0);
        wr64(state + OFF_VT16, t8);
    }

    uint32_t idx = dir & 0x7ffu;

    return rd32(state + CACHE_OFF + idx);
}
#undef MARK_OFF
#undef OFF_VT16
#undef OFF_VT32
#undef SELF_OFF
#undef FLAG_OFF
#undef CACHE_OFF
#undef DEFAULT_OFF
#undef CACHE_SIZE
#undef FIXED_TABLE
#undef MARK_874
