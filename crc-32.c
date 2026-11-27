#include <stdint.h>
#include <stddef.h>

uint32_t crc32_init(void) {
    return 0xFFFFFFFFu;
}

uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++) {
            if (crc & 1u)
                crc = (crc >> 1) ^ 0xEDB88320u;
            else
                crc >>= 1;
        }
    }
    return crc;
}

uint32_t crc32_finish(uint32_t state) {
    return ~state;
}

uint32_t calculate_crc32(const uint8_t *data, size_t length) {
    return crc32_finish(crc32_update(crc32_init(), data, length));
}
