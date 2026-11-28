#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "melonds_lan.h"

#include <libretro.h>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ENet's public C ABI. Keeping the small used subset here lets device builds
 * use the runtime libenet package without requiring target development files. */
typedef struct _ENetHost ENetHost;
typedef struct _ENetPeer ENetPeer;
typedef struct _ENetAddress {
    uint32_t host;
    uint16_t port;
} ENetAddress;
typedef struct _ENetPacket ENetPacket;
typedef void (*ENetPacketFreeCallback)(ENetPacket *packet);
struct _ENetPacket {
    size_t referenceCount;
    uint32_t flags;
    uint8_t *data;
    size_t dataLength;
    ENetPacketFreeCallback freeCallback;
    void *userData;
};
typedef enum _ENetEventType {
    ENET_EVENT_TYPE_NONE,
    ENET_EVENT_TYPE_CONNECT,
    ENET_EVENT_TYPE_DISCONNECT,
    ENET_EVENT_TYPE_RECEIVE
} ENetEventType;
typedef struct _ENetEvent {
    ENetEventType type;
    ENetPeer *peer;
    uint8_t channelID;
    uint32_t data;
    ENetPacket *packet;
} ENetEvent;

#define ENET_PACKET_FLAG_RELIABLE 1u
#define ENET_PACKET_FLAG_UNSEQUENCED 2u
#define MELONDS_LAN_PORT 7064u
#define MELONDS_DISCOVERY_PORT 7063u
#define MELONDS_PACKET_MAGIC 0x4946494eu
#define MELONDS_LAN_MAGIC 0x504e414cu
#define MELONDS_PROTOCOL_VERSION 1u
#define MELONDS_PACKET_HEADER_SIZE 24u
#define MELONDS_PLAYER_SIZE 52u
#define MELONDS_PLAYER_LIST_SIZE (2u + 16u * MELONDS_PLAYER_SIZE)
#define MELONDS_PACKET_LIMIT 8192u

typedef struct enet_api {
    void *library;
    int (*initialize)(void);
    void (*deinitialize)(void);
    ENetHost *(*host_create)(const ENetAddress *, size_t, size_t, uint32_t,
                             uint32_t);
    void (*host_destroy)(ENetHost *);
    ENetPeer *(*host_connect)(ENetHost *, const ENetAddress *, size_t,
                              uint32_t);
    int (*host_service)(ENetHost *, ENetEvent *, uint32_t);
    void (*host_broadcast)(ENetHost *, uint8_t, ENetPacket *);
    void (*host_flush)(ENetHost *);
    int (*peer_send)(ENetPeer *, uint8_t, ENetPacket *);
    void (*peer_disconnect)(ENetPeer *, uint32_t);
    ENetPacket *(*packet_create)(const void *, size_t, uint32_t);
    void (*packet_destroy)(ENetPacket *);
} enet_api_t;

typedef struct melon_player {
    int32_t id;
    char name[32];
    int32_t status;
    uint32_t address;
    uint8_t is_local;
    uint8_t padding[3];
    uint32_t ping;
} melon_player_t;

typedef struct melon_discovery {
    uint32_t magic;
    uint32_t version;
    uint32_t tick;
    char name[64];
    uint8_t players;
    uint8_t max_players;
    uint8_t status;
    uint8_t padding;
} melon_discovery_t;

_Static_assert(sizeof(melon_player_t) == MELONDS_PLAYER_SIZE,
               "melonDS LAN Player ABI mismatch");
_Static_assert(sizeof(melon_discovery_t) == 80u,
               "melonDS LAN DiscoveryData ABI mismatch");

static enet_api_t enet;
static ENetHost *enet_host;
static ENetPeer *server_peer;
static int discovery_socket = -1;
static int enet_initialized;
static int connected;
static int got_player_list;
static _Atomic int lan_ready;
static int begin_sent;
static int assigned_player_id;
static uint64_t retry_after_ms;
static seedless_melonds_packet_fn receive_packet;
static seedless_melonds_log_fn log_message;

static uint64_t now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void log_text(int level, const char *message)
{
    if (log_message)
        log_message(level, message);
}

static void write_u32le(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static uint32_t read_u32le(const uint8_t *in)
{
    return (uint32_t)in[0] | ((uint32_t)in[1] << 8) |
           ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
}

static void write_u64le(uint8_t *out, uint64_t value)
{
    write_u32le(out, (uint32_t)value);
    write_u32le(out + 4, (uint32_t)(value >> 32));
}

static uint64_t read_u64le(const uint8_t *in)
{
    return (uint64_t)read_u32le(in) | ((uint64_t)read_u32le(in + 4) << 32);
}

static int load_symbol(void *library, const char *name, void *target,
                        size_t target_size)
{
    void *symbol = dlsym(library, name);
    if (!symbol || target_size != sizeof(symbol))
        return 0;
    memcpy(target, &symbol, sizeof(symbol));
    return 1;
}

static void *open_adjacent_enet(const char *name)
{
    Dl_info module;
    const char *slash;
    char path[4096];
    size_t prefix;
    size_t length;

    if (!dladdr((void *)&enet, &module) || !module.dli_fname)
        return NULL;
    slash = strrchr(module.dli_fname, '/');
    if (!slash)
        return NULL;
    prefix = (size_t)(slash - module.dli_fname) + 1u;
    length = strlen(name);
    if (prefix + length >= sizeof(path))
        return NULL;
    memcpy(path, module.dli_fname, prefix);
    memcpy(path + prefix, name, length + 1u);
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}

static int enet_load(void)
{
    if (enet.library)
        return 1;
    enet.library = dlopen("libenet.so.7", RTLD_NOW | RTLD_LOCAL);
    if (!enet.library)
        enet.library = dlopen("libenet.so", RTLD_NOW | RTLD_LOCAL);
    if (!enet.library)
        enet.library = open_adjacent_enet("libenet.so.7");
    if (!enet.library)
        enet.library = open_adjacent_enet("libenet.so");
    if (!enet.library) {
        log_text(RETRO_LOG_ERROR, "melonDS LAN: libenet.so.7 is unavailable\n");
        return 0;
    }
#define LOAD_ENET(member, symbol) \
    if (!load_symbol(enet.library, symbol, &enet.member, sizeof(enet.member))) \
        goto fail
    LOAD_ENET(initialize, "enet_initialize");
    LOAD_ENET(deinitialize, "enet_deinitialize");
    LOAD_ENET(host_create, "enet_host_create");
    LOAD_ENET(host_destroy, "enet_host_destroy");
    LOAD_ENET(host_connect, "enet_host_connect");
    LOAD_ENET(host_service, "enet_host_service");
    LOAD_ENET(host_broadcast, "enet_host_broadcast");
    LOAD_ENET(host_flush, "enet_host_flush");
    LOAD_ENET(peer_send, "enet_peer_send");
    LOAD_ENET(peer_disconnect, "enet_peer_disconnect");
    LOAD_ENET(packet_create, "enet_packet_create");
    LOAD_ENET(packet_destroy, "enet_packet_destroy");
#undef LOAD_ENET
    if (enet.initialize() != 0)
        goto fail;
    enet_initialized = 1;
    return 1;
fail:
    log_text(RETRO_LOG_ERROR, "melonDS LAN: incompatible ENet runtime\n");
    dlclose(enet.library);
    memset(&enet, 0, sizeof(enet));
    return 0;
}

static int discovery_open(void)
{
    struct sockaddr_in addr;
    int flags;
    int reuse = 1;
    int broadcast = 1;

    if (discovery_socket >= 0)
        return 1;
    discovery_socket = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (discovery_socket < 0)
        return 0;
    (void)setsockopt(discovery_socket, SOL_SOCKET, SO_REUSEADDR, &reuse,
                     sizeof(reuse));
    (void)setsockopt(discovery_socket, SOL_SOCKET, SO_BROADCAST, &broadcast,
                     sizeof(broadcast));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(MELONDS_DISCOVERY_PORT);
    if (bind(discovery_socket, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(discovery_socket);
        discovery_socket = -1;
        return 0;
    }
    flags = fcntl(discovery_socket, F_GETFL, 0);
    if (flags >= 0)
        (void)fcntl(discovery_socket, F_SETFL, flags | O_NONBLOCK);
    return 1;
}

static void destroy_session(void)
{
    if (enet_host) {
        if (server_peer && connected)
            enet.peer_disconnect(server_peer, 0);
        enet.host_destroy(enet_host);
        enet_host = NULL;
    }
    server_peer = NULL;
    connected = 0;
    got_player_list = 0;
    atomic_store(&lan_ready, 0);
    begin_sent = 0;
    assigned_player_id = -1;
}

static void lan_close(void)
{
    destroy_session();
    if (discovery_socket >= 0) {
        close(discovery_socket);
        discovery_socket = -1;
    }
}

static void enqueue_discovery_host(void)
{
    uint8_t data[sizeof(melon_discovery_t) + 16];
    struct sockaddr_in from;
    socklen_t from_length;
    ssize_t got;

    if (discovery_socket < 0 || enet_host)
        return;
    for (;;) {
        from_length = sizeof(from);
        got = recvfrom(discovery_socket, data, sizeof(data), 0,
                       (struct sockaddr *)&from, &from_length);
        if (got < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            return;
        }
        if (got < (ssize_t)sizeof(melon_discovery_t) ||
            read_u32le(data) != 0x444e414cu || read_u32le(data + 4) != 1u ||
            data[76] > 16u || data[77] > 16u || data[76] >= data[77])
            continue;

        if (!enet_load())
            return;
        enet_host = enet.host_create(NULL, 16, 2, 0, 0);
        if (!enet_host)
            return;
        {
            ENetAddress host;
            host.host = from.sin_addr.s_addr;
            host.port = MELONDS_LAN_PORT;
            server_peer = enet.host_connect(enet_host, &host, 2, 0);
        }
        if (!server_peer) {
            enet.host_destroy(enet_host);
            enet_host = NULL;
            retry_after_ms = now_ms() + 1000u;
            continue;
        }
        log_text(RETRO_LOG_INFO, "melonDS LAN: discovered a session; connecting\n");
        return;
    }
}

static int send_control(ENetPeer *peer, const void *data, size_t length)
{
    ENetPacket *packet = enet.packet_create(data, length,
                                             ENET_PACKET_FLAG_RELIABLE);
    if (!packet)
        return 0;
    if (enet.peer_send(peer, 0, packet) < 0) {
        enet.packet_destroy(packet);
        return 0;
    }
    enet.host_flush(enet_host);
    return 1;
}

static void send_player_info(uint8_t id)
{
    uint8_t cmd[9 + MELONDS_PLAYER_SIZE] = {0};
    melon_player_t player;
    memset(&player, 0, sizeof(player));
    player.id = id;
    memcpy(player.name, "SeedlessDS", sizeof("SeedlessDS"));
    player.status = 3; /* Player_Connecting */
    write_u32le(cmd, 2u); /* Cmd_PlayerInfo */
    write_u32le(cmd + 1, MELONDS_LAN_MAGIC);
    write_u32le(cmd + 5, MELONDS_PROTOCOL_VERSION);
    memcpy(cmd + 9, &player, sizeof(player));
    (void)send_control(server_peer, cmd, sizeof(cmd));
    assigned_player_id = id;
}

static void send_player_connect(void)
{
    const uint8_t cmd = 4; /* Cmd_PlayerConnect */
    if (!server_peer || !got_player_list || begin_sent)
        return;
    if (send_control(server_peer, &cmd, sizeof(cmd))) {
        begin_sent = 1;
    }
}

static void send_player_disconnect(void)
{
    const uint8_t cmd = 5; /* Cmd_PlayerDisconnect */
    if (!server_peer || !begin_sent)
        return;
    (void)send_control(server_peer, &cmd, sizeof(cmd));
    begin_sent = 0;
}

static void receive_mp(ENetEvent *event)
{
    const uint8_t *data = event->packet->data;
    size_t length = event->packet->dataLength;
    uint32_t type;
    uint32_t payload_length;
    uint32_t sender;
    uint8_t kind;
    uint16_t aid = 0;
    uint64_t timestamp;

    if (length < MELONDS_PACKET_HEADER_SIZE ||
        read_u32le(data) != MELONDS_PACKET_MAGIC)
        return;
    sender = read_u32le(data + 4);
    type = read_u32le(data + 8);
    payload_length = read_u32le(data + 12);
    timestamp = read_u64le(data + 16);
    if (sender == (uint32_t)assigned_player_id ||
        payload_length != length - MELONDS_PACKET_HEADER_SIZE ||
        payload_length > MELONDS_PACKET_LIMIT)
        return;
    if ((type & 0xffffu) == 2u) {
        kind = 2;
        aid = (uint16_t)(type >> 16);
    } else if ((type & 0xffffu) == 1u) {
        kind = 1;
    } else if ((type & 0xffffu) == 0u || (type & 0xffffu) == 3u) {
        /* melonDS ACKs use the same DS radio-frame receive path. */
        kind = 0;
    } else {
        return;
    }
    if (receive_packet)
        receive_packet(kind, aid, timestamp,
                       data + MELONDS_PACKET_HEADER_SIZE, payload_length);
}

static void receive_control(ENetEvent *event)
{
    const uint8_t *data = event->packet->data;
    size_t length = event->packet->dataLength;
    uint8_t command;

    if (length < 1)
        return;
    command = data[0];
    if (command == 1 && length == 11 &&
        read_u32le(data + 1) == MELONDS_LAN_MAGIC &&
        read_u32le(data + 5) == MELONDS_PROTOCOL_VERSION && data[9] > 0 &&
        data[9] < 16 && data[10] > data[9] && data[10] <= 16) {
        send_player_info(data[9]);
    } else if (command == 3 && length == MELONDS_PLAYER_LIST_SIZE &&
               data[1] <= 16 && assigned_player_id >= 0) {
        const uint8_t *players = data + 2;
        const uint8_t *host = players; /* melonDS assigns player zero as host */
        if (read_u32le(host + 36) == 2u) {
            got_player_list = 1;
            atomic_store(&lan_ready, 1);
            log_text(RETRO_LOG_INFO, "melonDS LAN: joined melonDS host session\n");
        }
    }
}

static void process_events(void)
{
    ENetEvent event;
    while (enet_host && enet.host_service(enet_host, &event, 0) > 0) {
        if (event.type == ENET_EVENT_TYPE_CONNECT) {
            if (event.peer == server_peer)
                connected = 1;
        } else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
            if (event.peer == server_peer) {
                log_text(RETRO_LOG_WARN, "melonDS LAN: host disconnected\n");
                destroy_session();
                retry_after_ms = now_ms() + 1000u;
                break;
            }
        } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
            if (event.channelID == 0)
                receive_control(&event);
            else if (event.channelID == 1)
                receive_mp(&event);
            enet.packet_destroy(event.packet);
        }
    }
}

void seedless_melonds_lan_init(seedless_melonds_packet_fn receive,
                               seedless_melonds_log_fn log)
{
    receive_packet = receive;
    log_message = log;
}

void seedless_melonds_lan_pump(int enabled, int begin)
{
    if (!enabled) {
        if (enet_host || discovery_socket >= 0)
            lan_close();
        return;
    }
    if (!enet_host && discovery_socket < 0 && now_ms() >= retry_after_ms &&
        !discovery_open()) {
        log_text(RETRO_LOG_ERROR,
                 "melonDS LAN: could not listen for LAN discovery on UDP 7063\n");
        retry_after_ms = now_ms() + 5000u;
        return;
    }
    if (!enet_host && now_ms() >= retry_after_ms)
        enqueue_discovery_host();
    process_events();
    if (begin)
        send_player_connect();
    else
        send_player_disconnect();
    if (enet_host)
        enet.host_flush(enet_host);
}

int seedless_melonds_lan_ready(void)
{
    return atomic_load(&lan_ready);
}

int seedless_melonds_lan_send(uint8_t kind, uint16_t aid,
                              uint64_t timestamp,
                              const void *payload, size_t length)
{
    uint8_t packet_data[MELONDS_PACKET_HEADER_SIZE + MELONDS_PACKET_LIMIT];
    uint32_t type = kind;
    ENetPacket *packet;

    if (!enet_host || !server_peer || !connected || length > MELONDS_PACKET_LIMIT ||
        (!payload && length))
        return 0;
    if (kind == 2)
        type |= (uint32_t)aid << 16;
    write_u32le(packet_data, MELONDS_PACKET_MAGIC);
    write_u32le(packet_data + 4, (uint32_t)assigned_player_id);
    write_u32le(packet_data + 8, type);
    write_u32le(packet_data + 12, (uint32_t)length);
    write_u64le(packet_data + 16, timestamp);
    if (length)
        memcpy(packet_data + MELONDS_PACKET_HEADER_SIZE, payload, length);
    packet = enet.packet_create(packet_data, MELONDS_PACKET_HEADER_SIZE + length,
                                ENET_PACKET_FLAG_UNSEQUENCED);
    if (!packet)
        return 0;
    if (enet.peer_send(server_peer, 1, packet) < 0) {
        enet.packet_destroy(packet);
        return 0;
    }
    enet.host_flush(enet_host);
    return 1;
}

void seedless_melonds_lan_shutdown(void)
{
    lan_close();
    if (enet_initialized) {
        enet.deinitialize();
        enet_initialized = 0;
    }
    if (enet.library) {
        dlclose(enet.library);
        memset(&enet, 0, sizeof(enet));
    }
}
