#include "protocol.h"
#include <string.h>

/*
 * Helper functions to convert 16-bit and 32-bit integers between
 * Host Byte Order and Network Byte Order (Big-Endian).
 * Writing these explicitly in pure C makes `crc32.c` 100% portable
 * while matching standard POSIX htons/ntohs/htonl/ntohl byte-for-byte.
 */
 /*NOTES: These helper functions divide 16 bit and 32 bit numbers into
 8 bit blocks, and reMake them into 16-32 bit numbers.it is used to make the byte ordering big endian
 like we use in the network, cpus turn them into little endian.
 Writing back just OR's the blocks back.
 1u and 0u are unsinged 0's, important for bitwise operations.
 */

static void write_u16_be(uint8_t *dst, uint16_t val) {//16 bit to 8bit blocks
    dst[0] = (uint8_t)((val >> 8) & 0xFF);
    dst[1] = (uint8_t)(val & 0xFF);
}

static uint16_t read_u16_be(const uint8_t *src) {//8 bit blocks to 16bit data
    return (uint16_t)(((uint16_t)src[0] << 8) | (uint16_t)src[1]);
}

static void write_u32_be(uint8_t *dst, uint32_t val) {//32 bit to 8 bit blocks
    dst[0] = (uint8_t)((val >> 24) & 0xFF);  //dst(x) means x steps away from dst.
    dst[1] = (uint8_t)((val >> 16) & 0xFF);
    dst[2] = (uint8_t)((val >> 8)  & 0xFF);
    dst[3] = (uint8_t)(val & 0xFF);
}

static uint32_t read_u32_be(const uint8_t *src) {//8 bit blocks to 32 bit data
    return ((uint32_t)src[0] << 24) |
           ((uint32_t)src[1] << 16) |
           ((uint32_t)src[2] << 8)  |
           ((uint32_t)src[3]);
}

/* 
 * IEEE 802.3 CRC-32 IMPLEMENTATION (No external libraries)-------------------------------
 *
 * Standard parameters:
 *   - Generator polynomial (normal)    : 0x04C11DB7
 *   - Generator polynomial (reflected) : 0xEDB88320
 *   - Initial register value           : 0xFFFFFFFF
 *   - Final XOR value                  : 0xFFFFFFFF
 * */
uint32_t compute_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;

    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int bit = 0; bit < 8; bit++) {
            if (crc & 1u) {
                crc = (crc >> 1) ^ 0xEDB88320u; //default divisor
            } else {
                crc = (crc >> 1);
            }
        }
    }

    return crc ^ 0xFFFFFFFFu;//xor it back to original.
}

size_t pkt_build(uint8_t *out_buf,
                 uint8_t type,
                 uint8_t seq_num,
                 const uint8_t *payload,
                 uint16_t payload_len) {
    if (payload_len > MAX_PAYLOAD_CAP) {
        return 0;
    }
    if (payload_len > 0 && payload == NULL) {
        return 0;
    }

    /* Step 1: Fill the 8-byte header with crc32 = 0 */
    out_buf[0] = type;
    out_buf[1] = seq_num;
    write_u16_be(&out_buf[2], payload_len); 
    write_u32_be(&out_buf[4], 0u);  // 32 zero bits before CRC calculation 

    // Step 2: Copy payload bytes right after the 8-byte header 
    if (payload_len > 0) {
        memcpy(&out_buf[PKT_HEADER_SIZE], payload, payload_len);
    }

    // Step 3: Compute CRC over entire packet (header + payload) 
    size_t total_len = PKT_HEADER_SIZE + (size_t)payload_len;
    uint32_t crc = compute_crc32(out_buf, total_len);

    // Step 4: Store computed CRC-32 into header bytes 4..7 
    write_u32_be(&out_buf[4], crc);

    return total_len;
}

bool pkt_parse_and_verify(const uint8_t *raw_buf,
                          size_t raw_len,
                          PacketHeader *out_hdr,
                          const uint8_t **out_payload) {
                            //----Safety 
    /* Must have at least the 8-byte fixed header */
    if (raw_buf == NULL || out_hdr == NULL || raw_len < PKT_HEADER_SIZE) {
        return false;
    }

    uint16_t payload_len = read_u16_be(&raw_buf[2]);

    /* Verify actual UDP datagram length matches header's payload_len */
    if (payload_len > MAX_PAYLOAD_CAP ||
        raw_len != (size_t)PKT_HEADER_SIZE + (size_t)payload_len) {
        return false;
    }//return false if somethings wrong with the packet.

    /* Step 1: Extract received CRC-32 from bytes 4..7 */
    uint32_t received_crc = read_u32_be(&raw_buf[4]);

    /*
     * Step 2: Recompute CRC-32 with bytes 4..7 treated as 0,
     * matching the exact byte sequence the Sender fed into compute_crc32().
     */
    uint8_t header_copy[PKT_HEADER_SIZE];
    memcpy(header_copy, raw_buf, PKT_HEADER_SIZE);
    write_u32_be(&header_copy[4], 0u);

    /* Feed the 8-byte zeroed header, then the payload bytes */
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < PKT_HEADER_SIZE; i++) {
        crc ^= (uint32_t)header_copy[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);//is the current bit 1? if yes,slide and extract the divisor
        }//if not, just slide
    }
    for (size_t i = PKT_HEADER_SIZE; i < raw_len; i++) {
        crc ^= (uint32_t)raw_buf[i];//crc all of the payload
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    uint32_t computed_crc = crc ^ 0xFFFFFFFFu;

    /* Step 3: Compare received vs computed CRC-32 */
    if (received_crc != computed_crc) {
        return false;
    }

    /* Packet is valid! Populate output header struct */
    out_hdr->type        = raw_buf[0];
    out_hdr->seq_num     = raw_buf[1];
    out_hdr->payload_len = payload_len;
    out_hdr->crc32       = received_crc;

    if (out_payload != NULL) {
        *out_payload = (payload_len > 0) ? &raw_buf[PKT_HEADER_SIZE] : NULL;
    }

    return true;
}

const char *pkt_type_str(uint8_t type) {//parse helper
    switch (type) {
        case PKT_DATA:    return "DATA";
        case PKT_ACK:     return "ACK";
        case PKT_FIN:     return "FIN";
        case PKT_FIN_ACK: return "FIN_ACK";
        default:          return "UNKNOWN";
    }
}
