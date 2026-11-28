#include <libretro.h>
#include "network.h"

#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "melonds_lan.h"

extern void *seedless_nat_new(void);
extern void seedless_nat_free(void *ctx);
extern int32_t seedless_nat_input(void *ctx, const uint8_t *data, size_t len);
extern int32_t seedless_nat_receive(void *ctx, uint8_t *out, size_t capacity);

#define WIFI_PACKET_CAPACITY 8192u
#define WIFI_PACKET_QUEUE 32u
#define WIFI_WIRE_MAGIC 0x534c4453u /* "SDLS" */
/* Emulated DS radio replies are expected immediately. Lockstep mode holds the
 * emulation thread longer at MP radio boundaries so latency-sensitive titles
 * (e.g. Mario Hoops 3-on-3) do not time out over LAN/Wi-Fi. */
#define WIFI_MP_REPLY_WAIT_LOCKSTEP_MIN_MS 120u
#define WIFI_MP_REPLY_WAIT_LOCKSTEP_MAX_MS 250u
#define WIFI_MP_REPLY_WAIT_REALTIME_MS 50u
#define WIFI_MP_STEADY_THRESHOLD 120u
#define WIFI_MP_SKIP_COOLDOWN_FRAMES 10u
#define WIFI_MP_JITTER_CAP_MIN_MS 24u
#define WIFI_MP_JITTER_CAP_MAX_MS 35u
#define WIFI_MP_CLIENT_JITTER_CAP_MS 32u

typedef struct wifi_packet {
    uint8_t kind;
    uint8_t reserved;
    uint16_t aid;
    uint64_t timestamp;
    struct timespec queued_at;
    size_t length;
    uint8_t data[WIFI_PACKET_CAPACITY];
} wifi_packet_t;

typedef struct wifi_wire_header {
    uint32_t magic;
    uint8_t version;
    uint8_t kind;
    uint16_t aid;
    uint64_t timestamp;
    uint32_t length;
} __attribute__((packed)) wifi_wire_header_t;

static pthread_mutex_t queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rx_cond;
static pthread_once_t rx_cond_once = PTHREAD_ONCE_INIT;
static clockid_t rx_cond_clock = CLOCK_REALTIME;
static wifi_packet_t rx_queue[WIFI_PACKET_QUEUE];
static wifi_packet_t tx_queue[WIFI_PACKET_QUEUE];
static unsigned rx_read, rx_write, rx_count;
static unsigned tx_read, tx_write, tx_count;
static int wifi_enabled;
static _Atomic int internet_enabled;
static _Atomic int melonds_transport;
static _Atomic int lockstep_mode = 1;
static _Atomic int melonds_begin_requested;
static _Atomic int mp_wait_active;
static _Atomic int tx_pending_count;
static _Atomic int session_active_flag;
static _Atomic uint64_t mp_rtt_ewma_us = 50000u;
static unsigned mp_reply_wait_ms(void);
static retro_log_printf_t melonds_log_cb;
static int session_started;
static unsigned session_generation;
static struct {
    uint64_t timestamp;
    unsigned generation;
    struct timespec deadline;
    int initialized;
    int expired;
} mp_reply_wait;
static unsigned mp_host_steady_streak;
static unsigned mp_host_skip_cooldown;
static unsigned mp_client_steady_streak;
static unsigned mp_client_skip_cooldown;
static uint16_t local_client_id;
static uint8_t local_wireless_mac[6];
static retro_netpacket_send_t netpacket_send;
static retro_netpacket_poll_receive_t netpacket_poll_receive;
static struct {
    uint64_t tx_enqueued;
    uint64_t tx_sent;
    uint64_t tx_gated;
    uint64_t tx_queue_wait_total_us;
    uint64_t tx_queue_wait_max_us;
    uint64_t rx_callbacks;
    uint64_t rx_queued;
    uint64_t rx_delivered;
    uint64_t rx_dropped;
    uint64_t rx_malformed;
    uint64_t mp_reply_wait_count;
    uint64_t mp_reply_wait_total_us;
    uint64_t mp_reply_wait_max_us;
    uint64_t mp_reply_wait_timeouts;
    uint64_t mp_ack_wait_count;
    uint64_t mp_ack_wait_total_us;
    uint64_t mp_ack_wait_max_us;
    uint64_t mp_ack_wait_timeouts;
    uint64_t client_cmd_wait_count;
    uint64_t client_cmd_wait_total_us;
    uint64_t client_cmd_wait_max_us;
    uint64_t client_ack_wait_count;
    uint64_t client_ack_wait_total_us;
    uint64_t client_ack_wait_max_us;
    uint64_t client_ack_wait_timeouts;
} network_diag;
static struct timespec network_diag_last_ts;

static void *nat_context;

static void initialize_rx_cond(void)
{
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) != 0) {
        pthread_cond_init(&rx_cond, NULL);
        return;
    }
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0) {
        rx_cond_clock = CLOCK_MONOTONIC;
        pthread_cond_init(&rx_cond, &attr);
    } else {
        pthread_cond_init(&rx_cond, NULL);
    }
    pthread_condattr_destroy(&attr);
}

static uint64_t elapsed_us(const struct timespec *start,
                          const struct timespec *end)
{
    int64_t sec = (int64_t)end->tv_sec - (int64_t)start->tv_sec;
    int64_t nsec = (int64_t)end->tv_nsec - (int64_t)start->tv_nsec;
    int64_t total = sec * INT64_C(1000000) + nsec / 1000;
    return total > 0 ? (uint64_t)total : 0;
}

static void melonds_log(int level, const char *message)
{
    static const char *const names[] = { "DEBUG", "INFO", "WARN", "ERROR" };
    const char *name = level >= 0 && level < 4 ? names[level] : "LOG";
    /* Some minimal libretro frontends accept the variadic logger signature
     * but print only its format string. Keep a fully formatted stderr trace
     * so HLE/network diagnostics remain readable there too. */
    fprintf(stderr, "[SeedlessDS %s] %s\n", name, message ? message : "");
    fflush(stderr);
    if (melonds_log_cb)
        melonds_log_cb(level, "%s", message);
}

static void platform_log(void *user, int level, const char *message)
{
    (void)user;
    melonds_log(level, message);
}

static void receive_melonds_packet(uint8_t kind, uint16_t aid,
                                   uint64_t timestamp, const void *data,
                                   size_t length)
{
    wifi_packet_t *packet;
    if ((!data && length) || length > WIFI_PACKET_CAPACITY ||
        kind > NDS_WIRELESS_TX_CLIENT_REPLY)
        return;
    pthread_mutex_lock(&queue_mutex);
    if (rx_count == WIFI_PACKET_QUEUE) {
        pthread_mutex_unlock(&queue_mutex);
        return;
    }
    packet = &rx_queue[rx_write];
    packet->kind = kind;
    packet->aid = aid;
    packet->timestamp = timestamp;
    packet->length = length;
    if (length)
        memcpy(packet->data, data, length);
    rx_write = (rx_write + 1u) % WIFI_PACKET_QUEUE;
    rx_count++;
    pthread_mutex_unlock(&queue_mutex);
}

static int ethernet_send(void *user, const void *data, size_t length)
{
    (void)user;
    if (!atomic_load(&internet_enabled) || !data || length > WIFI_PACKET_CAPACITY)
        return -1;
    if (!nat_context)
        nat_context = seedless_nat_new();
    return nat_context ? seedless_nat_input(nat_context, data, length) : -1;
}

static int ethernet_receive(void *user, void *data, size_t capacity)
{
    (void)user;
    if (!atomic_load(&internet_enabled) || !data)
        return 0;
    if (!nat_context)
        nat_context = seedless_nat_new();
    return nat_context ? seedless_nat_receive(nat_context, data, capacity) : 0;
}

static int ethernet_enabled(void *user)
{
    (void)user;
    return atomic_load(&internet_enabled);
}

static void receive_packet(const void *buf, size_t length, uint16_t client_id)
{
    wifi_wire_header_t h;
    const uint8_t *bytes = (const uint8_t *)buf;
    size_t payload_len;
    wifi_packet_t *packet;
    if (!buf || length < sizeof(h)) {
        pthread_mutex_lock(&queue_mutex);
        network_diag.rx_malformed++;
        pthread_mutex_unlock(&queue_mutex);
        return;
    }
    memcpy(&h, bytes, sizeof(h));
    if (h.magic != WIFI_WIRE_MAGIC || h.version != 1) {
        pthread_mutex_lock(&queue_mutex);
        network_diag.rx_malformed++;
        pthread_mutex_unlock(&queue_mutex);
        return;
    }
    payload_len = h.length;
    if (payload_len > WIFI_PACKET_CAPACITY || payload_len != length - sizeof(h) ||
        h.kind > NDS_WIRELESS_TX_ACK) {
        pthread_mutex_lock(&queue_mutex);
        network_diag.rx_malformed++;
        pthread_mutex_unlock(&queue_mutex);
        return;
    }

    pthread_mutex_lock(&queue_mutex);
    if (!session_started || client_id == local_client_id) {
        network_diag.rx_dropped++;
        pthread_mutex_unlock(&queue_mutex);
        return;
    }
    if (rx_count == WIFI_PACKET_QUEUE) {
        network_diag.rx_dropped++;
        pthread_mutex_unlock(&queue_mutex);
        return;
    }
    packet = &rx_queue[rx_write];
    packet->kind = h.kind;
    packet->aid = h.aid;
    packet->timestamp = h.timestamp;
    packet->length = payload_len;
    memcpy(packet->data, bytes + sizeof(h), payload_len);
    rx_write = (rx_write + 1u) % WIFI_PACKET_QUEUE;
    rx_count++;
    network_diag.rx_callbacks++;
    network_diag.rx_queued++;
    pthread_cond_broadcast(&rx_cond);
    pthread_mutex_unlock(&queue_mutex);
}

static void start_session(uint16_t client_id, retro_netpacket_send_t send,
                          retro_netpacket_poll_receive_t poll_receive)
{
    pthread_mutex_lock(&queue_mutex);
    local_client_id = client_id;
    netpacket_send = send;
    netpacket_poll_receive = poll_receive;
    session_started = send != NULL;
    session_generation++;
    mp_reply_wait.initialized = mp_reply_wait.expired = 0;
    mp_host_steady_streak = mp_host_skip_cooldown = 0;
    mp_client_steady_streak = mp_client_skip_cooldown = 0;
    rx_count = tx_count = 0;
    rx_read = rx_write = tx_read = tx_write = 0;
    atomic_store(&tx_pending_count, 0);
    atomic_store(&session_active_flag, send != NULL);
    pthread_cond_broadcast(&rx_cond);
    pthread_mutex_unlock(&queue_mutex);
}

static void stop_session(void)
{
    pthread_mutex_lock(&queue_mutex);
    session_started = 0;
    session_generation++;
    mp_reply_wait.initialized = mp_reply_wait.expired = 0;
    mp_host_steady_streak = mp_host_skip_cooldown = 0;
    mp_client_steady_streak = mp_client_skip_cooldown = 0;
    local_client_id = 0;
    netpacket_send = NULL;
    netpacket_poll_receive = NULL;
    rx_count = tx_count = 0;
    atomic_store(&tx_pending_count, 0);
    atomic_store(&session_active_flag, 0);
    pthread_cond_broadcast(&rx_cond);
    pthread_mutex_unlock(&queue_mutex);
}

static bool accept_client(uint16_t client_id)
{
    (void)client_id;
    return true;
}

static void disconnect_client(uint16_t client_id)
{
    (void)client_id;
}

static void poll_session(void)
{
    retro_netpacket_poll_receive_t poll_receive;
    pthread_mutex_lock(&queue_mutex);
    poll_receive = netpacket_poll_receive;
    pthread_mutex_unlock(&queue_mutex);
    if (poll_receive)
        poll_receive();
}

void seedless_network_pump(void)
{
    wifi_packet_t packet;
    retro_netpacket_send_t send;
    retro_netpacket_poll_receive_t poll_receive;
    int active;

    if (atomic_load(&melonds_transport)) {
        int enabled;
        pthread_mutex_lock(&queue_mutex);
        enabled = wifi_enabled;
        pthread_mutex_unlock(&queue_mutex);
        seedless_melonds_lan_pump(enabled,
                                  atomic_load(&melonds_begin_requested));
    } else {
        atomic_store(&melonds_begin_requested, 0);
        seedless_melonds_lan_pump(0, 0);
        pthread_mutex_lock(&queue_mutex);
        poll_receive = netpacket_poll_receive;
        pthread_mutex_unlock(&queue_mutex);
        if (poll_receive)
            poll_receive();
    }

    int sent_any = 0;

    for (;;) {
        pthread_mutex_lock(&queue_mutex);
        active = atomic_load(&melonds_transport) ?
            (wifi_enabled && seedless_melonds_lan_ready()) :
            (session_started && netpacket_send != NULL);
        send = netpacket_send;
        if (!active || tx_count == 0) {
            pthread_mutex_unlock(&queue_mutex);
            break;
        }
        packet = tx_queue[tx_read];
        tx_read = (tx_read + 1u) % WIFI_PACKET_QUEUE;
        tx_count--;
        atomic_store(&tx_pending_count, (int)tx_count);
        pthread_mutex_unlock(&queue_mutex);

        struct timespec send_now;
        clock_gettime(CLOCK_MONOTONIC, &send_now);
        uint64_t qwait = elapsed_us(&packet.queued_at, &send_now);

        if (atomic_load(&melonds_transport)) {
            (void)seedless_melonds_lan_send(packet.kind, packet.aid,
                                            packet.timestamp, packet.data,
                                            packet.length);
        } else {
            uint8_t wire[sizeof(wifi_wire_header_t) + WIFI_PACKET_CAPACITY];
            wifi_wire_header_t h;
            h.magic = WIFI_WIRE_MAGIC;
            h.version = 1;
            h.kind = packet.kind;
            h.aid = packet.aid;
            h.timestamp = packet.timestamp;
            h.length = (uint32_t)packet.length;
            memcpy(wire, &h, sizeof(h));
            memcpy(wire + sizeof(h), packet.data, packet.length);
            send(RETRO_NETPACKET_RELIABLE | RETRO_NETPACKET_FLUSH_HINT,
                 wire, sizeof(h) + packet.length, RETRO_NETPACKET_BROADCAST);
            sent_any = 1;
        }
        pthread_mutex_lock(&queue_mutex);
        network_diag.tx_sent++;
        network_diag.tx_queue_wait_total_us += qwait;
        if (qwait > network_diag.tx_queue_wait_max_us)
            network_diag.tx_queue_wait_max_us = qwait;
        pthread_mutex_unlock(&queue_mutex);
    }

    if (sent_any && !atomic_load(&melonds_transport)) {
        pthread_mutex_lock(&queue_mutex);
        poll_receive = netpacket_poll_receive;
        pthread_mutex_unlock(&queue_mutex);
        if (poll_receive)
            poll_receive();
    }

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (network_diag_last_ts.tv_sec == 0 && network_diag_last_ts.tv_nsec == 0) {
        network_diag_last_ts = now;
    } else if (elapsed_us(&network_diag_last_ts, &now) >= UINT64_C(2000000)) {
        struct {
            uint64_t tx_enqueued, tx_sent, tx_gated;
            uint64_t tx_queue_wait_total_us, tx_queue_wait_max_us;
            uint64_t rx_callbacks, rx_queued, rx_delivered;
            uint64_t rx_dropped, rx_malformed;
            uint64_t reply_wait_count, reply_wait_total_us;
            uint64_t reply_wait_max_us, reply_wait_timeouts;
            uint64_t ack_wait_count, ack_wait_total_us;
            uint64_t ack_wait_max_us, ack_wait_timeouts;
            uint64_t client_cmd_wait_count, client_cmd_wait_total_us;
            uint64_t client_cmd_wait_max_us;
            uint64_t client_ack_wait_count, client_ack_wait_total_us;
            uint64_t client_ack_wait_max_us, client_ack_wait_timeouts;
        } stats;
        int session;
        int enabled;
        uint16_t client_id;
        char message[768];
        network_diag_last_ts = now;
        pthread_mutex_lock(&queue_mutex);
        stats.tx_enqueued = network_diag.tx_enqueued;
        stats.tx_sent = network_diag.tx_sent;
        stats.tx_gated = network_diag.tx_gated;
        stats.tx_queue_wait_total_us = network_diag.tx_queue_wait_total_us;
        stats.tx_queue_wait_max_us = network_diag.tx_queue_wait_max_us;
        stats.rx_callbacks = network_diag.rx_callbacks;
        stats.rx_queued = network_diag.rx_queued;
        stats.rx_delivered = network_diag.rx_delivered;
        stats.rx_dropped = network_diag.rx_dropped;
        stats.rx_malformed = network_diag.rx_malformed;
        stats.reply_wait_count = network_diag.mp_reply_wait_count;
        stats.reply_wait_total_us = network_diag.mp_reply_wait_total_us;
        stats.reply_wait_max_us = network_diag.mp_reply_wait_max_us;
        stats.reply_wait_timeouts = network_diag.mp_reply_wait_timeouts;
        stats.ack_wait_count = network_diag.mp_ack_wait_count;
        stats.ack_wait_total_us = network_diag.mp_ack_wait_total_us;
        stats.ack_wait_max_us = network_diag.mp_ack_wait_max_us;
        stats.ack_wait_timeouts = network_diag.mp_ack_wait_timeouts;
        stats.client_cmd_wait_count = network_diag.client_cmd_wait_count;
        stats.client_cmd_wait_total_us = network_diag.client_cmd_wait_total_us;
        stats.client_cmd_wait_max_us = network_diag.client_cmd_wait_max_us;
        stats.client_ack_wait_count = network_diag.client_ack_wait_count;
        stats.client_ack_wait_total_us = network_diag.client_ack_wait_total_us;
        stats.client_ack_wait_max_us = network_diag.client_ack_wait_max_us;
        stats.client_ack_wait_timeouts = network_diag.client_ack_wait_timeouts;
        memset(&network_diag, 0, sizeof(network_diag));
        session = session_started;
        enabled = wifi_enabled;
        client_id = local_client_id;
        pthread_mutex_unlock(&queue_mutex);
        snprintf(message, sizeof(message),
            "SeedlessDS: netpacket stats session=%d client=%u wifi=%d transport=%s tx(q=%llu sent=%llu gated=%llu) tx_q(avg=%lluus max=%lluus) rx(cb=%llu queued=%llu delivered=%llu dropped=%llu malformed=%llu) host(n=%llu avg=%lluus max=%lluus to=%llu) cli_cmd(n=%llu avg=%lluus max=%lluus) cli_ack(n=%llu avg=%lluus max=%lluus to=%llu) mp_ack(n=%llu total=%lluus max=%lluus to=%llu) rtt_ewma=%lluus wait_cap=%ums",
            session, client_id, enabled,
            atomic_load(&melonds_transport) ? "melonds-lan" : "libretro",
            (unsigned long long)stats.tx_enqueued,
            (unsigned long long)stats.tx_sent,
            (unsigned long long)stats.tx_gated,
            (unsigned long long)(stats.tx_sent ?
                stats.tx_queue_wait_total_us / stats.tx_sent : 0),
            (unsigned long long)stats.tx_queue_wait_max_us,
            (unsigned long long)stats.rx_callbacks,
            (unsigned long long)stats.rx_queued,
            (unsigned long long)stats.rx_delivered,
            (unsigned long long)stats.rx_dropped,
            (unsigned long long)stats.rx_malformed,
            (unsigned long long)stats.reply_wait_count,
            (unsigned long long)(stats.reply_wait_count ?
                stats.reply_wait_total_us / stats.reply_wait_count : 0),
            (unsigned long long)stats.reply_wait_max_us,
            (unsigned long long)stats.reply_wait_timeouts,
            (unsigned long long)stats.client_cmd_wait_count,
            (unsigned long long)(stats.client_cmd_wait_count ?
                stats.client_cmd_wait_total_us / stats.client_cmd_wait_count : 0),
            (unsigned long long)stats.client_cmd_wait_max_us,
            (unsigned long long)stats.client_ack_wait_count,
            (unsigned long long)(stats.client_ack_wait_count ?
                stats.client_ack_wait_total_us / stats.client_ack_wait_count : 0),
            (unsigned long long)stats.client_ack_wait_max_us,
            (unsigned long long)stats.client_ack_wait_timeouts,
            (unsigned long long)stats.ack_wait_count,
            (unsigned long long)stats.ack_wait_total_us,
            (unsigned long long)stats.ack_wait_max_us,
            (unsigned long long)stats.ack_wait_timeouts,
            (unsigned long long)atomic_load(&mp_rtt_ewma_us),
            mp_reply_wait_ms());
        melonds_log(NDS_LOG_INFO, message);
    }
}

void seedless_network_set_enabled(int enabled)
{
    pthread_mutex_lock(&queue_mutex);
    wifi_enabled = enabled;
    if (!enabled) {
        rx_count = tx_count = 0;
        mp_host_steady_streak = mp_host_skip_cooldown = 0;
        mp_client_steady_streak = mp_client_skip_cooldown = 0;
        atomic_store(&tx_pending_count, 0);
        atomic_store(&melonds_begin_requested, 0);
        session_generation++;
        pthread_cond_broadcast(&rx_cond);
    }
    pthread_mutex_unlock(&queue_mutex);
}

void seedless_network_set_transport(int use_melonds_lan)
{
    int next = use_melonds_lan != 0;
    if (atomic_exchange(&melonds_transport, next) != next) {
        pthread_mutex_lock(&queue_mutex);
        rx_count = tx_count = 0;
        mp_host_steady_streak = mp_host_skip_cooldown = 0;
        mp_client_steady_streak = mp_client_skip_cooldown = 0;
        atomic_store(&tx_pending_count, 0);
        session_generation++;
        pthread_cond_broadcast(&rx_cond);
        pthread_mutex_unlock(&queue_mutex);
        atomic_store(&melonds_begin_requested, 0);
    }
}

void seedless_network_set_lockstep(int lockstep)
{
    atomic_store(&lockstep_mode, lockstep != 0);
}

int seedless_network_is_waiting(void)
{
    return atomic_load(&mp_wait_active) > 0;
}

int seedless_network_has_pending_tx(void)
{
    return atomic_load(&tx_pending_count) > 0;
}

int seedless_network_session_active(void)
{
    return atomic_load(&session_active_flag) != 0;
}

static unsigned mp_reply_wait_ms(void)
{
    if (atomic_load(&lockstep_mode) == 0)
        return WIFI_MP_REPLY_WAIT_REALTIME_MS;
    uint64_t rtt_ms = atomic_load(&mp_rtt_ewma_us) / 1000u;
    uint64_t cap = rtt_ms * 3u + 60u;
    if (cap < WIFI_MP_REPLY_WAIT_LOCKSTEP_MIN_MS)
        cap = WIFI_MP_REPLY_WAIT_LOCKSTEP_MIN_MS;
    if (cap > WIFI_MP_REPLY_WAIT_LOCKSTEP_MAX_MS)
        cap = WIFI_MP_REPLY_WAIT_LOCKSTEP_MAX_MS;
    return (unsigned)cap;
}

void seedless_network_set_internet_enabled(int enabled)
{
    atomic_store(&internet_enabled, enabled != 0);
}

void seedless_network_shutdown(void)
{
    seedless_melonds_lan_shutdown();
    if (nat_context) {
        seedless_nat_free(nat_context);
        nat_context = NULL;
    }
}

static int wireless_start(void *user)
{
    int active;
    (void)user;
    pthread_mutex_lock(&queue_mutex);
    active = wifi_enabled && (atomic_load(&melonds_transport) ?
        seedless_melonds_lan_ready() : session_started);
    pthread_mutex_unlock(&queue_mutex);
    if (active && atomic_load(&melonds_transport))
        atomic_store(&melonds_begin_requested, 1);
    return active;
}

static int wireless_get_local_mac(void *user, uint8_t mac[6])
{
    (void)user;
    if (!mac)
        return 0;
    /* Generated firmware uses one fixed example MAC on every device. Pick a
     * process-unique station address before firmware is exposed to the game. */
    memcpy(mac, local_wireless_mac, sizeof(local_wireless_mac));
    return 1;
}

static void wireless_stop(void *user)
{
    (void)user;
    atomic_store(&melonds_begin_requested, 0);
}

static int wireless_send(void *user, nds_wireless_tx_kind_t kind,
                         const void *data, size_t length,
                         uint64_t timestamp, uint16_t aid)
{
    wifi_packet_t *packet;
    (void)user;
    if ((!data && length) || length > WIFI_PACKET_CAPACITY)
        return -1;
    pthread_mutex_lock(&queue_mutex);
    if (!wifi_enabled ||
        (atomic_load(&melonds_transport) ? !seedless_melonds_lan_ready() :
                                            !session_started) ||
        tx_count == WIFI_PACKET_QUEUE) {
        network_diag.tx_gated++;
        pthread_mutex_unlock(&queue_mutex);
        return 0;
    }
    packet = &tx_queue[tx_write];
    packet->kind = (uint8_t)kind;
    packet->aid = aid;
    packet->timestamp = timestamp;
    clock_gettime(CLOCK_MONOTONIC, &packet->queued_at);
    packet->length = length;
    if (length)
        memcpy(packet->data, data, length);
    tx_write = (tx_write + 1u) % WIFI_PACKET_QUEUE;
    tx_count++;
    atomic_store(&tx_pending_count, (int)tx_count);
    network_diag.tx_enqueued++;
    pthread_mutex_unlock(&queue_mutex);
    return (int)length;
}

static int wireless_receive(void *user, nds_wireless_rx_kind_t kind,
                            void *data, size_t capacity, uint64_t *timestamp)
{
    wifi_packet_t packet;
    unsigned pending;
    (void)user;
    pthread_mutex_lock(&queue_mutex);
    pending = rx_count;
    while (pending--) {
        packet = rx_queue[rx_read];
        rx_read = (rx_read + 1u) % WIFI_PACKET_QUEUE;
        rx_count--;
        if (packet.kind != (uint8_t)kind) {
            rx_queue[rx_write] = packet;
            rx_write = (rx_write + 1u) % WIFI_PACKET_QUEUE;
            rx_count++;
            continue;
        }
        if (packet.length > capacity) {
            pthread_mutex_unlock(&queue_mutex);
            return -1;
        }
        memcpy(data, packet.data, packet.length);
        if (timestamp)
            *timestamp = packet.timestamp;
        network_diag.rx_delivered++;
        pthread_mutex_unlock(&queue_mutex);
        return (int)packet.length;
    }
    pthread_mutex_unlock(&queue_mutex);
    return 0;
}

static uint16_t wireless_collect_replies(void *user, void *data,
                                         size_t capacity, uint64_t timestamp,
                                         uint16_t aid_mask)
{
    uint8_t *slots = (uint8_t *)data;
    uint16_t received = 0;
    unsigned pending;
    unsigned generation;
    struct timespec wait_start, wait_end;
    int did_wait = 0;
    int timed_out = 0;
    (void)user;
    if (!data || capacity < 15u * 8192u)
        return 0;
    pthread_mutex_lock(&queue_mutex);
    generation = session_generation;
    if (aid_mask && !atomic_load(&melonds_transport) && session_started &&
        wifi_enabled) {
        if (!mp_reply_wait.initialized ||
            mp_reply_wait.timestamp != timestamp ||
            mp_reply_wait.generation != generation) {
            unsigned wait_ms = mp_reply_wait_ms();
            if (atomic_load(&lockstep_mode) &&
                mp_host_steady_streak >= WIFI_MP_STEADY_THRESHOLD &&
                mp_host_skip_cooldown == 0) {
                uint64_t rtt_ms = atomic_load(&mp_rtt_ewma_us) / 1000u;
                uint64_t cap = rtt_ms * 2u + 8u;
                if (cap < WIFI_MP_JITTER_CAP_MIN_MS)
                    cap = WIFI_MP_JITTER_CAP_MIN_MS;
                if (cap > WIFI_MP_JITTER_CAP_MAX_MS)
                    cap = WIFI_MP_JITTER_CAP_MAX_MS;
                wait_ms = (unsigned)cap;
            }
            clock_gettime(rx_cond_clock, &mp_reply_wait.deadline);
            mp_reply_wait.deadline.tv_nsec += (long)wait_ms * 1000000L;
            mp_reply_wait.deadline.tv_sec +=
                mp_reply_wait.deadline.tv_nsec / 1000000000L;
            mp_reply_wait.deadline.tv_nsec %= 1000000000L;
            mp_reply_wait.timestamp = timestamp;
            mp_reply_wait.generation = generation;
            mp_reply_wait.initialized = 1;
            mp_reply_wait.expired = 0;
        }
    } else if (!aid_mask) {
        mp_reply_wait.initialized = mp_reply_wait.expired = 0;
    }

    for (;;) {
        pending = rx_count;
        while (pending--) {
            wifi_packet_t packet = rx_queue[rx_read];
            rx_read = (rx_read + 1u) % WIFI_PACKET_QUEUE;
            rx_count--;
            if (packet.kind == NDS_WIRELESS_TX_CLIENT_REPLY) {
                if (aid_mask && packet.timestamp == timestamp && packet.aid > 0 &&
                    packet.aid < 16 && (aid_mask & (1u << packet.aid)) &&
                    packet.length > 0 && packet.length <= 8192u) {
                    memcpy(slots + (packet.aid - 1u) * 8192u,
                           packet.data, packet.length);
                    received |= (uint16_t)(1u << packet.aid);
                }
            } else {
                rx_queue[rx_write] = packet;
                rx_write = (rx_write + 1u) % WIFI_PACKET_QUEUE;
                rx_count++;
            }
        }

        /* Keep the guest at this radio transaction boundary until the remote
         * replies arrive. The frontend continues pumping netpacket while the
         * emulation thread waits here. MelonDS LAN keeps its own timing path. */
        if (!aid_mask || (received & aid_mask) == aid_mask ||
            !mp_reply_wait.initialized || mp_reply_wait.expired ||
            !session_started || !wifi_enabled ||
            session_generation != generation)
            break;
        if (!did_wait) {
            clock_gettime(CLOCK_MONOTONIC, &wait_start);
            did_wait = 1;
        }
        {
            atomic_fetch_add(&mp_wait_active, 1);
            int wait_result = pthread_cond_timedwait(
                &rx_cond, &queue_mutex, &mp_reply_wait.deadline);
            atomic_fetch_sub(&mp_wait_active, 1);
            if (wait_result != 0) {
                if (wait_result == ETIMEDOUT) {
                    mp_reply_wait.expired = 1;
                    timed_out = 1;
                }
                break;
            }
        }
    }
    if (aid_mask && (received & aid_mask) == aid_mask) {
        if (mp_host_steady_streak < WIFI_MP_STEADY_THRESHOLD)
            mp_host_steady_streak++;
        if (mp_host_skip_cooldown > 0)
            mp_host_skip_cooldown--;
    } else if (timed_out) {
        mp_host_skip_cooldown = WIFI_MP_SKIP_COOLDOWN_FRAMES;
    }
    if (did_wait) {
        uint64_t blocked_us;
        clock_gettime(CLOCK_MONOTONIC, &wait_end);
        blocked_us = elapsed_us(&wait_start, &wait_end);
        network_diag.mp_reply_wait_count++;
        network_diag.mp_reply_wait_total_us += blocked_us;
        if (blocked_us > network_diag.mp_reply_wait_max_us)
            network_diag.mp_reply_wait_max_us = blocked_us;
        if (timed_out) {
            network_diag.mp_reply_wait_timeouts++;
        } else {
            uint64_t prev = atomic_load(&mp_rtt_ewma_us);
            atomic_store(&mp_rtt_ewma_us, (prev * 3u + blocked_us) / 4u);
        }
    }
    pthread_mutex_unlock(&queue_mutex);
    return received;
}

static int has_mp_ack_packet_locked(uint64_t timestamp)
{
    static const uint8_t mp_ack_mac[6] = {0x03, 0x09, 0xbf, 0, 0, 3};
    for (unsigned i = 0; i < rx_count; i++) {
        const wifi_packet_t *packet =
            &rx_queue[(rx_read + i) % WIFI_PACKET_QUEUE];
        const uint8_t *frame;
        uint16_t control;
        if (packet->kind != NDS_WIRELESS_TX_FRAME ||
            packet->timestamp != timestamp ||
            packet->length < 12u + 32u)
            continue;
        frame = packet->data + 12u;
        memcpy(&control, frame, sizeof(control));
        if (control == 0x0218u && memcmp(frame + 4u, mp_ack_mac, 6u) == 0)
            return 1;
    }
    return 0;
}

static int wireless_wait_for_mp_ack(void *user, uint64_t timestamp)
{
    unsigned generation;
    struct timespec deadline;
    struct timespec wait_start, wait_end;
    int did_wait = 0;
    int timed_out = 0;
    int acknowledged;
    (void)user;

    /* The melonDS LAN transport handles radio synchronization itself. */
    if (atomic_load(&melonds_transport))
        return 1;

    pthread_mutex_lock(&queue_mutex);
    if (!session_started || !wifi_enabled) {
        pthread_mutex_unlock(&queue_mutex);
        return 0;
    }
    generation = session_generation;
    clock_gettime(rx_cond_clock, &deadline);
    deadline.tv_nsec += (long)mp_reply_wait_ms() * 1000000L;
    deadline.tv_sec += deadline.tv_nsec / 1000000000L;
    deadline.tv_nsec %= 1000000000L;

    while (!has_mp_ack_packet_locked(timestamp) && session_started && wifi_enabled &&
           session_generation == generation) {
        int wait_result;
        if (!did_wait) {
            clock_gettime(CLOCK_MONOTONIC, &wait_start);
            did_wait = 1;
        }
        atomic_fetch_add(&mp_wait_active, 1);
        wait_result = pthread_cond_timedwait(&rx_cond, &queue_mutex, &deadline);
        atomic_fetch_sub(&mp_wait_active, 1);
        if (wait_result != 0) {
            timed_out = wait_result == ETIMEDOUT;
            break;
        }
    }
    acknowledged = has_mp_ack_packet_locked(timestamp);
    if (did_wait) {
        uint64_t blocked_us;
        clock_gettime(CLOCK_MONOTONIC, &wait_end);
        blocked_us = elapsed_us(&wait_start, &wait_end);
        network_diag.mp_ack_wait_count++;
        network_diag.mp_ack_wait_total_us += blocked_us;
        if (blocked_us > network_diag.mp_ack_wait_max_us)
            network_diag.mp_ack_wait_max_us = blocked_us;
        if (timed_out) {
            network_diag.mp_ack_wait_timeouts++;
        } else {
            uint64_t prev = atomic_load(&mp_rtt_ewma_us);
            atomic_store(&mp_rtt_ewma_us, (prev * 3u + blocked_us) / 4u);
        }
    }
    pthread_mutex_unlock(&queue_mutex);
    return acknowledged;
}

static int wireless_receive_host_packet(void *user, void *data, size_t capacity,
                                        uint64_t *timestamp,
                                        nds_wireless_rx_kind_t *kind)
{
    unsigned generation;
    struct timespec deadline;
    struct timespec wait_start, wait_end;
    int did_wait = 0;
    int timed_out = 0;
    (void)user;

    if (!data || atomic_load(&melonds_transport))
        return 0;

    pthread_mutex_lock(&queue_mutex);
    if (!session_started || !wifi_enabled) {
        pthread_mutex_unlock(&queue_mutex);
        return 0;
    }
    generation = session_generation;
    {
        unsigned wait_ms = (atomic_load(&lockstep_mode) &&
            mp_client_steady_streak >= WIFI_MP_STEADY_THRESHOLD &&
            mp_client_skip_cooldown == 0) ?
                WIFI_MP_CLIENT_JITTER_CAP_MS : mp_reply_wait_ms();
        clock_gettime(rx_cond_clock, &deadline);
        deadline.tv_nsec += (long)wait_ms * 1000000L;
        deadline.tv_sec += deadline.tv_nsec / 1000000000L;
        deadline.tv_nsec %= 1000000000L;
    }

    for (;;) {
        unsigned pending = rx_count;
        int found = 0;
        wifi_packet_t matched;
        while (pending--) {
            wifi_packet_t packet = rx_queue[rx_read];
            rx_read = (rx_read + 1u) % WIFI_PACKET_QUEUE;
            rx_count--;
            if (packet.kind == NDS_WIRELESS_RX_FRAME &&
                packet.length >= 12u + 24u) {
                const uint8_t *frame = packet.data + 12u;
                uint16_t fc;
                memcpy(&fc, frame, sizeof(fc));
                if (packet.length >= 12u + 32u && fc == 0x0218u &&
                    memcmp(frame + 4u, "\x03\x09\xbf\x00\x00\x03", 6u) == 0)
                    continue;
                if ((fc & 0x00ffu) == 0x0080u) {
                    /* Beacons are drained non-blockingly per tick; keep them in
                     * the queue without waking host lockstep waits. */
                    rx_queue[rx_write] = packet;
                    rx_write = (rx_write + 1u) % WIFI_PACKET_QUEUE;
                    rx_count++;
                    continue;
                }
            }
            if (!found && (packet.kind == NDS_WIRELESS_RX_FRAME ||
                           packet.kind == NDS_WIRELESS_RX_HOST_COMMAND)) {
                matched = packet;
                found = 1;
            } else {
                rx_queue[rx_write] = packet;
                rx_write = (rx_write + 1u) % WIFI_PACKET_QUEUE;
                rx_count++;
            }
        }
        if (found) {
            if (matched.length > capacity) {
                pthread_mutex_unlock(&queue_mutex);
                return -1;
            }
            memcpy(data, matched.data, matched.length);
            if (timestamp)
                *timestamp = matched.timestamp;
            if (kind)
                *kind = (nds_wireless_rx_kind_t)matched.kind;
            network_diag.rx_delivered++;
            if (matched.kind == NDS_WIRELESS_RX_HOST_COMMAND) {
                if (mp_client_steady_streak < WIFI_MP_STEADY_THRESHOLD)
                    mp_client_steady_streak++;
                if (mp_client_skip_cooldown > 0)
                    mp_client_skip_cooldown--;
            }
            if (did_wait) {
                uint64_t blocked_us;
                clock_gettime(CLOCK_MONOTONIC, &wait_end);
                blocked_us = elapsed_us(&wait_start, &wait_end);
                if (matched.kind == NDS_WIRELESS_RX_HOST_COMMAND) {
                    network_diag.client_cmd_wait_count++;
                    network_diag.client_cmd_wait_total_us += blocked_us;
                    if (blocked_us > network_diag.client_cmd_wait_max_us)
                        network_diag.client_cmd_wait_max_us = blocked_us;
                } else {
                    network_diag.client_ack_wait_count++;
                    network_diag.client_ack_wait_total_us += blocked_us;
                    if (blocked_us > network_diag.client_ack_wait_max_us)
                        network_diag.client_ack_wait_max_us = blocked_us;
                }
                {
                    uint64_t prev = atomic_load(&mp_rtt_ewma_us);
                    atomic_store(&mp_rtt_ewma_us, (prev * 3u + blocked_us) / 4u);
                }
            }
            pthread_mutex_unlock(&queue_mutex);
            return (int)matched.length;
        }
        if (!atomic_load(&lockstep_mode) || !session_started || !wifi_enabled ||
            session_generation != generation)
            break;
        if (!did_wait) {
            clock_gettime(CLOCK_MONOTONIC, &wait_start);
            did_wait = 1;
        }
        {
            int wait_result;
            atomic_fetch_add(&mp_wait_active, 1);
            wait_result = pthread_cond_timedwait(&rx_cond, &queue_mutex, &deadline);
            atomic_fetch_sub(&mp_wait_active, 1);
            if (wait_result != 0) {
                timed_out = wait_result == ETIMEDOUT;
                break;
            }
        }
    }
    if (timed_out)
        mp_client_skip_cooldown = WIFI_MP_SKIP_COOLDOWN_FRAMES;
    if (did_wait) {
        uint64_t blocked_us;
        clock_gettime(CLOCK_MONOTONIC, &wait_end);
        blocked_us = elapsed_us(&wait_start, &wait_end);
        network_diag.client_ack_wait_count++;
        network_diag.client_ack_wait_total_us += blocked_us;
        if (blocked_us > network_diag.client_ack_wait_max_us)
            network_diag.client_ack_wait_max_us = blocked_us;
        if (timed_out)
            network_diag.client_ack_wait_timeouts++;
    }
    pthread_mutex_unlock(&queue_mutex);
    return 0;
}

void seedless_network_platform_init(nds_platform_t *platform,
                                    retro_environment_t environment)
{
    static const struct retro_netpacket_callback callbacks = {
        start_session, receive_packet, stop_session, poll_session,
        accept_client, disconnect_client, "seedlessds-wifi-v1"
    };
    if (!platform)
        return;
    {
        int fd = open("/dev/urandom", O_RDONLY);
        ssize_t got = fd >= 0 ? read(fd, local_wireless_mac,
                                    sizeof(local_wireless_mac)) : -1;
        if (fd >= 0)
            close(fd);
        if (got != (ssize_t)sizeof(local_wireless_mac)) {
            struct timespec now = {0};
            clock_gettime(CLOCK_REALTIME, &now);
            uint64_t seed = ((uint64_t)(uint32_t)getpid() << 32) ^
                (uint64_t)now.tv_sec ^ ((uint64_t)now.tv_nsec << 1) ^
                (uintptr_t)&local_wireless_mac;
            for (size_t i = 0; i < sizeof(local_wireless_mac); i++) {
                seed ^= seed << 13;
                seed ^= seed >> 7;
                seed ^= seed << 17;
                local_wireless_mac[i] = (uint8_t)seed;
            }
        }
        local_wireless_mac[0] =
            (uint8_t)((local_wireless_mac[0] | 0x02u) & 0xfeu);
    }
    pthread_once(&rx_cond_once, initialize_rx_cond);
    if (environment) {
        struct retro_log_callback log_interface;
        if (environment(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log_interface))
            melonds_log_cb = log_interface.log;
    }
    *platform = *nds_platform_default();
    platform->log = platform_log;
    memset(&platform->network, 0, sizeof(platform->network));
    platform->network.wireless_start = wireless_start;
    platform->network.wireless_get_local_mac = wireless_get_local_mac;
    platform->network.wireless_stop = wireless_stop;
    platform->network.wireless_send = wireless_send;
    platform->network.wireless_receive = wireless_receive;
    platform->network.wireless_receive_host_packet = wireless_receive_host_packet;
    platform->network.wireless_collect_replies = wireless_collect_replies;
    platform->network.wireless_wait_for_mp_ack = wireless_wait_for_mp_ack;
    platform->network.ethernet_enabled = ethernet_enabled;
    platform->network.ethernet_send = ethernet_send;
    platform->network.ethernet_receive = ethernet_receive;
    seedless_melonds_lan_init(receive_melonds_packet, melonds_log);
    if (environment)
        environment(RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE,
                    (void *)&callbacks);
}
