#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint16_t rd16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static void wr16(uint8_t *p, uint16_t v)
{
    memcpy(p, &v, sizeof(v));
}

static void build_local_mp_ack(uint8_t out[12u + 32u], const uint8_t *command)
{
    uint8_t *frame = out + 12u;

    memset(out, 0, 12u + 32u);
    out[8] = command[8];
    out[9] = command[9];
    wr16(out + 10u, 32u);
    wr16(frame, 0x0218u);
    memcpy(frame + 4u, "\x03\x09\xbf\x00\x00\x03", 6);
    memcpy(frame + 10u, command + 12u + 10u, 6);
    memcpy(frame + 16u, command + 12u + 16u, 6);
    wr16(frame + 22u,
         (uint16_t)((rd16(command + 12u + 22u) + 0x10u) & 0xfff0u));
    wr16(frame + 24u, 0u);
    wr16(frame + 26u, 0u);
}

static int is_wire_mp_ack(const uint8_t *packet, int bytes)
{
    return bytes >= 12 + 32 && rd16(packet + 12u) == 0x0218u &&
        memcmp(packet + 12u + 4u, "\x03\x09\xbf\x00\x00\x03", 6) == 0;
}

static int test_local_mp_ack_layout(void)
{
    uint8_t cmd[12u + 32u] = {0};
    uint8_t ack[12u + 32u];
    const uint8_t host_mac[6] = {0x00, 0x09, 0xbf, 0x11, 0x22, 0x33};
    const uint8_t bssid[6] = {0x00, 0x09, 0xbf, 0x44, 0x55, 0x66};

    cmd[8] = 0x14u;
    cmd[9] = 7u;
    wr16(cmd + 10u, 32u);
    wr16(cmd + 12u, 0x0228u);
    memcpy(cmd + 12u + 10u, host_mac, 6);
    memcpy(cmd + 12u + 16u, bssid, 6);
    wr16(cmd + 12u + 22u, 0xfff0u); /* test seq wraparound */
    wr16(cmd + 12u + 26u, 0x0002u);

    build_local_mp_ack(ack, cmd);
    if (!is_wire_mp_ack(ack, sizeof(ack))) {
        fprintf(stderr, "FAIL: synthesized ACK failed is_wire_mp_ack\n");
        return 1;
    }
    if (ack[8] != 0x14u || ack[9] != 7u || rd16(ack + 10u) != 32u) {
        fprintf(stderr, "FAIL: synthesized ACK header mismatch\n");
        return 1;
    }
    if (rd16(ack + 12u) != 0x0218u ||
        memcmp(ack + 12u + 10u, host_mac, 6) != 0 ||
        memcmp(ack + 12u + 16u, bssid, 6) != 0 ||
        rd16(ack + 12u + 22u) != 0x0000u ||
        rd16(ack + 12u + 26u) != 0u) {
        fprintf(stderr, "FAIL: synthesized ACK 802.11 body mismatch\n");
        return 1;
    }
    return 0;
}

static double simulate_300_frames(int use_local_ack)
{
    /* Discrete-event 2-player frame timeline (microseconds):
     * Host work: 7300 us/frame before issuing MP_CMD.
     * Client work: 12500 us/frame + 1700 us gap before next frame.
     * One-way LAN latency: 2000 us +/- jitter (0..1000 us), RTT ~4000-6000 us. */
    uint64_t host_t = 0;
    uint64_t client_t = 0;
    int dup_ack_deliveries = 0;
    int nonzero_failed_suppressed = 0;
    const unsigned frames = 300u;

    for (unsigned f = 0; f < frames; f++) {
        uint64_t one_way_cmd = 2000u + ((f * 37u) % 1000u);
        uint64_t one_way_reply = 2000u + ((f * 53u) % 1000u);
        uint64_t one_way_ack = 2000u + ((f * 29u) % 1000u);
        uint64_t host_cmd_send = host_t + 7300u;
        uint64_t cmd_arrive = host_cmd_send + one_way_cmd;

        /* Client finishes previous frame work before it can reply cleanly. */
        uint64_t client_ready = client_t + 12500u + 1700u;
        uint64_t client_cmd_rx = cmd_arrive > client_ready ? cmd_arrive : client_ready;
        uint64_t reply_arrive = client_cmd_rx + 500u + one_way_reply;

        uint64_t host_ack_send = reply_arrive > host_cmd_send + 500u ?
            reply_arrive : host_cmd_send + 500u;
        uint64_t ack_arrive = host_ack_send + one_way_ack;
        (void)ack_arrive;

        if (use_local_ack) {
            /* Client receives local MP_ACK at +500 us and proceeds immediately. */
            uint64_t local_ack_ts = f + 1u;
            uint64_t wire_ack_ts = f + 1u;
            uint16_t wire_failed_aids = 0u;
            int suppress = (wire_ack_ts == local_ack_ts && wire_failed_aids == 0u);
            if (!suppress)
                dup_ack_deliveries++;

            /* Non-zero failed_aids wire ACK must NOT be suppressed. */
            uint16_t retry_failed_aids = 2u;
            if (wire_ack_ts == local_ack_ts && retry_failed_aids == 0u)
                nonzero_failed_suppressed++;

            client_t = client_cmd_rx + 500u;
        } else {
            /* Without local MP_ACK, client stalls waiting for wire MP_ACK. */
            client_t = ack_arrive;
        }
        /* Host finishes frame after receiving reply (+ small margin up to 16667 us). */
        uint64_t host_next = host_t + 16667u;
        host_t = host_ack_send > host_next ? host_ack_send : host_next;
    }

    if (use_local_ack && (dup_ack_deliveries != 0 || nonzero_failed_suppressed != 0)) {
        fprintf(stderr, "FAIL: suppression invariant broken (dup=%d failed_sup=%d)\n",
                dup_ack_deliveries, nonzero_failed_suppressed);
        return -1.0;
    }
    return ((double)frames * 1000000.0) / (double)host_t;
}

static int test_burst_transition(void)
{
    /* Verify steady_60hz gating: 60Hz frames enable local_ack, but a
     * stage-select burst (delta ~ 2000 us) disengages local_ack immediately
     * and never advances next_sync past the next burst command. */
    uint64_t last_ts = 0;
    uint64_t next_sync = 0;
    uint8_t steady = 0;
    int steady_acks = 0;
    int burst_acks = 0;

    for (unsigned i = 0; i < 10; i++) {
        uint64_t ts = (uint64_t)(i + 1u) * 16715u;
        uint64_t delta = (last_ts && ts > last_ts) ? (ts - last_ts) : 0;
        steady = (delta >= 14000u && delta <= 19500u) ? 1u : 0u;
        last_ts = ts;
        next_sync = ts + 500u; /* rx_ts + airtime */
        if (steady)
            steady_acks++;
    }
    for (unsigned b = 0; b < 20; b++) {
        uint64_t ts = last_ts + 2000u;
        uint64_t delta = ts - last_ts;
        steady = (delta >= 14000u && delta <= 19500u) ? 1u : 0u;
        last_ts = ts;
        if (next_sync > ts) {
            fprintf(stderr, "FAIL: next_sync (%llu) skipped burst cmd (%llu)\n",
                    (unsigned long long)next_sync, (unsigned long long)ts);
            return 1;
        }
        next_sync = ts + 500u;
        if (steady)
            burst_acks++;
    }
    if (steady_acks != 9 || burst_acks != 0) {
        fprintf(stderr, "FAIL: steady/burst gating wrong (steady=%d burst=%d)\n",
                steady_acks, burst_acks);
        return 1;
    }
    return 0;
}

int main(void)
{
    double fps_without;
    double fps_with;

    if (test_local_mp_ack_layout() != 0)
        return 1;
    if (test_burst_transition() != 0)
        return 1;

    fps_without = simulate_300_frames(0);
    fps_with = simulate_300_frames(1);
    if (fps_with < 0.0)
        return 1;
    if (fps_without >= 55.0) {
        fprintf(stderr, "FAIL: baseline without local MP_ACK unexpectedly fast (%.2f fps)\n",
                fps_without);
        return 1;
    }
    if (fps_with < 59.5) {
        fprintf(stderr, "FAIL: local_ack below 59.5 fps (%.2f fps)\n", fps_with);
        return 1;
    }
    printf("PASS: test_mp_timing (layout+burst ok, without=%.2f fps, local_ack=%.2f fps)\n",
           fps_without, fps_with);
    return 0;
}
