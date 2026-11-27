#ifndef P2P_PROTOCOL_H
#define P2P_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#define P2P_MAGIC 0x50325046u /* "P2PF" */
#define CHUNK_SIZE 4096u
#define PEER_ID_LEN 32u
#define FILENAME_LEN 256u
#define ERROR_TEXT_LEN 128u

/* Every message starts with this network-byte-order frame header. */
typedef struct {
    uint32_t magic;
    uint16_t type;
    uint16_t reserved;
    uint32_t payload_len;
} WireHeader;

enum MessageType {
    MSG_REGISTER = 1,
    MSG_REGISTERED = 2,
    MSG_LOOKUP = 3,
    MSG_PEER_INFO = 4,
    MSG_ERROR = 5,
    MSG_GET_FILE = 10,
    MSG_FILE_HEADER = 11,
    MSG_FILE_CHUNK = 12,
    MSG_FILE_DONE = 13
};

#pragma pack(push, 1)
typedef struct {
    char peer_id[PEER_ID_LEN];
    uint32_t ipv4;       /* IPv4 address in network byte order */
    uint16_t port;       /* Port in network byte order */
    uint16_t reserved;
} RelayRegister;

typedef struct {
    char requester_id[PEER_ID_LEN];
    char target_id[PEER_ID_LEN];
} RelayLookup;

typedef struct {
    char peer_id[PEER_ID_LEN];
    uint32_t ipv4;       /* IPv4 address in network byte order */
    uint16_t port;       /* Port in network byte order */
    uint16_t reserved;
} PeerInfo;

typedef struct {
    uint32_t magic;
    char filename[FILENAME_LEN];
    uint64_t filesize;
    uint32_t total_chunks;
    uint32_t file_crc32;
} FileHeader;

typedef struct {
    uint32_t chunk_id;
    uint32_t chunk_size;
    uint32_t chunk_crc32;
} ChunkHeader;
#pragma pack(pop)

uint32_t crc32_init(void);
uint32_t crc32_update(uint32_t state, const uint8_t *data, size_t length);
uint32_t crc32_finish(uint32_t state);
uint32_t calculate_crc32(const uint8_t *data, size_t length);

#endif
