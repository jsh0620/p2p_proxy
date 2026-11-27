#define _POSIX_C_SOURCE 200809L
#include "protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define MAX_PEERS 256

typedef struct {
    int occupied;
    PeerInfo info;
} PeerEntry;

static PeerEntry peers[MAX_PEERS];

static ssize_t read_n(int fd, void *buffer, size_t length) {
    size_t received = 0;
    while (received < length) {
        ssize_t n = recv(fd, (char *)buffer + received, length - received, 0);
        if (n == 0) {
            if (received == 0) return 0;
            errno = ECONNRESET;
            return -1;
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        received += (size_t)n;
    }
    return (ssize_t)received;
}

static int write_n(int fd, const void *buffer, size_t length) {
    size_t sent = 0;
    while (sent < length) {
#ifdef MSG_NOSIGNAL
        ssize_t n = send(fd, (const char *)buffer + sent, length - sent, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, (const char *)buffer + sent, length - sent, 0);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int send_header(int fd, uint16_t type, uint32_t payload_len) {
    WireHeader header;
    header.magic = htonl(P2P_MAGIC);
    header.type = htons(type);
    header.reserved = 0;
    header.payload_len = htonl(payload_len);
    return write_n(fd, &header, sizeof(header));
}

static int receive_header(int fd, uint16_t *type, uint32_t *payload_len) {
    WireHeader header;
    ssize_t n = read_n(fd, &header, sizeof(header));
    if (n <= 0) return (int)n;
    if (ntohl(header.magic) != P2P_MAGIC) {
        errno = EPROTO;
        return -1;
    }
    *type = ntohs(header.type);
    *payload_len = ntohl(header.payload_len);
    return 1;
}

static int send_frame(int fd, uint16_t type, const void *payload, uint32_t length) {
    if (send_header(fd, type, length) != 0) return -1;
    return length == 0 ? 0 : write_n(fd, payload, length);
}

static int listen_ipv4(const char *port) {
    struct addrinfo hints, *results = NULL, *item;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    int status = getaddrinfo(NULL, port, &hints, &results);
    if (status != 0) {
        fprintf(stderr, "getaddrinfo(port %s): %s\n", port, gai_strerror(status));
        return -1;
    }

    int fd = -1;
    for (item = results; item != NULL; item = item->ai_next) {
        fd = socket(item->ai_family, item->ai_socktype, item->ai_protocol);
        if (fd < 0) continue;
        int yes = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        if (bind(fd, item->ai_addr, item->ai_addrlen) == 0 && listen(fd, 32) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(results);
    return fd;
}

static int valid_id(const char id[PEER_ID_LEN]) {
    return memchr(id, '\0', PEER_ID_LEN) != NULL && id[0] != '\0';
}

static PeerEntry *find_peer(const char *id) {
    for (size_t i = 0; i < MAX_PEERS; i++) {
        if (peers[i].occupied && strcmp(peers[i].info.peer_id, id) == 0) return &peers[i];
    }
    return NULL;
}

static int store_peer(const PeerInfo *info) {
    PeerEntry *entry = find_peer(info->peer_id);
    if (entry == NULL) {
        for (size_t i = 0; i < MAX_PEERS; i++) {
            if (!peers[i].occupied) {
                entry = &peers[i];
                break;
            }
        }
    }
    if (entry == NULL) return -1;
    entry->info = *info;
    entry->occupied = 1;
    return 0;
}

static void send_error(int fd, const char *message) {
    char text[ERROR_TEXT_LEN] = {0};
    snprintf(text, sizeof(text), "%s", message);
    send_frame(fd, MSG_ERROR, text, sizeof(text));
}

static void handle_register(int fd, uint32_t length) {
    if (length != sizeof(RelayRegister)) {
        send_error(fd, "invalid register message");
        return;
    }
    RelayRegister request;
    if (read_n(fd, &request, sizeof(request)) <= 0 || !valid_id(request.peer_id) ||
        request.ipv4 == htonl(INADDR_ANY) || ntohs(request.port) == 0) {
        send_error(fd, "invalid peer information");
        return;
    }

    PeerInfo info;
    memset(&info, 0, sizeof(info));
    memcpy(info.peer_id, request.peer_id, sizeof(info.peer_id));
    info.ipv4 = request.ipv4;
    info.port = request.port;
    if (store_peer(&info) != 0) {
        send_error(fd, "peer table is full");
        return;
    }

    char ip[INET_ADDRSTRLEN] = "?";
    struct in_addr address = { .s_addr = info.ipv4 };
    inet_ntop(AF_INET, &address, ip, sizeof(ip));
    printf("[Relay] registered %s at %s:%u\n", info.peer_id, ip, ntohs(info.port));
    send_frame(fd, MSG_REGISTERED, NULL, 0);
}

static void handle_lookup(int fd, uint32_t length) {
    if (length != sizeof(RelayLookup)) {
        send_error(fd, "invalid lookup message");
        return;
    }
    RelayLookup request;
    if (read_n(fd, &request, sizeof(request)) <= 0 || !valid_id(request.requester_id) ||
        !valid_id(request.target_id)) {
        send_error(fd, "invalid peer ID");
        return;
    }
    PeerEntry *entry = find_peer(request.target_id);
    if (entry == NULL) {
        send_error(fd, "target peer is not registered");
        return;
    }

    char ip[INET_ADDRSTRLEN] = "?";
    struct in_addr address = { .s_addr = entry->info.ipv4 };
    inet_ntop(AF_INET, &address, ip, sizeof(ip));
    printf("[Relay] lookup from %s for %s, returning %s:%u\n",
           request.requester_id, request.target_id, ip, ntohs(entry->info.port));
    send_frame(fd, MSG_PEER_INFO, &entry->info, sizeof(entry->info));
}

static void handle_client(int fd) {
    uint16_t type = 0;
    uint32_t length = 0;
    int status = receive_header(fd, &type, &length);
    if (status <= 0) return;
    if (length > sizeof(RelayLookup)) {
        send_error(fd, "message too large");
        return;
    }
    switch (type) {
        case MSG_REGISTER:
            handle_register(fd, length);
            break;
        case MSG_LOOKUP:
            handle_lookup(fd, length);
            break;
        default:
            send_error(fd, "unsupported relay message");
            break;
    }
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <listen_port>\n", argv[0]);
        return 2;
    }
    unsigned long port = strtoul(argv[1], NULL, 10);
    if (port == 0 || port > 65535) {
        fprintf(stderr, "Invalid listen port: %s\n", argv[1]);
        return 2;
    }

    int listen_fd = listen_ipv4(argv[1]);
    if (listen_fd < 0) {
        perror("listen");
        return 1;
    }
    printf("[Relay] signaling server listening on TCP port %lu\n", port);
    printf("[Relay] it exchanges peer IDs and endpoints only; it does not forward file data.\n");

    for (;;) {
        int client_fd = accept(listen_fd, NULL, NULL);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            continue;
        }
        handle_client(client_fd);
        close(client_fd);
    }
}

