#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include "protocol.h"

#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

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
    if (send_header(fd, type, length) < 0) return -1;
    return length == 0 ? 0 : write_n(fd, payload, length);
}

static int connect_ipv4(const char *host, const char *port) {
    struct addrinfo hints, *results = NULL, *item;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int status = getaddrinfo(host, port, &hints, &results);
    if (status != 0) {
        fprintf(stderr, "getaddrinfo(%s): %s\n", host, gai_strerror(status));
        return -1;
    }

    int fd = -1;
    for (item = results; item != NULL; item = item->ai_next) {
        fd = socket(item->ai_family, item->ai_socktype, item->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, item->ai_addr, item->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(results);
    return fd;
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
        if (bind(fd, item->ai_addr, item->ai_addrlen) == 0 && listen(fd, 16) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(results);
    return fd;
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *backslash = strrchr(path, '\\');
    const char *last = slash;
    if (backslash != NULL && (last == NULL || backslash > last)) last = backslash;
    return last == NULL ? path : last + 1;
}

static int file_crc(FILE *fp, uint64_t file_size, uint32_t *result) {
    uint8_t buffer[CHUNK_SIZE];
    uint64_t remaining = file_size;
    uint32_t state = crc32_init();
    if (fseeko(fp, 0, SEEK_SET) != 0) return -1;
    while (remaining > 0) {
        size_t want = remaining < sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
        size_t n = fread(buffer, 1, want, fp);
        if (n != want) {
            errno = EIO;
            return -1;
        }
        state = crc32_update(state, buffer, n);
        remaining -= n;
    }
    *result = crc32_finish(state);
    return fseeko(fp, 0, SEEK_SET);
}

static int send_error(int fd, const char *message) {
    char text[ERROR_TEXT_LEN] = {0};
    snprintf(text, sizeof(text), "%s", message);
    return send_frame(fd, MSG_ERROR, text, sizeof(text));
}

static int send_file(int fd, const char *filepath) {
    FILE *fp = fopen(filepath, "rb");
    if (fp == NULL) {
        perror("fopen");
        send_error(fd, "file open failed");
        return -1;
    }
    if (fseeko(fp, 0, SEEK_END) != 0) {
        perror("fseeko");
        fclose(fp);
        send_error(fd, "file size check failed");
        return -1;
    }
    off_t end = ftello(fp);
    if (end < 0 || fseeko(fp, 0, SEEK_SET) != 0) {
        perror("ftello/fseeko");
        fclose(fp);
        send_error(fd, "file size check failed");
        return -1;
    }
    uint64_t file_size = (uint64_t)end;
    uint64_t chunks64 = (file_size + CHUNK_SIZE - 1u) / CHUNK_SIZE;
    if (chunks64 > UINT32_MAX) {
        fprintf(stderr, "File has too many chunks for this protocol.\n");
        fclose(fp);
        send_error(fd, "file too large");
        return -1;
    }

    uint32_t total_crc;
    if (file_crc(fp, file_size, &total_crc) != 0) {
        perror("file CRC");
        fclose(fp);
        send_error(fd, "file read failed");
        return -1;
    }

    FileHeader file_header;
    memset(&file_header, 0, sizeof(file_header));
    file_header.magic = htonl(P2P_MAGIC);
    snprintf(file_header.filename, sizeof(file_header.filename), "%s", base_name(filepath));
    file_header.filesize = htobe64(file_size);
    file_header.total_chunks = htonl((uint32_t)chunks64);
    file_header.file_crc32 = htonl(total_crc);
    if (send_frame(fd, MSG_FILE_HEADER, &file_header, sizeof(file_header)) != 0) {
        perror("send file header");
        fclose(fp);
        return -1;
    }

    uint8_t buffer[CHUNK_SIZE];
    uint32_t chunk_id = 0;
    size_t bytes_read;
    while ((bytes_read = fread(buffer, 1, sizeof(buffer), fp)) > 0) {
        ChunkHeader chunk;
        chunk.chunk_id = htonl(chunk_id);
        chunk.chunk_size = htonl((uint32_t)bytes_read);
        chunk.chunk_crc32 = htonl(calculate_crc32(buffer, bytes_read));

        if (send_header(fd, MSG_FILE_CHUNK, (uint32_t)(sizeof(chunk) + bytes_read)) != 0 ||
            write_n(fd, &chunk, sizeof(chunk)) != 0 ||
            write_n(fd, buffer, bytes_read) != 0) {
            perror("send chunk");
            fclose(fp);
            return -1;
        }
        chunk_id++;
        printf("\r[Peer] sent chunk %u / %u", chunk_id, (uint32_t)chunks64);
        fflush(stdout);
    }
    if (ferror(fp)) {
        perror("fread");
        fclose(fp);
        return -1;
    }
    fclose(fp);
    if (send_header(fd, MSG_FILE_DONE, 0) != 0) {
        perror("send done");
        return -1;
    }
    printf("\n[Peer] sent %s (%llu bytes, CRC32 0x%08X)\n",
           file_header.filename, (unsigned long long)file_size, total_crc);
    return 0;
}

static void handle_peer_request(int fd, const char *shared_file) {
    uint16_t type = 0;
    uint32_t length = 0;
    int status = receive_header(fd, &type, &length);
    if (status <= 0 || type != MSG_GET_FILE || length != FILENAME_LEN) {
        send_error(fd, "invalid request");
        return;
    }
    char requested[FILENAME_LEN];
    if (read_n(fd, requested, sizeof(requested)) <= 0) return;
    requested[sizeof(requested) - 1] = '\0';
    if (strcmp(requested, base_name(shared_file)) != 0) {
        send_error(fd, "file not available");
        return;
    }
    send_file(fd, shared_file);
}

static int register_peer(const char *peer_id, const char *advertise_ip,
                         const char *peer_port, const char *relay_host,
                         const char *relay_port) {
    RelayRegister request;
    memset(&request, 0, sizeof(request));
    snprintf(request.peer_id, sizeof(request.peer_id), "%s", peer_id);
    if (inet_pton(AF_INET, advertise_ip, &request.ipv4) != 1) {
        fprintf(stderr, "Invalid advertised IPv4 address: %s\n", advertise_ip);
        return -1;
    }
    unsigned long port = strtoul(peer_port, NULL, 10);
    if (port == 0 || port > 65535) {
        fprintf(stderr, "Invalid peer port: %s\n", peer_port);
        return -1;
    }
    request.port = htons((uint16_t)port);

    int fd = connect_ipv4(relay_host, relay_port);
    if (fd < 0) {
        perror("connect relay");
        return -1;
    }
    if (send_frame(fd, MSG_REGISTER, &request, sizeof(request)) != 0) {
        perror("send register");
        close(fd);
        return -1;
    }
    uint16_t type = 0;
    uint32_t length = 0;
    int status = receive_header(fd, &type, &length);
    if (status <= 0 || type != MSG_REGISTERED || length != 0) {
        fprintf(stderr, "Relay rejected peer registration.\n");
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int run_serve_mode(const char *peer_id, const char *advertise_ip,
                          const char *peer_port, const char *relay_host,
                          const char *relay_port, const char *file_path) {
    FILE *test = fopen(file_path, "rb");
    if (test == NULL) {
        perror("open shared file");
        return 1;
    }
    fclose(test);
    if (strlen(peer_id) == 0 || strlen(peer_id) >= PEER_ID_LEN) {
        fprintf(stderr, "peer_id must be 1 to %u characters.\n", PEER_ID_LEN - 1);
        return 2;
    }

    int listen_fd = listen_ipv4(peer_port);
    if (listen_fd < 0) {
        perror("listen");
        return 1;
    }
    if (register_peer(peer_id, advertise_ip, peer_port, relay_host, relay_port) != 0) {
        close(listen_fd);
        return 1;
    }

    printf("[Peer %s] listening on %s:%s, sharing %s\n",
           peer_id, advertise_ip, peer_port, base_name(file_path));
    printf("[Peer] relay %s:%s stores this address. Ctrl+C to stop.\n", relay_host, relay_port);
    for (;;) {
        int client_fd = accept(listen_fd, NULL, NULL);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            continue;
        }
        printf("[Peer] direct connection accepted\n");
        handle_peer_request(client_fd, file_path);
        close(client_fd);
    }
}

static int lookup_peer(const char *requester_id, const char *target_id,
                       const char *relay_host, const char *relay_port,
                       PeerInfo *peer) {
    RelayLookup request;
    memset(&request, 0, sizeof(request));
    snprintf(request.requester_id, sizeof(request.requester_id), "%s", requester_id);
    snprintf(request.target_id, sizeof(request.target_id), "%s", target_id);

    int fd = connect_ipv4(relay_host, relay_port);
    if (fd < 0) {
        perror("connect relay");
        return -1;
    }
    if (send_frame(fd, MSG_LOOKUP, &request, sizeof(request)) != 0) {
        perror("send lookup");
        close(fd);
        return -1;
    }

    uint16_t type = 0;
    uint32_t length = 0;
    int status = receive_header(fd, &type, &length);
    if (status <= 0) {
        fprintf(stderr, "No response from relay.\n");
        close(fd);
        return -1;
    }
    if (type == MSG_ERROR) {
        char text[ERROR_TEXT_LEN + 1] = {0};
        if (length > ERROR_TEXT_LEN || read_n(fd, text, length) <= 0) {
            fprintf(stderr, "Relay lookup failed.\n");
        } else {
            fprintf(stderr, "Relay: %s\n", text);
        }
        close(fd);
        return -1;
    }
    if (type != MSG_PEER_INFO || length != sizeof(*peer) || read_n(fd, peer, sizeof(*peer)) <= 0) {
        fprintf(stderr, "Invalid response from relay.\n");
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int receive_file(int fd, const char *output_path) {
    uint16_t type = 0;
    uint32_t length = 0;
    if (receive_header(fd, &type, &length) <= 0 || type != MSG_FILE_HEADER || length != sizeof(FileHeader)) {
        fprintf(stderr, "Expected file header.\n");
        return -1;
    }
    FileHeader header;
    if (read_n(fd, &header, sizeof(header)) <= 0 || ntohl(header.magic) != P2P_MAGIC ||
        memchr(header.filename, '\0', sizeof(header.filename)) == NULL) {
        fprintf(stderr, "Invalid file header.\n");
        return -1;
    }
    uint64_t file_size = be64toh(header.filesize);
    uint32_t total_chunks = ntohl(header.total_chunks);
    uint32_t expected_crc = ntohl(header.file_crc32);
    uint64_t expected_chunks = (file_size + CHUNK_SIZE - 1u) / CHUNK_SIZE;
    if (expected_chunks != total_chunks) {
        fprintf(stderr, "Inconsistent file size and chunk count.\n");
        return -1;
    }

    FILE *fp = fopen(output_path, "wb");
    if (fp == NULL) {
        perror("open output file");
        return -1;
    }
    printf("[Peer] receiving %s (%llu bytes) into %s\n",
           header.filename, (unsigned long long)file_size, output_path);

    uint8_t buffer[CHUNK_SIZE];
    uint32_t state = crc32_init();
    uint64_t total_bytes = 0;
    int result = -1;
    for (uint32_t expected_id = 0; expected_id < total_chunks; expected_id++) {
        if (receive_header(fd, &type, &length) <= 0 || type != MSG_FILE_CHUNK ||
            length < sizeof(ChunkHeader) || length > sizeof(ChunkHeader) + CHUNK_SIZE) {
            fprintf(stderr, "Invalid chunk frame.\n");
            goto done;
        }
        ChunkHeader chunk;
        if (read_n(fd, &chunk, sizeof(chunk)) <= 0) goto done;
        uint32_t chunk_id = ntohl(chunk.chunk_id);
        uint32_t chunk_size = ntohl(chunk.chunk_size);
        uint32_t chunk_crc = ntohl(chunk.chunk_crc32);
        if (chunk_id != expected_id || chunk_size == 0 || chunk_size > CHUNK_SIZE ||
            length != sizeof(ChunkHeader) + chunk_size ||
            read_n(fd, buffer, chunk_size) <= 0) {
            fprintf(stderr, "Invalid chunk data.\n");
            goto done;
        }
        if (calculate_crc32(buffer, chunk_size) != chunk_crc) {
            fprintf(stderr, "Chunk %u CRC32 mismatch.\n", chunk_id);
            goto done;
        }
        if (fwrite(buffer, 1, chunk_size, fp) != chunk_size) {
            perror("write output file");
            goto done;
        }
        state = crc32_update(state, buffer, chunk_size);
        total_bytes += chunk_size;
        printf("\r[Peer] received chunk %u / %u", expected_id + 1, total_chunks);
        fflush(stdout);
    }
    if (receive_header(fd, &type, &length) <= 0 || type != MSG_FILE_DONE || length != 0) {
        fprintf(stderr, "Missing transfer completion frame.\n");
        goto done;
    }
    if (total_bytes != file_size || crc32_finish(state) != expected_crc) {
        fprintf(stderr, "Whole-file CRC32 or size mismatch.\n");
        goto done;
    }
    result = 0;
    printf("\n[Peer] transfer complete. CRC32 0x%08X verified.\n", expected_crc);

done:
    if (fclose(fp) != 0) {
        perror("close output file");
        result = -1;
    }
    if (result != 0) unlink(output_path);
    return result;
}

static int run_get_mode_valid(const char *my_id, const char *target_id,
                              const char *relay_host, const char *relay_port,
                              const char *remote_filename, const char *output_path) {
    if (strlen(my_id) >= PEER_ID_LEN || strlen(target_id) >= PEER_ID_LEN ||
        strlen(remote_filename) >= FILENAME_LEN) {
        fprintf(stderr, "Peer IDs or filename are too long.\n");
        return 2;
    }
    PeerInfo peer;
    if (lookup_peer(my_id, target_id, relay_host, relay_port, &peer) != 0) return 1;

    struct in_addr address = { .s_addr = peer.ipv4 };
    char ip[INET_ADDRSTRLEN];
    if (inet_ntop(AF_INET, &address, ip, sizeof(ip)) == NULL) {
        perror("inet_ntop");
        return 1;
    }
    char port[6];
    snprintf(port, sizeof(port), "%u", ntohs(peer.port));
    printf("[Peer %s] connecting directly to %s at %s:%s\n", my_id, peer.peer_id, ip, port);

    int fd = connect_ipv4(ip, port);
    if (fd < 0) {
        perror("direct connect to peer");
        fprintf(stderr, "Check that the advertised address is reachable and this peer's outbound firewall permits it.\n");
        return 1;
    }

    char request[FILENAME_LEN] = {0};
    snprintf(request, sizeof(request), "%s", remote_filename);
    if (send_frame(fd, MSG_GET_FILE, request, sizeof(request)) != 0) {
        perror("send file request");
        close(fd);
        return 1;
    }
    int result = receive_file(fd, output_path);
    close(fd);
    return result == 0 ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "Usage:\n"
                "  %s serve <peer_id> <advertise_ipv4> <peer_port> <relay_host> <relay_port> <file_path>\n"
                "  %s get <my_id> <target_id> <relay_host> <relay_port> <remote_filename> <output_path>\n",
                argv[0], argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "serve") == 0) {
        if (argc != 8) {
            fprintf(stderr, "Usage: %s serve <peer_id> <advertise_ipv4> <peer_port> <relay_host> <relay_port> <file_path>\n", argv[0]);
            return 2;
        }
        return run_serve_mode(argv[2], argv[3], argv[4], argv[5], argv[6], argv[7]);
    }
    if (strcmp(argv[1], "get") == 0) {
        if (argc != 8) {
            fprintf(stderr, "Usage: %s get <my_id> <target_id> <relay_host> <relay_port> <remote_filename> <output_path>\n", argv[0]);
            return 2;
        }
        return run_get_mode_valid(argv[2], argv[3], argv[4], argv[5], argv[6], argv[7]);
    }
    fprintf(stderr, "Unknown mode: %s\n", argv[1]);
    return 2;
}
