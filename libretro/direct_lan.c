#include "direct_lan.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <libretro.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define DIRECT_MAGIC 0x444c4453u /* "SDLD" */
#define DIRECT_VERSION 1u
#define DIRECT_PORT 7065u
#define DIRECT_DISCOVERY_MS 1000u
#define DIRECT_PEER_TIMEOUT_MS 6000u
#define DIRECT_MAX_PEERS 16u
#define DIRECT_RECENT_MAX 8u
#define DIRECT_RECENT_TIMEOUT_MS 60000u
#define DIRECT_PACKET_LIMIT 8192u
#define DIRECT_TX_QUEUE_SIZE (DIRECT_PACKET_LIMIT * 32u)
#define DIRECT_HEADER_SIZE 36u

enum {
    DIRECT_BEACON = 1,
    DIRECT_DATA = 2,
    DIRECT_DATA_RLE = 3
};

typedef struct direct_header {
    uint8_t type;
    uint16_t seq;
    uint32_t instance;
    uint64_t fingerprint;
    uint64_t timestamp;
    uint16_t kind;
    uint16_t aid;
    uint32_t length;
} direct_header_t;

typedef struct direct_peer {
    struct sockaddr_in addr;
    uint32_t instance;
    uint64_t fingerprint;
    uint64_t last_seen_ms;
    int tcp_fd;
    int connecting;
    int hello_sent;
    uint8_t rx_buf[DIRECT_HEADER_SIZE + DIRECT_PACKET_LIMIT];
    size_t rx_len;
    uint8_t tx_buf[DIRECT_TX_QUEUE_SIZE];
    size_t tx_len;
} direct_peer_t;

typedef struct direct_recent {
    struct sockaddr_in addr;
    uint64_t seen_ms;
} direct_recent_t;

static pthread_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;
static seedless_direct_packet_fn receive_packet;
static seedless_direct_log_fn log_message;
static direct_peer_t peers[DIRECT_MAX_PEERS];
static unsigned peer_count;
static direct_recent_t recent_peers[DIRECT_RECENT_MAX];
static unsigned recent_peer_count;
static int udp_fd = -1;
static int tcp_listen_fd = -1;
static int wake_pipe[2] = { -1, -1 };
static pthread_t rx_thread;
static int rx_thread_running;
static int stop_requested;
static int started;
static uint16_t direct_port = DIRECT_PORT;
static uint32_t local_instance;
static uint64_t local_fingerprint;
static uint64_t last_beacon_ms;
static uint64_t retry_after_ms;
static int compression_enabled = 1;
static uint64_t stats_raw_bytes;
static uint64_t stats_wire_bytes;

static void log_text(int level, const char *message)
{
    if (log_message)
        log_message(level, message);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint16_t read_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_u64le(const uint8_t *p)
{
    return (uint64_t)read_u32le(p) | ((uint64_t)read_u32le(p + 4) << 32);
}

static void write_u16le(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void write_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void write_u64le(uint8_t *p, uint64_t value)
{
    write_u32le(p, (uint32_t)value);
    write_u32le(p + 4, (uint32_t)(value >> 32));
}

static void write_header(uint8_t *out, uint8_t type, uint16_t seq,
                         uint32_t instance, uint64_t fingerprint,
                         uint64_t timestamp, uint16_t kind, uint16_t aid,
                         uint32_t length)
{
    write_u32le(out, DIRECT_MAGIC);
    out[4] = DIRECT_VERSION;
    out[5] = type;
    write_u16le(out + 6, seq);
    write_u32le(out + 8, instance);
    write_u32le(out + 12, (uint32_t)fingerprint);
    write_u32le(out + 16, (uint32_t)(fingerprint >> 32));
    write_u64le(out + 20, timestamp);
    write_u16le(out + 28, kind);
    write_u16le(out + 30, aid);
    write_u32le(out + 32, length);
}

static int parse_header(const uint8_t *data, size_t length,
                        direct_header_t *header)
{
    if (length < DIRECT_HEADER_SIZE || read_u32le(data) != DIRECT_MAGIC ||
        data[4] != DIRECT_VERSION)
        return 0;
    header->type = data[5];
    header->seq = read_u16le(data + 6);
    header->instance = read_u32le(data + 8);
    header->fingerprint = (uint64_t)read_u32le(data + 12) |
                          ((uint64_t)read_u32le(data + 16) << 32);
    header->timestamp = read_u64le(data + 20);
    header->kind = read_u16le(data + 28);
    header->aid = read_u16le(data + 30);
    header->length = read_u32le(data + 32);
    if (!header->instance)
        return 0;
    if (header->type != DIRECT_BEACON && header->type != DIRECT_DATA &&
        header->type != DIRECT_DATA_RLE)
        return 0;
    if (header->length > DIRECT_PACKET_LIMIT ||
        (size_t)DIRECT_HEADER_SIZE + header->length > length)
        return 0;
    if (header->type == DIRECT_BEACON && header->length != 0)
        return 0;
    return 1;
}

/* Zero-run RLE: 0x00 followed by run length (1..255). */
static size_t direct_rle_encode(const uint8_t *in, size_t in_len,
                                uint8_t *out, size_t out_cap)
{
    size_t i = 0;
    size_t o = 0;

    while (i < in_len) {
        if (in[i] == 0u) {
            size_t run = 1u;
            while (i + run < in_len && in[i + run] == 0u && run < 255u)
                run++;
            if (o + 2u > out_cap)
                return 0;
            out[o++] = 0u;
            out[o++] = (uint8_t)run;
            i += run;
        } else {
            if (o + 1u > out_cap)
                return 0;
            out[o++] = in[i++];
        }
    }
    return o;
}

static int direct_rle_decode(const uint8_t *in, size_t in_len,
                             uint8_t *out, size_t out_cap, size_t *out_len)
{
    size_t i = 0;
    size_t o = 0;

    while (i < in_len) {
        if (in[i] == 0u) {
            if (i + 1u >= in_len || in[i + 1u] == 0u)
                return 0;
            size_t run = in[i + 1u];
            if (o + run > out_cap)
                return 0;
            memset(out + o, 0, run);
            o += run;
            i += 2u;
        } else {
            if (o + 1u > out_cap)
                return 0;
            out[o++] = in[i++];
        }
    }
    *out_len = o;
    return 1;
}

static uint32_t make_instance(void)
{
    uint32_t value = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t got = read(fd, &value, sizeof(value));
        (void)got;
        close(fd);
    }
    if (!value) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        value = (uint32_t)((uint64_t)ts.tv_nsec ^
                           ((uint64_t)ts.tv_sec << 20) ^
                           (uint64_t)getpid());
    }
    return value ? value : 1u;
}

static void read_port_env(void)
{
    const char *value = getenv("SEEDLESS_DIRECT_PORT");
    if (!value)
        return;
    char *end = NULL;
    unsigned long port = strtoul(value, &end, 10);
    if (end && *end == '\0' && port > 0 && port < 65536u)
        direct_port = (uint16_t)port;
}

static void peer_endpoint(const direct_peer_t *peer, char *buffer,
                          size_t capacity)
{
    char address[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &peer->addr.sin_addr, address, sizeof(address)))
        snprintf(address, sizeof(address), "?");
    snprintf(buffer, capacity, "%s:%u", address,
             (unsigned)ntohs(peer->addr.sin_port));
}

static void refresh_tcp_quickack(int fd)
{
#ifdef TCP_QUICKACK
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#else
    (void)fd;
#endif
}

static void configure_tcp_socket(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    int one = 1;
    if (flags >= 0)
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef IPTOS_LOWDELAY
    {
        int tos = IPTOS_LOWDELAY;
        (void)setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
    }
#endif
#ifdef TCP_KEEPIDLE
    {
        int idle = 3;
        int intvl = 1;
        int cnt = 3;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
        (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    }
#endif
    refresh_tcp_quickack(fd);
}

static void wake_rx_thread_locked(void)
{
    if (wake_pipe[1] >= 0) {
        uint8_t byte = 1;
        ssize_t ignored = write(wake_pipe[1], &byte, 1);
        (void)ignored;
    }
}

static void drain_wake_pipe(int wfd)
{
    uint8_t buf[64];
    while (read(wfd, buf, sizeof(buf)) > 0) {
    }
}

static void send_datagram(const void *data, size_t length,
                          const struct sockaddr_in *to)
{
    if (udp_fd < 0)
        return;
    (void)sendto(udp_fd, data, length, 0,
                 (const struct sockaddr *)to, sizeof(*to));
}

static void send_broadcast(const void *data, size_t length)
{
    struct sockaddr_in broadcast;
    struct ifaddrs *ifaddr = NULL;

    memset(&broadcast, 0, sizeof(broadcast));
    broadcast.sin_family = AF_INET;
    broadcast.sin_port = htons(direct_port);
    broadcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    send_datagram(data, length, &broadcast);

    if (getifaddrs(&ifaddr) != 0)
        return;
    for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
        struct sockaddr_in target;
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK))
            continue;
        if (!(ifa->ifa_flags & IFF_BROADCAST) || !ifa->ifa_broadaddr)
            continue;
        target = *(const struct sockaddr_in *)ifa->ifa_broadaddr;
        target.sin_family = AF_INET;
        target.sin_port = htons(direct_port);
        send_datagram(data, length, &target);
    }
    freeifaddrs(ifaddr);
}

static int tcp_send_all(int fd, const uint8_t *data, size_t length)
{
    size_t sent = 0;
    int eagain_waits = 0;

    while (sent < length) {
#ifdef MSG_NOSIGNAL
        ssize_t n = send(fd, data + sent, length - sent, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, data + sent, length - sent, 0);
#endif
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (eagain_waits++ >= 1)
                return 0;
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, 5) <= 0 || !(pfd.revents & POLLOUT))
                return 0;
            continue;
        }
        return -1;
    }
    return 1;
}

static void send_tcp_hello_locked(direct_peer_t *peer)
{
    uint8_t hello[DIRECT_HEADER_SIZE];
    if (peer->tcp_fd < 0 || peer->connecting || peer->hello_sent)
        return;
    write_header(hello, DIRECT_BEACON, 0, local_instance, local_fingerprint,
                 0, 0, 0, 0);
    if (tcp_send_all(peer->tcp_fd, hello, sizeof(hello)) > 0)
        peer->hello_sent = 1;
}

static void close_peer_tcp_locked(direct_peer_t *peer)
{
    if (peer->tcp_fd >= 0) {
        close(peer->tcp_fd);
        peer->tcp_fd = -1;
    }
    peer->connecting = 0;
    peer->hello_sent = 0;
    peer->rx_len = 0;
    peer->tx_len = 0;
}

static void remove_peer_at_locked(unsigned index)
{
    close_peer_tcp_locked(&peers[index]);
    if (index + 1u < peer_count)
        peers[index] = peers[peer_count - 1u];
    peer_count--;
}

static void clear_all_peers_locked(void)
{
    for (unsigned i = 0; i < peer_count; i++)
        close_peer_tcp_locked(&peers[i]);
    peer_count = 0;
}

static int open_sockets(void)
{
    struct sockaddr_in addr;
    int ufd = -1;
    int tfd = -1;
    int flags;
    int one = 1;
    char message[256];

    ufd = socket(AF_INET, SOCK_DGRAM, 0);
    if (ufd < 0) {
        snprintf(message, sizeof(message),
                 "direct LAN: UDP socket: %s", strerror(errno));
        log_text(RETRO_LOG_ERROR, message);
        return 0;
    }
    flags = fcntl(ufd, F_GETFL, 0);
    if (flags >= 0)
        (void)fcntl(ufd, F_SETFL, flags | O_NONBLOCK);
    (void)fcntl(ufd, F_SETFD, FD_CLOEXEC);
    (void)setsockopt(ufd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    (void)setsockopt(ufd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(direct_port);
    if (bind(ufd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        snprintf(message, sizeof(message),
                 "direct LAN: cannot bind UDP %u: %s",
                 (unsigned)direct_port, strerror(errno));
        log_text(RETRO_LOG_WARN, message);
        close(ufd);
        return 0;
    }

    tfd = socket(AF_INET, SOCK_STREAM, 0);
    if (tfd < 0) {
        snprintf(message, sizeof(message),
                 "direct LAN: TCP socket: %s", strerror(errno));
        log_text(RETRO_LOG_ERROR, message);
        close(ufd);
        return 0;
    }
    (void)setsockopt(tfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    configure_tcp_socket(tfd);
    if (bind(tfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        snprintf(message, sizeof(message),
                 "direct LAN: cannot bind TCP %u: %s",
                 (unsigned)direct_port, strerror(errno));
        log_text(RETRO_LOG_WARN, message);
        close(tfd);
        close(ufd);
        return 0;
    }
    if (listen(tfd, 8) != 0) {
        snprintf(message, sizeof(message),
                 "direct LAN: TCP listen %u: %s",
                 (unsigned)direct_port, strerror(errno));
        log_text(RETRO_LOG_WARN, message);
        close(tfd);
        close(ufd);
        return 0;
    }

    udp_fd = ufd;
    tcp_listen_fd = tfd;
    return 1;
}

/* Called with state_mutex held. Returns true when the peer is new. */
static int peer_touch(const struct sockaddr_in *from, uint32_t instance,
                      uint64_t fingerprint, direct_peer_t **out_peer)
{
    direct_peer_t *slot = NULL;
    int is_new = 0;

    for (unsigned i = 0; i < peer_count; i++) {
        if (peers[i].instance == instance) {
            slot = &peers[i];
            break;
        }
    }
    if (!slot) {
        if (peer_count < DIRECT_MAX_PEERS) {
            slot = &peers[peer_count++];
        } else {
            slot = &peers[0];
            for (unsigned i = 1; i < peer_count; i++) {
                if (peers[i].last_seen_ms < slot->last_seen_ms)
                    slot = &peers[i];
            }
            close_peer_tcp_locked(slot);
        }
        memset(slot, 0, sizeof(*slot));
        slot->tcp_fd = -1;
        slot->instance = instance;
        is_new = 1;
    }
    slot->addr = *from;
    slot->fingerprint = fingerprint;
    slot->last_seen_ms = now_ms();
    if (out_peer)
        *out_peer = slot;
    return is_new;
}

/* Called with state_mutex held. */
static void start_tcp_connect_locked(direct_peer_t *peer)
{
    struct sockaddr_in dst;
    int fd;
    int rc;

    if (!peer || peer->tcp_fd >= 0 || local_instance <= peer->instance)
        return;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return;
    configure_tcp_socket(fd);

    dst = peer->addr;
    dst.sin_family = AF_INET;
    dst.sin_port = htons(direct_port);

    rc = connect(fd, (const struct sockaddr *)&dst, sizeof(dst));
    if (rc == 0) {
        char endpoint[64];
        char message[160];
        peer->tcp_fd = fd;
        peer->connecting = 0;
        peer->rx_len = 0;
        peer->hello_sent = 0;
        send_tcp_hello_locked(peer);
        peer_endpoint(peer, endpoint, sizeof(endpoint));
        snprintf(message, sizeof(message),
                 "direct LAN: peer %s connected (TCP)", endpoint);
        log_text(RETRO_LOG_INFO, message);
        wake_rx_thread_locked();
    } else if (errno == EINPROGRESS) {
        peer->tcp_fd = fd;
        peer->connecting = 1;
        peer->rx_len = 0;
        peer->hello_sent = 0;
        wake_rx_thread_locked();
    } else {
        close(fd);
    }
}

/* Called with state_mutex held. */
static void expire_peers(void)
{
    uint64_t now = now_ms();
    for (unsigned i = 0; i < peer_count;) {
        if (now - peers[i].last_seen_ms > DIRECT_PEER_TIMEOUT_MS) {
            char endpoint[64];
            char message[160];
            peer_endpoint(&peers[i], endpoint, sizeof(endpoint));
            snprintf(message, sizeof(message),
                     "direct LAN: peer %s timed out", endpoint);
            log_text(RETRO_LOG_INFO, message);
            remove_peer_at_locked(i);
        } else {
            i++;
        }
    }
}

/* Called with state_mutex held. Keeps the last endpoints seen on UDP so a
 * dropped TCP peer can be reached again without relying on broadcast. */
static void remember_peer(const struct sockaddr_in *addr)
{
    uint64_t now = now_ms();
    unsigned oldest = 0;

    for (unsigned i = 0; i < recent_peer_count; i++) {
        if (recent_peers[i].addr.sin_addr.s_addr == addr->sin_addr.s_addr &&
            recent_peers[i].addr.sin_port == addr->sin_port) {
            recent_peers[i].seen_ms = now;
            return;
        }
        if (recent_peers[i].seen_ms < recent_peers[oldest].seen_ms)
            oldest = i;
    }
    if (recent_peer_count < DIRECT_RECENT_MAX) {
        recent_peers[recent_peer_count].addr = *addr;
        recent_peers[recent_peer_count].seen_ms = now;
        recent_peer_count++;
    } else {
        recent_peers[oldest].addr = *addr;
        recent_peers[oldest].seen_ms = now;
    }
}

/* Called with state_mutex held. */
static void send_beacons_to_recent_locked(const uint8_t *packet, size_t length)
{
    uint64_t now = now_ms();

    for (unsigned i = 0; i < recent_peer_count;) {
        if (now - recent_peers[i].seen_ms > DIRECT_RECENT_TIMEOUT_MS) {
            recent_peers[i] = recent_peers[recent_peer_count - 1];
            recent_peer_count--;
            continue;
        }
        send_datagram(packet, length, &recent_peers[i].addr);
        i++;
    }
}

/* Called with state_mutex held. */
static void send_beacon_locked(void)
{
    uint8_t packet[DIRECT_HEADER_SIZE];
    write_header(packet, DIRECT_BEACON, 0, local_instance, local_fingerprint,
                 0, 0, 0, 0);
    send_broadcast(packet, sizeof(packet));
    send_beacons_to_recent_locked(packet, sizeof(packet));
    last_beacon_ms = now_ms();
}

static void close_wake_pipe_locked(void)
{
    for (unsigned i = 0; i < 2; i++) {
        if (wake_pipe[i] >= 0) {
            close(wake_pipe[i]);
            wake_pipe[i] = -1;
        }
    }
}

static int open_wake_pipe_locked(void)
{
    close_wake_pipe_locked();
    if (pipe(wake_pipe) != 0)
        return 0;
    for (unsigned i = 0; i < 2; i++) {
        int flags = fcntl(wake_pipe[i], F_GETFL, 0);
        if (flags >= 0)
            (void)fcntl(wake_pipe[i], F_SETFL, flags | O_NONBLOCK);
        (void)fcntl(wake_pipe[i], F_SETFD, FD_CLOEXEC);
    }
    return 1;
}

static void drain_udp_once(int fd)
{
    uint8_t buffer[DIRECT_HEADER_SIZE + DIRECT_PACKET_LIMIT];

    for (;;) {
        struct sockaddr_in from;
        socklen_t from_length = sizeof(from);
        direct_header_t header;
        ssize_t got = recvfrom(fd, buffer, sizeof(buffer), 0,
                               (struct sockaddr *)&from, &from_length);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (!parse_header(buffer, (size_t)got, &header))
            continue;
        if ((size_t)DIRECT_HEADER_SIZE + header.length != (size_t)got)
            continue;
        if (header.type != DIRECT_BEACON)
            continue;

        pthread_mutex_lock(&state_mutex);
        if (!started || stop_requested || udp_fd != fd) {
            pthread_mutex_unlock(&state_mutex);
            break;
        }
        if (header.instance != local_instance &&
            (!local_fingerprint || !header.fingerprint ||
             local_fingerprint == header.fingerprint)) {
            direct_peer_t *peer = NULL;
            struct sockaddr_in tcp_addr = from;
            tcp_addr.sin_port = htons(direct_port);
            remember_peer(&tcp_addr);
            int is_new = peer_touch(&tcp_addr, header.instance,
                                    header.fingerprint, &peer);
            if (is_new) {
                uint8_t reply[DIRECT_HEADER_SIZE];
                write_header(reply, DIRECT_BEACON, 0, local_instance,
                             local_fingerprint, 0, 0, 0, 0);
                send_datagram(reply, sizeof(reply), &from);
            }
            if (local_instance > header.instance && peer && peer->tcp_fd < 0)
                start_tcp_connect_locked(peer);
        }
        pthread_mutex_unlock(&state_mutex);
    }
}

static void accept_tcp_once(int listen_fd)
{
    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int cfd = accept(listen_fd, (struct sockaddr *)&from, &from_len);
        if (cfd < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        configure_tcp_socket(cfd);

        pthread_mutex_lock(&state_mutex);
        if (!started || stop_requested || tcp_listen_fd != listen_fd) {
            pthread_mutex_unlock(&state_mutex);
            close(cfd);
            break;
        }
        direct_peer_t *slot = NULL;
        if (peer_count < DIRECT_MAX_PEERS) {
            slot = &peers[peer_count++];
        } else {
            slot = &peers[0];
            for (unsigned i = 1; i < peer_count; i++) {
                if (peers[i].last_seen_ms < slot->last_seen_ms)
                    slot = &peers[i];
            }
            close_peer_tcp_locked(slot);
        }
        memset(slot, 0, sizeof(*slot));
        slot->addr = from;
        slot->instance = 0;
        slot->fingerprint = 0;
        slot->last_seen_ms = now_ms();
        slot->tcp_fd = cfd;
        slot->connecting = 0;
        slot->hello_sent = 0;
        slot->rx_len = 0;
        send_tcp_hello_locked(slot);
        pthread_mutex_unlock(&state_mutex);
    }
}

static int find_peer_by_fd_locked(int fd)
{
    for (unsigned i = 0; i < peer_count; i++) {
        if (peers[i].tcp_fd == fd)
            return (int)i;
    }
    return -1;
}

static void finish_tcp_connect(int fd)
{
    int err = 0;
    socklen_t err_len = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &err_len) != 0)
        err = errno;

    pthread_mutex_lock(&state_mutex);
    int idx = find_peer_by_fd_locked(fd);
    if (idx < 0 || !started || stop_requested) {
        pthread_mutex_unlock(&state_mutex);
        return;
    }
    direct_peer_t *peer = &peers[idx];
    if (err == 0) {
        char endpoint[64];
        char message[160];
        peer->connecting = 0;
        peer->last_seen_ms = now_ms();
        send_tcp_hello_locked(peer);
        peer_endpoint(peer, endpoint, sizeof(endpoint));
        snprintf(message, sizeof(message),
                 "direct LAN: peer %s connected (TCP)", endpoint);
        log_text(RETRO_LOG_INFO, message);
    } else {
        close_peer_tcp_locked(peer);
    }
    pthread_mutex_unlock(&state_mutex);
}

/* Called with state_mutex held; binds instance/fingerprint on accepted peer.
 * Returns 0 if the connection should be closed (bad/mismatched hello). */
static int handle_tcp_beacon_locked(int *peer_idx, const direct_header_t *hdr)
{
    int idx = *peer_idx;
    direct_peer_t *peer = &peers[idx];

    if (hdr->instance == local_instance)
        return 0;
    if (local_fingerprint && hdr->fingerprint &&
        local_fingerprint != hdr->fingerprint)
        return 0;

    if (peer->instance == 0) {
        int existing = -1;
        for (unsigned i = 0; i < peer_count; i++) {
            if ((int)i != idx && peers[i].instance == hdr->instance) {
                existing = (int)i;
                break;
            }
        }
        if (existing >= 0) {
            direct_peer_t *dst = &peers[existing];
            if (dst->tcp_fd >= 0) {
                /* Already connected to this instance; keep existing link. */
                return 0;
            }
            dst->tcp_fd = peer->tcp_fd;
            dst->connecting = 0;
            dst->hello_sent = peer->hello_sent;
            dst->fingerprint = hdr->fingerprint;
            dst->last_seen_ms = now_ms();
            dst->rx_len = peer->rx_len;
            if (peer->rx_len)
                memcpy(dst->rx_buf, peer->rx_buf, peer->rx_len);
            peer->tcp_fd = -1;
            peer->rx_len = 0;
            remove_peer_at_locked((unsigned)idx);
            idx = find_peer_by_fd_locked(dst->tcp_fd);
            if (idx < 0)
                return 0;
            *peer_idx = idx;
            peer = &peers[idx];
        } else {
            peer->instance = hdr->instance;
            peer->fingerprint = hdr->fingerprint;
        }
        {
            char endpoint[64];
            char message[160];
            peer_endpoint(peer, endpoint, sizeof(endpoint));
            snprintf(message, sizeof(message),
                     "direct LAN: peer %s connected (TCP)", endpoint);
            log_text(RETRO_LOG_INFO, message);
        }
    } else if (peer->instance != hdr->instance) {
        return 0;
    }

    peer->last_seen_ms = now_ms();
    send_tcp_hello_locked(peer);
    return 1;
}

static void drain_tcp_peer(int fd)
{
    uint8_t deliver_buf[DIRECT_PACKET_LIMIT];

    pthread_mutex_lock(&state_mutex);
    for (;;) {
        if (!started || stop_requested)
            break;
        int idx = find_peer_by_fd_locked(fd);
        if (idx < 0)
            break;
        direct_peer_t *peer = &peers[idx];
        size_t space = sizeof(peer->rx_buf) - peer->rx_len;
        if (space > 0) {
            ssize_t got = recv(fd, peer->rx_buf + peer->rx_len, space, 0);
            if (got > 0) {
                peer->rx_len += (size_t)got;
                peer->last_seen_ms = now_ms();
                refresh_tcp_quickack(fd);
            } else if (got == 0) {
                if (peer->instance) {
                    char endpoint[64];
                    char message[160];
                    peer_endpoint(peer, endpoint, sizeof(endpoint));
                    snprintf(message, sizeof(message),
                             "direct LAN: peer %s disconnected", endpoint);
                    log_text(RETRO_LOG_INFO, message);
                }
                if (peer->instance == 0)
                    remove_peer_at_locked((unsigned)idx);
                else
                    close_peer_tcp_locked(peer);
                break;
            } else {
                if (errno == EINTR)
                    continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    if (peer->instance == 0)
                        remove_peer_at_locked((unsigned)idx);
                    else
                        close_peer_tcp_locked(peer);
                    break;
                }
                if (peer->rx_len < DIRECT_HEADER_SIZE)
                    break;
            }
        }

        int need_more = 0;
        while (peer->rx_len >= DIRECT_HEADER_SIZE) {
            direct_header_t header;
            if (!parse_header(peer->rx_buf, peer->rx_len, &header)) {
                if (peer->instance == 0)
                    remove_peer_at_locked((unsigned)idx);
                else
                    close_peer_tcp_locked(peer);
                need_more = -1;
                break;
            }
            size_t frame_len = (size_t)DIRECT_HEADER_SIZE + header.length;
            if (peer->rx_len < frame_len) {
                need_more = 1;
                break;
            }

            if (header.type == DIRECT_BEACON) {
                int ok = handle_tcp_beacon_locked(&idx, &header);
                if (!ok) {
                    idx = find_peer_by_fd_locked(fd);
                    if (idx >= 0) {
                        if (peers[idx].instance == 0)
                            remove_peer_at_locked((unsigned)idx);
                        else
                            close_peer_tcp_locked(&peers[idx]);
                    }
                    need_more = -1;
                    break;
                }
                peer = &peers[idx];
                size_t rem = peer->rx_len - frame_len;
                if (rem)
                    memmove(peer->rx_buf, peer->rx_buf + frame_len, rem);
                peer->rx_len = rem;
                continue;
            }

            int deliver = 0;
            size_t payload_len = header.length;
            if (peer->instance != 0 && peer->instance != local_instance &&
                (!local_fingerprint || !header.fingerprint ||
                 local_fingerprint == header.fingerprint)) {
                if (header.type == DIRECT_DATA_RLE) {
                    if (direct_rle_decode(peer->rx_buf + DIRECT_HEADER_SIZE,
                                          header.length, deliver_buf,
                                          sizeof(deliver_buf), &payload_len))
                        deliver = 1;
                } else {
                    if (payload_len)
                        memcpy(deliver_buf, peer->rx_buf + DIRECT_HEADER_SIZE,
                               payload_len);
                    deliver = 1;
                }
            }

            size_t rem = peer->rx_len - frame_len;
            if (rem)
                memmove(peer->rx_buf, peer->rx_buf + frame_len, rem);
            peer->rx_len = rem;

            if (deliver && receive_packet) {
                /* Never hold state_mutex across receive_packet() to avoid
                 * lock-order inversion with queue_mutex. */
                pthread_mutex_unlock(&state_mutex);
                receive_packet(header.kind, header.aid, header.timestamp,
                               deliver_buf, payload_len);
                pthread_mutex_lock(&state_mutex);
                idx = find_peer_by_fd_locked(fd);
                if (idx < 0) {
                    need_more = -1;
                    break;
                }
                peer = &peers[idx];
            }
        }
        if (need_more < 0)
            break;
        if (need_more > 0)
            continue;
    }
    pthread_mutex_unlock(&state_mutex);
}

/* Socket writes run on the direct LAN worker. The emulation thread only
 * appends complete framed messages to each peer's bounded queue. */
static void flush_tcp_peer(int fd)
{
    pthread_mutex_lock(&state_mutex);
    int idx = find_peer_by_fd_locked(fd);
    if (idx < 0 || peers[idx].connecting || peers[idx].tx_len == 0) {
        pthread_mutex_unlock(&state_mutex);
        return;
    }
    direct_peer_t *peer = &peers[idx];
#ifdef MSG_NOSIGNAL
    ssize_t sent = send(fd, peer->tx_buf, peer->tx_len, MSG_NOSIGNAL);
#else
    ssize_t sent = send(fd, peer->tx_buf, peer->tx_len, 0);
#endif
    if (sent > 0) {
        peer->tx_len -= (size_t)sent;
        if (peer->tx_len)
            memmove(peer->tx_buf, peer->tx_buf + sent, peer->tx_len);
    } else if (sent < 0 && errno != EINTR && errno != EAGAIN &&
               errno != EWOULDBLOCK) {
        close_peer_tcp_locked(peer);
    }
    pthread_mutex_unlock(&state_mutex);
}

static void *direct_rx_thread_main(void *arg)
{
    (void)arg;
    for (;;) {
        struct pollfd fds[3 + DIRECT_MAX_PEERS];
        int fd_kinds[3 + DIRECT_MAX_PEERS];
        nfds_t nfds = 0;
        int rc;

        pthread_mutex_lock(&state_mutex);
        if (stop_requested || !started || udp_fd < 0 || tcp_listen_fd < 0) {
            pthread_mutex_unlock(&state_mutex);
            break;
        }
        if (last_beacon_ms == 0 ||
            now_ms() - last_beacon_ms >= DIRECT_DISCOVERY_MS)
            send_beacon_locked();

        fds[nfds].fd = udp_fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        fd_kinds[nfds++] = 0;

        fds[nfds].fd = tcp_listen_fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        fd_kinds[nfds++] = 1;

        if (wake_pipe[0] >= 0) {
            fds[nfds].fd = wake_pipe[0];
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            fd_kinds[nfds++] = 2;
        }

        for (unsigned i = 0; i < peer_count; i++) {
            if (peers[i].tcp_fd < 0)
                continue;
            fds[nfds].fd = peers[i].tcp_fd;
            fds[nfds].events = peers[i].connecting ? POLLOUT :
                (short)(POLLIN | (peers[i].tx_len ? POLLOUT : 0));
            fds[nfds].revents = 0;
            fd_kinds[nfds++] = 3;
        }
        pthread_mutex_unlock(&state_mutex);

        rc = poll(fds, nfds, 100);
        if (rc > 0) {
            for (nfds_t i = 0; i < nfds; i++) {
                short rev = fds[i].revents;
                if (!rev)
                    continue;
                if (fd_kinds[i] == 0 && (rev & POLLIN)) {
                    drain_udp_once(fds[i].fd);
                } else if (fd_kinds[i] == 1 && (rev & POLLIN)) {
                    accept_tcp_once(fds[i].fd);
                } else if (fd_kinds[i] == 2 && (rev & POLLIN)) {
                    drain_wake_pipe(fds[i].fd);
                } else if (fd_kinds[i] == 3) {
                    if ((rev & (POLLERR | POLLHUP)) != 0) {
                        drain_tcp_peer(fds[i].fd);
                    } else if ((rev & POLLOUT) &&
                               (fds[i].events & POLLIN) == 0) {
                        finish_tcp_connect(fds[i].fd);
                    } else {
                        if (rev & POLLOUT)
                            flush_tcp_peer(fds[i].fd);
                        if (rev & POLLIN)
                            drain_tcp_peer(fds[i].fd);
                    }
                }
            }
        }

        pthread_mutex_lock(&state_mutex);
        if (started && !stop_requested)
            expire_peers();
        pthread_mutex_unlock(&state_mutex);
    }
    return NULL;
}

void seedless_direct_lan_init(seedless_direct_packet_fn receive,
                              seedless_direct_log_fn log)
{
    receive_packet = receive;
    log_message = log;
    read_port_env();
    if (!local_instance)
        local_instance = make_instance();
}

void seedless_direct_lan_set_instance(uint32_t instance)
{
    pthread_mutex_lock(&state_mutex);
    local_instance = instance ? instance : make_instance();
    pthread_mutex_unlock(&state_mutex);
}

void seedless_direct_lan_set_fingerprint(uint64_t fingerprint)
{
    pthread_mutex_lock(&state_mutex);
    local_fingerprint = fingerprint;
    pthread_mutex_unlock(&state_mutex);
}

void seedless_direct_lan_set_compression(int enabled)
{
    pthread_mutex_lock(&state_mutex);
    compression_enabled = enabled != 0;
    pthread_mutex_unlock(&state_mutex);
}

void seedless_direct_lan_get_stats(uint64_t *raw_bytes, uint64_t *wire_bytes)
{
    pthread_mutex_lock(&state_mutex);
    if (raw_bytes)
        *raw_bytes = stats_raw_bytes;
    if (wire_bytes)
        *wire_bytes = stats_wire_bytes;
    pthread_mutex_unlock(&state_mutex);
}

int seedless_direct_lan_start(void)
{
    char message[128];
    uint64_t now = now_ms();

    pthread_mutex_lock(&state_mutex);
    if (started) {
        pthread_mutex_unlock(&state_mutex);
        return 1;
    }
    if (now < retry_after_ms) {
        pthread_mutex_unlock(&state_mutex);
        return 0;
    }
    if (!local_instance)
        local_instance = make_instance();
    if (!open_sockets()) {
        retry_after_ms = now + 2000u;
        pthread_mutex_unlock(&state_mutex);
        return 0;
    }
    started = 1;
    stop_requested = 0;
    peer_count = 0;
    last_beacon_ms = 0;
    if (open_wake_pipe_locked()) {
        if (pthread_create(&rx_thread, NULL, direct_rx_thread_main, NULL) == 0) {
            rx_thread_running = 1;
        } else {
            close_wake_pipe_locked();
        }
    }
    snprintf(message, sizeof(message),
             "direct LAN: listening on TCP/UDP %u%s", (unsigned)direct_port,
             rx_thread_running ? " (rx thread)" : "");
    log_text(RETRO_LOG_INFO, message);
    pthread_mutex_unlock(&state_mutex);
    return 1;
}

void seedless_direct_lan_stop(void)
{
    int need_join = 0;
    int was_started = 0;

    pthread_mutex_lock(&state_mutex);
    if (started) {
        was_started = 1;
        stop_requested = 1;
        need_join = rx_thread_running;
        wake_rx_thread_locked();
    }
    pthread_mutex_unlock(&state_mutex);

    if (need_join)
        pthread_join(rx_thread, NULL);

    pthread_mutex_lock(&state_mutex);
    if (was_started) {
        started = 0;
        rx_thread_running = 0;
        stop_requested = 0;
        clear_all_peers_locked();
        if (udp_fd >= 0) {
            close(udp_fd);
            udp_fd = -1;
        }
        if (tcp_listen_fd >= 0) {
            close(tcp_listen_fd);
            tcp_listen_fd = -1;
        }
        close_wake_pipe_locked();
        log_text(RETRO_LOG_INFO, "direct LAN: stopped");
    }
    pthread_mutex_unlock(&state_mutex);
}

int seedless_direct_lan_ready(void)
{
    int ready;
    pthread_mutex_lock(&state_mutex);
    ready = started;
    pthread_mutex_unlock(&state_mutex);
    return ready;
}

unsigned seedless_direct_lan_peers(void)
{
    unsigned count = 0;
    pthread_mutex_lock(&state_mutex);
    for (unsigned i = 0; i < peer_count; i++) {
        if (peers[i].instance != 0)
            count++;
    }
    pthread_mutex_unlock(&state_mutex);
    return count;
}

int seedless_direct_lan_send(uint8_t kind, uint16_t aid, uint64_t timestamp,
                             const void *payload, size_t length)
{
    uint8_t packet[DIRECT_HEADER_SIZE + DIRECT_PACKET_LIMIT];
    int sent = 0;

    if (length > DIRECT_PACKET_LIMIT || (!payload && length))
        return 0;
    pthread_mutex_lock(&state_mutex);
    if (started && udp_fd >= 0) {
        uint8_t type = DIRECT_DATA;
        size_t wire_len = length;
        if (compression_enabled && length > 8u) {
            size_t comp = direct_rle_encode((const uint8_t *)payload, length,
                                            packet + DIRECT_HEADER_SIZE,
                                            length - 1u);
            if (comp > 0 && comp < length) {
                type = DIRECT_DATA_RLE;
                wire_len = comp;
            }
        }
        write_header(packet, type, 0, local_instance, local_fingerprint,
                     timestamp, kind, aid, (uint32_t)wire_len);
        if (type == DIRECT_DATA && length)
            memcpy(packet + DIRECT_HEADER_SIZE, payload, length);
        stats_raw_bytes += length;
        stats_wire_bytes += wire_len;

        size_t frame_len = DIRECT_HEADER_SIZE + wire_len;
        for (unsigned i = 0; i < peer_count; i++) {
            direct_peer_t *peer = &peers[i];
            if (peer->tcp_fd < 0 || peer->connecting || peer->instance == 0)
                continue;
            if (frame_len > DIRECT_TX_QUEUE_SIZE - peer->tx_len) {
                sent = -1;
                break;
            }
        }
        if (sent >= 0) {
            int need_wake = 0;
            for (unsigned i = 0; i < peer_count; i++) {
                direct_peer_t *peer = &peers[i];
                if (peer->tcp_fd < 0 || peer->connecting || peer->instance == 0)
                    continue;
                size_t offset = 0;
                if (peer->tx_len == 0) {
                    int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
                    flags |= MSG_NOSIGNAL;
#endif
                    ssize_t n = send(peer->tcp_fd, packet, frame_len, flags);
                    if (n > 0) {
                        offset = (size_t)n;
                    } else if (n < 0 && errno != EINTR && errno != EAGAIN &&
                               errno != EWOULDBLOCK) {
                        close_peer_tcp_locked(peer);
                        continue;
                    }
                }
                if (offset < frame_len) {
                    size_t rem = frame_len - offset;
                    memcpy(peer->tx_buf + peer->tx_len, packet + offset, rem);
                    peer->tx_len += rem;
                    need_wake = 1;
                }
                sent++;
            }
            if (need_wake)
                wake_rx_thread_locked();
            sent = 1;
        }
    }
    pthread_mutex_unlock(&state_mutex);
    return sent < 0 ? 0 : sent;
}

void seedless_direct_lan_pump(void)
{
    int ufd;
    int lfd;
    int fds[DIRECT_MAX_PEERS];
    int connecting[DIRECT_MAX_PEERS];
    int count = 0;

    pthread_mutex_lock(&state_mutex);
    if (!started || udp_fd < 0 || tcp_listen_fd < 0 || rx_thread_running) {
        pthread_mutex_unlock(&state_mutex);
        return;
    }
    if (last_beacon_ms == 0 ||
        now_ms() - last_beacon_ms >= DIRECT_DISCOVERY_MS)
        send_beacon_locked();
    ufd = udp_fd;
    lfd = tcp_listen_fd;
    for (unsigned i = 0; i < peer_count && count < (int)DIRECT_MAX_PEERS; i++) {
        if (peers[i].tcp_fd >= 0) {
            fds[count] = peers[i].tcp_fd;
            connecting[count] = peers[i].connecting;
            count++;
        }
    }
    pthread_mutex_unlock(&state_mutex);

    drain_udp_once(ufd);
    accept_tcp_once(lfd);
    for (int i = 0; i < count; i++) {
        if (connecting[i])
            finish_tcp_connect(fds[i]);
        else {
            flush_tcp_peer(fds[i]);
            drain_tcp_peer(fds[i]);
        }
    }

    pthread_mutex_lock(&state_mutex);
    if (started && !stop_requested)
        expire_peers();
    pthread_mutex_unlock(&state_mutex);
}

void seedless_direct_lan_shutdown(void)
{
    seedless_direct_lan_stop();
}
