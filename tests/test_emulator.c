#include <assert.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include "protocol.h"
#include "utils.h"

int main(void) {
    /* Create a temporary scenario file testing Reordering (pkt 1), Drop (pkt 3), and Corruption (pkt 4) */
    FILE *sc = fopen("/tmp/test_emu_scenario.cfg", "w");
    assert(sc != NULL);
    fprintf(sc,
            "seed = 99\n"
            "link_rate_bps = 1000000\n"
            "prop_delay_ms = 20.0\n"
            "rule forward 1 reorder\n"
            "rule forward 3 drop\n"
            "rule forward 4 corrupt\n");
    fclose(sc);

    /* Wait until emulator finishes starting and writes START to its log (WSL /mnt/c can take ~150ms) */
    unlink("/tmp/test_emulator.log");
    pid_t emu_pid = fork();
    assert(emu_pid >= 0);
    if (emu_pid == 0) {
        execl("./emulator", "./emulator",
              "--scenario", "/tmp/test_emu_scenario.cfg",
              "--sender-port", "16001",
              "--receiver-port", "16002",
              "--target-port", "16003",
              "--log", "/tmp/test_emulator.log",
              (char *)NULL);
        perror("execl failed");
        _exit(1);
    }

    for (int tries = 0; tries < 100; tries++) {
        FILE *lf = fopen("/tmp/test_emulator.log", "r");
        if (lf != NULL) {
            char line[256];
            bool started = (fgets(line, sizeof(line), lf) != NULL && strstr(line, "START") != NULL);
            fclose(lf);
            if (started) break;
        }
        poll(NULL, 0, 20);
    }

    int sender_fd   = udp_open_and_bind(16000);
    int receiver_fd = udp_open_and_bind(16003);
    assert(sender_fd >= 0 && receiver_fd >= 0);

    struct sockaddr_in emu_west_addr, emu_east_addr;
    udp_make_address("127.0.0.1", 16001, &emu_west_addr);
    udp_make_address("127.0.0.1", 16002, &emu_east_addr);

    /* Send 4 small DATA packets (seq = 1, 2, 3, 4) into Emulator's West port */
    uint64_t send_start_us = now_us();
    for (uint8_t seq = 1; seq <= 4; seq++) {
        uint8_t buf[MAX_PACKET_SIZE];
        const uint8_t payload[] = "testdata";
        size_t len = pkt_build(buf, PKT_DATA, seq, payload, 8);
        sendto(sender_fd, buf, len, 0, (struct sockaddr *)&emu_west_addr, sizeof(emu_west_addr));
    }

    /*
     * Expected arrivals at Receiver:
     *   - Pkt 1 was held for reorder, so Pkt 2 arrives FIRST, then Pkt 1 arrives SECOND!
     *   - Pkt 3 was dropped by rule -> NEVER arrives!
     *   - Pkt 4 arrives THIRD, WITH 1 flipped bit -> CRC-32 check MUST reject it!
     */
    struct pollfd rx_watch = { .fd = receiver_fd, .events = POLLIN };
    uint8_t rx_buf[MAX_PACKET_SIZE];
    PacketHeader hdr;

    /* Arrival #1: Should be seq = 2 after ~20ms propagation delay */
    assert(poll(&rx_watch, 1, 200) > 0);
    ssize_t n1 = recvfrom(receiver_fd, rx_buf, sizeof(rx_buf), 0, NULL, NULL);
    uint64_t first_delay_us = now_us() - send_start_us;
    assert(pkt_parse_and_verify(rx_buf, (size_t)n1, &hdr, NULL) == true);
    printf("[Test 1] First arrival seq=%u (expected 2 due to reorder!), delay=%llu us\n",
           hdr.seq_num, (unsigned long long)first_delay_us);
    assert(hdr.seq_num == 2);
    assert(first_delay_us >= 18000ULL); /* >= ~20ms propagation delay */

    /* Arrival #2: Should be held-back seq = 1 */
    assert(poll(&rx_watch, 1, 200) > 0);
    ssize_t n2 = recvfrom(receiver_fd, rx_buf, sizeof(rx_buf), 0, NULL, NULL);
    assert(pkt_parse_and_verify(rx_buf, (size_t)n2, &hdr, NULL) == true);
    printf("[Test 2] Second arrival seq=%u (expected 1 released after 2!)\n", hdr.seq_num);
    assert(hdr.seq_num == 1);

    /* Arrival #3: Pkt 3 was dropped, so next arrival is corrupted Pkt 4 (CRC must fail!) */
    assert(poll(&rx_watch, 1, 200) > 0);
    ssize_t n3 = recvfrom(receiver_fd, rx_buf, sizeof(rx_buf), 0, NULL, NULL);
    bool crc_ok = pkt_parse_and_verify(rx_buf, (size_t)n3, &hdr, NULL);
    printf("[Test 3] Third arrival (Pkt 4, Pkt 3 dropped) rejected by CRC? %s\n",
           !crc_ok ? "YES" : "NO");
    assert(crc_ok == false);

    /* Test Reverse Pipe: Receiver sends ACK(seq=2) into Emulator East port -> arrives at Sender! */
    uint8_t ack_buf[MAX_PACKET_SIZE];
    size_t ack_len = pkt_build(ack_buf, PKT_ACK, 2, NULL, 0);
    sendto(receiver_fd, ack_buf, ack_len, 0, (struct sockaddr *)&emu_east_addr, sizeof(emu_east_addr));

    struct pollfd tx_watch = { .fd = sender_fd, .events = POLLIN };
    assert(poll(&tx_watch, 1, 200) > 0);
    ssize_t ack_rx = recvfrom(sender_fd, rx_buf, sizeof(rx_buf), 0, NULL, NULL);
    assert(pkt_parse_and_verify(rx_buf, (size_t)ack_rx, &hdr, NULL) == true);
    assert(hdr.type == PKT_ACK && hdr.seq_num == 2);
    printf("[Test 4] Reverse ACK(seq=2) relayed East -> West back to Sender intact!\n");

    /* Stop Emulator cleanly */
    kill(emu_pid, SIGTERM);
    waitpid(emu_pid, NULL, 0);
    close(sender_fd);
    close(receiver_fd);

    printf("\nAll Step 3 (Two-Port Full-Duplex Impairment Emulator) tests PASSED!\n");
    return 0;
}
