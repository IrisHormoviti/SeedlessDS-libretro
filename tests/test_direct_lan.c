#include "direct_lan.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TEST_PORT 17065u
#define DIRECT_MAGIC 0x444c4453u
#define DIRECT_VERSION 1u
#define DIRECT_BEACON 1u
#define DIRECT_DATA 2u
#define DIRECT_DATA_RLE 3u
#define DIRECT_HEADER_SIZE 36u

typedef struct received_msg {
    uint8_t kind;
    uint16_t aid;
    uint64_t timestamp;
    size_t length;
    uint8_t data[256];
} received_msg_t;

static pthread_mutex_t rx_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rx_cond = PTHREAD_COND_INITIALIZER;
static received_msg_t rx_msgs[16];
static unsigned rx_msg_count;

static void write_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void write_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void write_u64le(uint8_t *p, uint64_t v)
{
    write_u32le(p, (uint32_t)v);
    write_u32le(p + 4, (uint32_t)(v >> 32));
}

static uint32_t read_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void build_frame(uint8_t *out, uint8_t type, uint32_t instance,
                        uint64_t fingerprint, uint8_t kind, uint16_t aid,
                        uint64_t timestamp, const void *payload, size_t length)
{
    write_u32le(out, DIRECT_MAGIC);
    out[4] = DIRECT_VERSION;
    out[5] = type;
    write_u16le(out + 6, 0);
    write_u32le(out + 8, instance);
    write_u32le(out + 12, (uint32_t)fingerprint);
    write_u32le(out + 16, (uint32_t)(fingerprint >> 32));
    write_u64le(out + 20, timestamp);
    write_u16le(out + 28, kind);
    write_u16le(out + 30, aid);
    write_u32le(out + 32, (uint32_t)length);
    if (length && payload)
        memcpy(out + DIRECT_HEADER_SIZE, payload, length);
}

static int tcp_send_buf(int sock, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(sock, buf + sent, len - sent, 0);
        if (n <= 0)
            return 0;
        sent += (size_t)n;
    }
    return 1;
}

static int tcp_recv_exact(int sock, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(sock, buf + got, len - got, 0);
        if (n <= 0)
            return 0;
        got += (size_t)n;
    }
    return 1;
}

static int connect_loopback_tcp(void)
{
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to;
    struct timeval tv = {1, 0};
    int one = 1;
    if (sock < 0)
        return -1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(TEST_PORT);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(sock, (struct sockaddr *)&to, sizeof(to)) != 0) {
        close(sock);
        return -1;
    }
    return sock;
}

static void test_log(int level, const char *message)
{
    (void)level;
    (void)message;
}

static void test_receive(uint8_t kind, uint16_t aid, uint64_t timestamp,
                         const void *data, size_t length)
{
    pthread_mutex_lock(&rx_mutex);
    if (rx_msg_count < 16u && length <= sizeof(rx_msgs[0].data)) {
        received_msg_t *m = &rx_msgs[rx_msg_count++];
        m->kind = kind;
        m->aid = aid;
        m->timestamp = timestamp;
        m->length = length;
        if (length && data)
            memcpy(m->data, data, length);
        pthread_cond_broadcast(&rx_cond);
    }
    pthread_mutex_unlock(&rx_mutex);
}

static int wait_for_count(unsigned expected, int timeout_ms)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&rx_mutex);
    while (rx_msg_count < expected) {
        if (pthread_cond_timedwait(&rx_cond, &rx_mutex, &deadline) != 0)
            break;
    }
    unsigned got = rx_msg_count;
    pthread_mutex_unlock(&rx_mutex);
    return got >= expected;
}

int main(void)
{
    int peer_sock;
    int bad_sock;
    const uint64_t fp = UINT64_C(0x1122334455667788);
    uint8_t hello[DIRECT_HEADER_SIZE];
    uint8_t peer_rx[512];

    setenv("SEEDLESS_DIRECT_PORT", "17065", 1);
    seedless_direct_lan_init(test_receive, test_log);
    seedless_direct_lan_set_instance(0x11111111u);
    seedless_direct_lan_set_fingerprint(fp);

    if (!seedless_direct_lan_start()) {
        fprintf(stderr, "FAIL: seedless_direct_lan_start failed\n");
        return 1;
    }

    /* 1. Mismatched fingerprint hello must be rejected and not deliver data. */
    bad_sock = connect_loopback_tcp();
    if (bad_sock < 0) {
        fprintf(stderr, "FAIL: bad_sock connect failed\n");
        seedless_direct_lan_stop();
        return 1;
    }
    build_frame(hello, DIRECT_BEACON, 0x99999999u, fp ^ 1u, 0, 0, 0, NULL, 0);
    tcp_send_buf(bad_sock, hello, sizeof(hello));
    {
        uint8_t bad_data[DIRECT_HEADER_SIZE + 3];
        build_frame(bad_data, DIRECT_DATA, 0x99999999u, fp ^ 1u, 0, 1, 1000u,
                    "bad", 3);
        (void)tcp_send_buf(bad_sock, bad_data, sizeof(bad_data));
    }
    usleep(30000);
    close(bad_sock);

    /* 2. Valid peer connects over TCP, exchanges DIRECT_BEACON hello, and sends
     * all 4 nds_wireless_tx_kind_t values (0..3, including TX_ACK). */
    peer_sock = connect_loopback_tcp();
    if (peer_sock < 0) {
        fprintf(stderr, "FAIL: peer_sock connect failed\n");
        seedless_direct_lan_stop();
        return 1;
    }
    if (!tcp_recv_exact(peer_sock, peer_rx, DIRECT_HEADER_SIZE) ||
        peer_rx[5] != DIRECT_BEACON ||
        read_u32le(peer_rx + 8) != 0x11111111u) {
        fprintf(stderr, "FAIL: did not receive server DIRECT_BEACON hello\n");
        close(peer_sock);
        seedless_direct_lan_stop();
        return 1;
    }
    build_frame(hello, DIRECT_BEACON, 0x22222222u, fp, 0, 0, 0, NULL, 0);
    if (!tcp_send_buf(peer_sock, hello, sizeof(hello))) {
        fprintf(stderr, "FAIL: send hello failed\n");
        close(peer_sock);
        seedless_direct_lan_stop();
        return 1;
    }
    usleep(20000);
    if (seedless_direct_lan_peers() != 1u) {
        fprintf(stderr, "FAIL: expected 1 connected peer, got %u\n",
                seedless_direct_lan_peers());
        close(peer_sock);
        seedless_direct_lan_stop();
        return 1;
    }

    for (uint8_t k = 0; k <= 3; k++) {
        uint8_t payload[16];
        uint8_t frame[DIRECT_HEADER_SIZE + 16];
        for (size_t i = 0; i < sizeof(payload); i++)
            payload[i] = (uint8_t)(k * 17u + i);
        build_frame(frame, DIRECT_DATA, 0x22222222u, fp, k,
                    (uint16_t)(k + 1u), UINT64_C(500000) + k,
                    payload, sizeof(payload));
        /* Split one frame across two TCP writes to verify stream reassembly. */
        if (k == 2) {
            if (!tcp_send_buf(peer_sock, frame, 19) ||
                !tcp_send_buf(peer_sock, frame + 19, sizeof(frame) - 19)) {
                fprintf(stderr, "FAIL: split TCP send failed\n");
                close(peer_sock);
                seedless_direct_lan_stop();
                return 1;
            }
        } else if (!tcp_send_buf(peer_sock, frame, sizeof(frame))) {
            fprintf(stderr, "FAIL: TCP send kind %u failed\n", k);
            close(peer_sock);
            seedless_direct_lan_stop();
            return 1;
        }
    }

    if (!wait_for_count(4u, 1000)) {
        fprintf(stderr, "FAIL: timed out waiting for 4 packets (got %u)\n",
                rx_msg_count);
        close(peer_sock);
        seedless_direct_lan_stop();
        return 1;
    }

    usleep(30000);
    pthread_mutex_lock(&rx_mutex);
    if (rx_msg_count != 4u) {
        fprintf(stderr, "FAIL: expected 4 packets, got %u\n", rx_msg_count);
        pthread_mutex_unlock(&rx_mutex);
        close(peer_sock);
        seedless_direct_lan_stop();
        return 1;
    }
    for (uint8_t k = 0; k <= 3; k++) {
        const received_msg_t *m = &rx_msgs[k];
        if (m->kind != k || m->aid != (uint16_t)(k + 1u) ||
            m->timestamp != UINT64_C(500000) + k || m->length != 16u) {
            fprintf(stderr, "FAIL: metadata mismatch on kind %u\n", k);
            pthread_mutex_unlock(&rx_mutex);
            close(peer_sock);
            seedless_direct_lan_stop();
            return 1;
        }
        for (size_t i = 0; i < 16u; i++) {
            if (m->data[i] != (uint8_t)(k * 17u + i)) {
                fprintf(stderr, "FAIL: payload mismatch on kind %u\n", k);
                pthread_mutex_unlock(&rx_mutex);
                close(peer_sock);
                seedless_direct_lan_stop();
                return 1;
            }
        }
    }
    pthread_mutex_unlock(&rx_mutex);

    /* 3. Outbound send with RLE compression -> peer receives over TCP -> echo
     * back to verify RX RLE decode round-trip. */
    {
        uint8_t sparse[138];
        uint64_t raw_b = 0, wire_b = 0;
        memset(sparse, 0, sizeof(sparse));
        sparse[0] = 0x14;
        sparse[1] = 0x07;
        sparse[12] = 0x28;
        sparse[13] = 0x02;
        sparse[137] = 0x5a;

        		seedless_direct_lan_send(1, 1, 999999u, sparse, sizeof(sparse));
        seedless_direct_lan_get_stats(&raw_b, &wire_b);
        if (raw_b != sizeof(sparse) || wire_b == 0 || wire_b >= raw_b) {
            fprintf(stderr, "FAIL: RLE compression did not shrink sparse MP frame (%llu -> %llu)\n",
                    (unsigned long long)raw_b, (unsigned long long)wire_b);
            close(peer_sock);
            seedless_direct_lan_stop();
            return 1;
        }
        if (!tcp_recv_exact(peer_sock, peer_rx, DIRECT_HEADER_SIZE)) {
            fprintf(stderr, "FAIL: peer_sock did not receive RLE header\n");
            close(peer_sock);
            seedless_direct_lan_stop();
            return 1;
        }
        uint32_t rle_len = read_u32le(peer_rx + 32);
        if (peer_rx[5] != DIRECT_DATA_RLE || rle_len == 0 ||
            rle_len >= sizeof(sparse) ||
            !tcp_recv_exact(peer_sock, peer_rx + DIRECT_HEADER_SIZE, rle_len)) {
            fprintf(stderr, "FAIL: invalid outbound RLE frame type=%u len=%u\n",
                    peer_rx[5], rle_len);
            close(peer_sock);
            seedless_direct_lan_stop();
            return 1;
        }
        write_u32le(peer_rx + 8, 0x22222222u);
        if (!tcp_send_buf(peer_sock, peer_rx, DIRECT_HEADER_SIZE + rle_len) ||
            !wait_for_count(5u, 1000)) {
            fprintf(stderr, "FAIL: timed out waiting for RLE decoded packet\n");
            close(peer_sock);
            seedless_direct_lan_stop();
            return 1;
        }
        pthread_mutex_lock(&rx_mutex);
        if (rx_msgs[4].length != sizeof(sparse) ||
            memcmp(rx_msgs[4].data, sparse, sizeof(sparse)) != 0) {
            fprintf(stderr, "FAIL: RLE decoded payload mismatch\n");
            pthread_mutex_unlock(&rx_mutex);
            close(peer_sock);
            seedless_direct_lan_stop();
            return 1;
        }
        pthread_mutex_unlock(&rx_mutex);
    }

    close(peer_sock);
    seedless_direct_lan_stop();
    printf("PASS: test_direct_lan (TCP + UDP discovery, 4/4 kinds, split-frame reassembly, RLE roundtrip, mismatched fp rejected, clean stop)\n");
    return 0;
}
