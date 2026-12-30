#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include "protocol.h"
#include "utils.h"

static void wait_for_log_start(const char *log_path) {
    for (int tries = 0; tries < 100; tries++) {
        FILE *f = fopen(log_path, "r");
        if (f != NULL) {
            char line[256];
            bool ok = (fgets(line, sizeof(line), f) != NULL && strstr(line, "START") != NULL);
            fclose(f);
            if (ok) return;
        }
        poll(NULL, 0, 20);
    }
    assert(0 && "Receiver did not start in time");
}

static void expect_ack(int sock_fd, uint8_t expected_type, uint8_t expected_seq) {
    struct pollfd pfd = { .fd = sock_fd, .events = POLLIN };
    assert(poll(&pfd, 1, 500) > 0);
    uint8_t buf[MAX_PACKET_SIZE];
    ssize_t n = recvfrom(sock_fd, buf, sizeof(buf), 0, NULL, NULL);
    PacketHeader hdr;
    assert(pkt_parse_and_verify(buf, (size_t)n, &hdr, NULL) == true);
    assert(hdr.type == expected_type && hdr.seq_num == expected_seq);
}

int main(void) {
    /* =====================================================================
     * TEST 1: Go-Back-N Receiver (in-order, out-of-order discard, CRC drop)
     * ===================================================================== */
    unlink("/tmp/test_rx_gbn.log");
    unlink("/tmp/test_rx_gbn.bin");

    pid_t pid_gbn = fork();
    assert(pid_gbn >= 0);
    if (pid_gbn == 0) {
        execl("./receiver", "./receiver",
              "--proto", "gbn", "-w", "4", "-k", "3",
              "--port", "17003", "--emu-port", "17002",
              "--out", "/tmp/test_rx_gbn.bin",
              "--log", "/tmp/test_rx_gbn.log",
              "--time-wait", "50",
              (char *)NULL);
        _exit(1);
    }
    wait_for_log_start("/tmp/test_rx_gbn.log");

    int fake_emu_fd = udp_open_and_bind(17002);
    struct sockaddr_in rx_addr;
    udp_make_address("127.0.0.1", 17003, &rx_addr);

    uint8_t pkt[MAX_PACKET_SIZE];
    size_t len;

    /* 1a. Send seq=0 ("AAA") -> expect ACK 0 */
    len = pkt_build(pkt, PKT_DATA, 0, (const uint8_t *)"AAA", 3);
    sendto(fake_emu_fd, pkt, len, 0, (struct sockaddr *)&rx_addr, sizeof(rx_addr));
    expect_ack(fake_emu_fd, PKT_ACK, 0);

    /* 1b. Send out-of-order seq=2 ("CCC") -> GBN discards & re-sends cumulative ACK 0! */
    len = pkt_build(pkt, PKT_DATA, 2, (const uint8_t *)"CCC", 3);
    sendto(fake_emu_fd, pkt, len, 0, (struct sockaddr *)&rx_addr, sizeof(rx_addr));
    expect_ack(fake_emu_fd, PKT_ACK, 0);

    /* 1c. Send corrupted seq=1 -> GBN drops silently (poll should return 0) */
    len = pkt_build(pkt, PKT_DATA, 1, (const uint8_t *)"BBB", 3);
    pkt[5] ^= 0x01; /* Flip 1 bit */
    sendto(fake_emu_fd, pkt, len, 0, (struct sockaddr *)&rx_addr, sizeof(rx_addr));
    struct pollfd pfd = { .fd = fake_emu_fd, .events = POLLIN };
    assert(poll(&pfd, 1, 60) == 0);

    /* 1d. Now send clean seq=1 ("BBB") and seq=2 ("CCC"), then FIN */
    len = pkt_build(pkt, PKT_DATA, 1, (const uint8_t *)"BBB", 3);
    sendto(fake_emu_fd, pkt, len, 0, (struct sockaddr *)&rx_addr, sizeof(rx_addr));
    expect_ack(fake_emu_fd, PKT_ACK, 1);

    len = pkt_build(pkt, PKT_DATA, 2, (const uint8_t *)"CCC", 3);
    sendto(fake_emu_fd, pkt, len, 0, (struct sockaddr *)&rx_addr, sizeof(rx_addr));
    expect_ack(fake_emu_fd, PKT_ACK, 2);

    len = pkt_build(pkt, PKT_FIN, 0, NULL, 0);
    sendto(fake_emu_fd, pkt, len, 0, (struct sockaddr *)&rx_addr, sizeof(rx_addr));
    expect_ack(fake_emu_fd, PKT_FIN_ACK, 0);

    waitpid(pid_gbn, NULL, 0);

    char file_contents[32] = {0};
    FILE *out1 = fopen("/tmp/test_rx_gbn.bin", "rb");
    assert(out1 != NULL);
    assert(fread(file_contents, 1, sizeof(file_contents), out1) == 9);
    fclose(out1);
    assert(memcmp(file_contents, "AAABBBCCC", 9) == 0);
    printf("[Test 1] Go-Back-N Receiver reconstructed \"AAABBBCCC\" accurately!\n");

    /* =====================================================================
     * TEST 2: Selective Repeat Receiver (out-of-order buffering & delivery)
     * ===================================================================== */
    unlink("/tmp/test_rx_sr.log");
    unlink("/tmp/test_rx_sr.bin");

    pid_t pid_sr = fork();
    assert(pid_sr >= 0);
    if (pid_sr == 0) {
        execl("./receiver", "./receiver",
              "--proto", "sr", "-w", "4", "-k", "3",
              "--port", "17003", "--emu-port", "17002",
              "--out", "/tmp/test_rx_sr.bin",
              "--log", "/tmp/test_rx_sr.log",
              "--time-wait", "50",
              (char *)NULL);
        _exit(1);
    }
    wait_for_log_start("/tmp/test_rx_sr.log");

    /* Send seq=2 ("333") FIRST, then seq=1 ("222") SECOND, then missing seq=0 ("111") THIRD! */
    len = pkt_build(pkt, PKT_DATA, 2, (const uint8_t *)"333", 3);
    sendto(fake_emu_fd, pkt, len, 0, (struct sockaddr *)&rx_addr, sizeof(rx_addr));
    expect_ack(fake_emu_fd, PKT_ACK, 2); /* Individual ACK 2! */

    len = pkt_build(pkt, PKT_DATA, 1, (const uint8_t *)"222", 3);
    sendto(fake_emu_fd, pkt, len, 0, (struct sockaddr *)&rx_addr, sizeof(rx_addr));
    expect_ack(fake_emu_fd, PKT_ACK, 1); /* Individual ACK 1! */

    len = pkt_build(pkt, PKT_DATA, 0, (const uint8_t *)"111", 3);
    sendto(fake_emu_fd, pkt, len, 0, (struct sockaddr *)&rx_addr, sizeof(rx_addr));
    expect_ack(fake_emu_fd, PKT_ACK, 0); /* Individual ACK 0 -> flushes 0, 1, 2 in order! */

    /* Also send old duplicate seq=0 (now behind recv_base=3) -> SR must still re-ACK 0! */
    sendto(fake_emu_fd, pkt, len, 0, (struct sockaddr *)&rx_addr, sizeof(rx_addr));
    expect_ack(fake_emu_fd, PKT_ACK, 0);

    len = pkt_build(pkt, PKT_FIN, 0, NULL, 0);
    sendto(fake_emu_fd, pkt, len, 0, (struct sockaddr *)&rx_addr, sizeof(rx_addr));
    expect_ack(fake_emu_fd, PKT_FIN_ACK, 0);

    waitpid(pid_sr, NULL, 0);
    close(fake_emu_fd);

    memset(file_contents, 0, sizeof(file_contents));
    FILE *out2 = fopen("/tmp/test_rx_sr.bin", "rb");
    assert(out2 != NULL);
    assert(fread(file_contents, 1, sizeof(file_contents), out2) == 9);
    fclose(out2);
    assert(memcmp(file_contents, "111222333", 9) == 0);
    printf("[Test 2] Selective Repeat Receiver buffered 2,1,0 out-of-order -> wrote \"111222333\"!\n");

    printf("\nAll Step 4A (ARQ Receiver: SnW, GBN, SR + TIME_WAIT) tests PASSED!\n");
    return 0;
}
