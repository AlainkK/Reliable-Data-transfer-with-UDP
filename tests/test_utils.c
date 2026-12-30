#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

#include "protocol.h"
#include "utils.h"

int main(void) {
    /* 1. Test microsecond stopwatch + poll() timer pause */
    uint64_t start_us = now_us();
    poll(NULL, 0, 10); /* Pause 10 milliseconds using poll */
    uint64_t elapsed_us = now_us() - start_us;
    printf("[Test 1] Stopwatch elapsed after 10ms poll: %llu us\n",
           (unsigned long long)elapsed_us);
    assert(elapsed_us >= 8000ULL);

    /* 2. Open two UDP mailboxes on 127.0.0.1 and send 1 real packet across! */
    int sender_fd   = udp_open_and_bind(0);     /* OS picks any free port */
    int receiver_fd = udp_open_and_bind(15555); /* Claim port 15555       */
    assert(sender_fd >= 0 && receiver_fd >= 0);

    struct sockaddr_in receiver_addr;
    assert(udp_make_address("127.0.0.1", 15555, &receiver_addr));

    /* Build a binary DATA packet with CRC-32 */
    uint8_t send_buffer[MAX_PACKET_SIZE];
    const uint8_t message[] = "First real POSIX UDP packet!";
    size_t packet_size = pkt_build(send_buffer, PKT_DATA, 7,
                                   message, (uint16_t)strlen((const char *)message));

    /* Send packet from sender_fd -> receiver_addr */
    ssize_t sent_bytes = sendto(sender_fd, send_buffer, packet_size, 0,
                                (struct sockaddr *)&receiver_addr, sizeof(receiver_addr));
    assert((size_t)sent_bytes == packet_size);

    /* Watch receiver_fd using poll() up to 100 ms */
    struct pollfd watcher;
    watcher.fd     = receiver_fd;
    watcher.events = POLLIN;
    int poll_result = poll(&watcher, 1, 100);
    assert(poll_result > 0);

    /* Pull packet from OS inbox with recvfrom() and verify CRC-32 */
    uint8_t recv_buffer[MAX_PACKET_SIZE];
    ssize_t recv_bytes = recvfrom(receiver_fd, recv_buffer, sizeof(recv_buffer), 0, NULL, NULL);
    assert(recv_bytes == sent_bytes);

    PacketHeader parsed_hdr;
    const uint8_t *parsed_payload = NULL;
    assert(pkt_parse_and_verify(recv_buffer, (size_t)recv_bytes, &parsed_hdr, &parsed_payload));
    printf("[Test 2] UDP loopback received intact! seq=%u, payload=\"%.*s\"\n",
           parsed_hdr.seq_num, parsed_hdr.payload_len, (const char *)parsed_payload);

    /* 3. Test Logger */
    Logger logger;
    assert(log_open(&logger, "/tmp/test_comcom.log", "TEST"));
    log_event(&logger, "PKT_OK", "seq=%u,bytes=%zd", parsed_hdr.seq_num, recv_bytes);
    log_close(&logger);
    printf("[Test 3] Microsecond logger wrote to /tmp/test_comcom.log cleanly!\n");

    close(sender_fd);
    close(receiver_fd);
    printf("\nAll Step 2 (POSIX Stopwatch + UDP Sockets + Logger) tests PASSED!\n");
    return 0;
}
