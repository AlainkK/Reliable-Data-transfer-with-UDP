#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>


 //* 1. PROTOCOL CONSTANTS-------------------------


#define PKT_HEADER_SIZE     8       // 1B type + 1B seq + 2B len + 4B crc32 
#define DEFAULT_MAX_PAYLOAD 1024    //base payload size
#define MAX_PAYLOAD_CAP     16384   // hardcap to secure mem safety.
#define MAX_PACKET_SIZE     (PKT_HEADER_SIZE + MAX_PAYLOAD_CAP)

/* Packet types (fits in 1 byte: uint8_t) */
typedef enum {
    PKT_DATA    = 1,    // sender to receiver
    PKT_ACK     = 2,    //receiver to sender
    PKT_FIN     = 3,    // finish the transfer
    PKT_FIN_ACK = 4     // ack transfer finish.
} PacketType;

// select ARQ protocols at runtime.
typedef enum {
    PROTO_SNW = 0,      //Stop and wait (GBN with W=1)
    PROTO_GBN = 1,      //GobackN
    PROTO_SR  = 2       //Selective Repeat                                 
} ArqProtocol;

/* =========================================================================
 * 2. WIRE HEADER FORMAT (8 BYTES, FIXED SIZE, NO PADDING)
 *
 * Byte layout on the UDP wire:
 *   Byte 0    : type        (uint8_t)
 *   Byte 1    : seq_num     (uint8_t, modulo 2^k where 3 <= k <= 8)
 *   Bytes 2-3 : payload_len (uint16_t, big-endian / network byte order)
 *   Bytes 4-7 : crc32       (uint32_t, big-endian / network byte order)
 * ========================================================================= */

typedef struct __attribute__((packed)) {
    uint8_t  type;
    uint8_t  seq_num;
    uint16_t payload_len;
    uint32_t crc32;
} PacketHeader;

//Compile-time check: guarantees header is strictly 8 bytes with zero padding , paddings would ruin the program.
_Static_assert(sizeof(PacketHeader) == PKT_HEADER_SIZE,
               "PacketHeader must be exactly 8 bytes");


 //3. CRC-32 & PACKET SERIALIZATION FUNCTIONS (implemented in src/crc32.c)---------------------------
 

// Computes standard IEEE 802.3 CRC-32 over `len` bytes of `data`. 
uint32_t compute_crc32(const uint8_t *data, size_t len);

/*
 * Builds a complete raw UDP datagram inside `out_buf`:
 *   1. Writes the 8-byte header (with crc32 temporarily set to 0)
 *   2. Copies `payload_len` bytes of `payload` right after the header
 *   3. Computes CRC-32 over header + payload and writes it into bytes 4..7
 *
 * Returns total packet byte length (8 + payload_len), or 0 on invalid size.
 */
size_t pkt_build(uint8_t *out_buf,
                 uint8_t type,
                 uint8_t seq_num,
                 const uint8_t *payload,
                 uint16_t payload_len); //Function to build the packet.

/*
 * Unpacks and validates a raw UDP datagram `raw_buf` of `raw_len` bytes:
 *   1. Checks that `raw_len` >= 8 and matches `8 + header.payload_len`
 *   2. Extracts `crc32`, zeroes bytes 4..7 in a scratch copy, and recomputes
 *      CRC-32 over header + payload
 *   3. Populates `out_hdr` (in host byte order) and points `*out_payload`
 *      to the payload inside `raw_buf`
 *
 * Returns true if the packet is valid and uncorrupted, false otherwise.
 */
bool pkt_parse_and_verify(const uint8_t *raw_buf, //Parse the packet and check if its true.
                          size_t raw_len,
                          PacketHeader *out_hdr,
                          const uint8_t **out_payload);

/* Helper to get human-readable name of packet type for logs */
const char *pkt_type_str(uint8_t type);

#endif /* PROTOCOL_H */
