#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "protocol.h"

int main(void) {
    /* 1. Official IEEE 802.3 standard test vector: "123456789" -> 0xCBF43926 */
    const uint8_t test_str[] = "123456789";
    uint32_t ieee_crc = compute_crc32(test_str, 9);
    printf("[Test 1] IEEE 802.3 CRC-32(\"123456789\") = 0x%08X (expected 0xCBF43926)\n", ieee_crc);
    assert(ieee_crc == 0xCBF43926u);

    /* 2. Build a DATA packet and verify intact parsing */
    uint8_t wire_buf[MAX_PACKET_SIZE];
    const uint8_t msg[] = "Hello BLG 337E Reliable UDP!";
    size_t pkt_len = pkt_build(wire_buf, PKT_DATA, 42, msg, (uint16_t)strlen((const char *)msg));
    assert(pkt_len == PKT_HEADER_SIZE + strlen((const char *)msg));

    PacketHeader parsed_hdr;
    const uint8_t *parsed_payload = NULL;
    bool ok = pkt_parse_and_verify(wire_buf, pkt_len, &parsed_hdr, &parsed_payload);
    printf("[Test 2] Intact DATA packet valid? %s (type=%s, seq=%u, len=%u, crc=0x%08X)\n",
           ok ? "YES" : "NO",
           pkt_type_str(parsed_hdr.type),
           parsed_hdr.seq_num,
           parsed_hdr.payload_len,
           parsed_hdr.crc32);
    assert(ok == true);
    assert(parsed_hdr.type == PKT_DATA);
    assert(parsed_hdr.seq_num == 42);
    assert(memcmp(parsed_payload, msg, parsed_hdr.payload_len) == 0);

    /* 3. Flip 1 single bit in payload (simulating Emulator corruption) */
    wire_buf[12] ^= (1u << 3);
    ok = pkt_parse_and_verify(wire_buf, pkt_len, &parsed_hdr, &parsed_payload);
    printf("[Test 3] Payload 1-bit flip rejected? %s\n", !ok ? "YES" : "NO");
    assert(ok == false);

    /* Restore payload bit, now flip 1 single bit in header (seq_num) */
    wire_buf[12] ^= (1u << 3);
    wire_buf[1]  ^= (1u << 0);
    ok = pkt_parse_and_verify(wire_buf, pkt_len, &parsed_hdr, &parsed_payload);
    printf("[Test 4] Header 1-bit flip rejected?  %s\n", !ok ? "YES" : "NO");
    assert(ok == false);

    printf("\nAll Piece 1 (Wire Protocol + IEEE 802.3 CRC-32) tests PASSED!\n");
    return 0;
}
