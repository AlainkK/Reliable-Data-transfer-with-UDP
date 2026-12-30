/*
 
  
 
  TWO-STATE RECEIVER MACHINE:
    1. STATE_RECEIVING : Listens for PKT_DATA, validates IEEE 802.3 CRC-32,
                         handles in-order/out-of-order/duplicate packets per
                        ARQ mode, writes reconstructed bytes to output file,
                         and sends PKT_ACK back to the Emulator's East port.
   2. STATE_TIME_WAIT : Entered upon receiving PKT_FIN. Flushes output file,
                         replies with PKT_FIN_ACK, and lingers for time_wait_ms
                         in case PKT_FIN_ACK is lost and Sender resends PKT_FIN.
 
 */

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

#include "protocol.h"
#include "utils.h"

/*
  1. DATA STRUCTURES & STATIC BUFFERS
  */

typedef enum {
    STATE_RECEIVING = 0,
    STATE_TIME_WAIT = 1
} ReceiverState;

typedef struct {
    ArqProtocol protocol;           /* PROTO_SNW, PROTO_GBN, or PROTO_SR           */
    int         window_size;        /* Receive window W (1 for SnW/GBN, W for SR)  */
    int         seq_width_k;        /* Sequence-number bit width k (3 <= k <= 8)   */
    uint16_t    max_payload_size;   /* Max allowed payload bytes per DATA packet   */
    uint16_t    listen_port;        /* Receiver's UDP inbox port (default: 5003)   */
    uint16_t    emulator_port;      /* Emulator's East port (default: 5002)        */
    int         time_wait_ms;       /* Linger time after PKT_FIN (default: 500 ms) */
    char        output_path[256];   /* Reconstructed output file path              */
    char        log_path[256];      /* Receiver event log path                     */
} ReceiverConfig;

/* One slot inside Selective Repeat's out-of-order receive buffer (max 2^8 = 256) */
typedef struct {
    bool     is_occupied;
    uint16_t length;
    uint8_t  bytes[MAX_PAYLOAD_CAP];
} ReceiveWindowSlot;

/* Stored in static memory,used in around the program. (off the 8 MB call stack) */
static ReceiveWindowSlot g_sr_window[256];

static volatile sig_atomic_t g_keep_running = 1;

static void handle_stop_signal(int signal_number) { //stop the program
    (void)signal_number;
    g_keep_running = 0;
}

static const char *proto_to_str(ArqProtocol proto) {//parse helper
    switch (proto) {
        case PROTO_SNW: return "SNW";
        case PROTO_GBN: return "GBN";
        case PROTO_SR:  return "SR";
        default:        return "UNKNOWN";
    }
}

/* 
  2. ACK & CONTROL PACKET SENDER HELPER-----------------------------
  */

static void send_control_packet(int socket_fd,          //ack and fin ack sender
                                const struct sockaddr_in *dest_addr,
                                uint8_t pkt_type,
                                uint8_t seq_num,
                                Logger *logger) {
    uint8_t wire_buf[PKT_HEADER_SIZE];
    size_t pkt_len = pkt_build(wire_buf, pkt_type, seq_num, NULL, 0);

    sendto(socket_fd, wire_buf, pkt_len, 0,
           (const struct sockaddr *)dest_addr, sizeof(*dest_addr));

    if (pkt_type == PKT_ACK) {
        log_event(logger, "ACK_SEND", "seq=%u", seq_num);
    } else if (pkt_type == PKT_FIN_ACK) {
        log_event(logger, "FIN_ACK_SEND", "seq=%u", seq_num);
    }
}

/*
  3. ARQ PACKET HANDLERS: SnW / GO-BACK-N vs. SELECTIVE REPEAT-----------------
*/

/*
 * Handles an arriving valid PKT_DATA in Stop-and-Wait or Go-Back-N mode:
 *   - Only accepts `seq_num == expected_seq` (no out-of-order buffering).
 *   - Sends cumulative ACK for `last_acked_seq` if out-of-order/duplicate arrives.
 */
static void handle_data_gbn_or_snw(int socket_fd,
                                   const struct sockaddr_in *reply_addr,
                                   const PacketHeader *hdr,
                                   const uint8_t *payload,
                                   int seq_modulus,
                                   uint8_t *expected_seq,
                                   bool *has_acked_any,
                                   uint8_t *last_acked_seq,
                                   FILE *output_file,
                                   uint64_t *total_bytes_written,
                                   uint64_t *ooo_or_dup_count,
                                   Logger *logger) {
    if (hdr->seq_num == *expected_seq) {//check sequence 
        /* In-order arrival: write directly to disk and advance expected_seq */
        if (hdr->payload_len > 0) {
            fwrite(payload, 1, hdr->payload_len, output_file);
            *total_bytes_written += hdr->payload_len;
        }

        *last_acked_seq = hdr->seq_num;
        *has_acked_any  = true;
        *expected_seq   = (uint8_t)((*expected_seq + 1) % seq_modulus);//increment expected sequence

        log_event(logger, "DATA_DELIVERED", "seq=%u,len=%u,total_bytes=%llu",
                  hdr->seq_num, hdr->payload_len,
                  (unsigned long long)(*total_bytes_written));

        send_control_packet(socket_fd, reply_addr, PKT_ACK, *last_acked_seq, logger);
    } else {
        /* Out-of-order or old duplicate: discard payload, re-send cumulative ACK */
        (*ooo_or_dup_count)++;
        log_event(logger, "DATA_DISCARDED", "seq=%u,expected=%u,len=%u",
                  hdr->seq_num, *expected_seq, hdr->payload_len);

        if (*has_acked_any) {//if duplicate send ack again
            send_control_packet(socket_fd, reply_addr, PKT_ACK, *last_acked_seq, logger);
        }
    }
}

/*
 * Handles an arriving valid PKT_DATA in Selective Repeat mode:
 *   Uses modular distance from `recv_base` (modulo M = 2^k):
 *     distance = (seq_num - recv_base + M) % M
 *   1. If distance < W        -> Inside current receive window! Buffer & ACK(seq).
 *                                Then deliver all contiguous slots starting at recv_base.
 *   2. If distance >= M - W   -> Old duplicate from previous window! Re-send ACK(seq).
 *   3. Otherwise              -> Outside window; ignore.
 */
static void handle_data_selective_repeat(int socket_fd,
                                         const struct sockaddr_in *reply_addr,
                                         const PacketHeader *hdr,
                                         const uint8_t *payload,
                                         int seq_modulus,
                                         int window_size,
                                         uint8_t *recv_base,//recv base: oldest packet receiver is waiting for
                                         FILE *output_file,
                                         uint64_t *total_bytes_written,
                                         uint64_t *dup_count,
                                         Logger *logger) {
    int distance = ((int)hdr->seq_num - (int)(*recv_base) + seq_modulus) % seq_modulus; 
//how far is the incoming packet to the last seqnum?
    if (distance < window_size) {
        /* Always send individual ACK for a packet inside our receive window */
        send_control_packet(socket_fd, reply_addr, PKT_ACK, hdr->seq_num, logger);

        ReceiveWindowSlot *slot = &g_sr_window[hdr->seq_num];
        if (!slot->is_occupied) {
            if (hdr->payload_len > 0) {
                memcpy(slot->bytes, payload, hdr->payload_len);
            }
            slot->length      = hdr->payload_len;
            slot->is_occupied = true;

            if (distance > 0) {
                log_event(logger, "SR_BUFFERED", "seq=%u,recv_base=%u,len=%u",
                          hdr->seq_num, *recv_base, hdr->payload_len);
            }
        } else {
            (*dup_count)++;
            log_event(logger, "SR_DUP_IN_WIN", "seq=%u,recv_base=%u",
                      hdr->seq_num, *recv_base);
        }

        /* Deliver every consecutive buffered chunk starting from recv_base */
        //load chunks from buffer
        while (g_sr_window[*recv_base].is_occupied) {
            ReceiveWindowSlot *ready_slot = &g_sr_window[*recv_base];
            if (ready_slot->length > 0) {
                fwrite(ready_slot->bytes, 1, ready_slot->length, output_file);
                *total_bytes_written += ready_slot->length;
            }
            log_event(logger, "DATA_DELIVERED", "seq=%u,len=%u,total_bytes=%llu",
                      *recv_base, ready_slot->length,
                      (unsigned long long)(*total_bytes_written));

            ready_slot->is_occupied = false;
            *recv_base = (uint8_t)(((int)(*recv_base) + 1) % seq_modulus);
        }
    } else if (distance >= seq_modulus - window_size) { //Check if the ACK is from the old Window.
        /* Old duplicate from [recv_base - W .. recv_base - 1]: re-ACK without rewriting! */
        (*dup_count)++;
        log_event(logger, "SR_OLD_DUP", "seq=%u,recv_base=%u", hdr->seq_num, *recv_base);
        send_control_packet(socket_fd, reply_addr, PKT_ACK, hdr->seq_num, logger);  //send ack
    } else {
        /* Completely outside active and previous window */
        (*dup_count)++;
        log_event(logger, "SR_OUT_OF_WIN", "seq=%u,recv_base=%u", hdr->seq_num, *recv_base);
    }
}

/* 
 Command line interface and main loop
  */

static void config_init_defaults(ReceiverConfig *cfg) { //LOAD CONFIGURATION
    memset(cfg, 0, sizeof(*cfg));
    cfg->protocol         = PROTO_GBN;
    cfg->window_size      = 16;
    cfg->seq_width_k      = 7;
    cfg->max_payload_size = DEFAULT_MAX_PAYLOAD;
    cfg->listen_port      = 5003;
    cfg->emulator_port    = 5002;
    cfg->time_wait_ms     = 500;
    snprintf(cfg->output_path, sizeof(cfg->output_path), "output.bin");
    snprintf(cfg->log_path,    sizeof(cfg->log_path),    "logs/receiver.log");
}

static void print_usage(const char *prog) {//LOGS
    printf("Usage: %s [options]\n"
           "  --proto <snw|gbn|sr>    ARQ protocol (default: gbn)\n"
           "  -w, --window <W>        Window size W (default: 16; forced to 1 for snw)\n"
           "  -k <3..8>               Sequence-number bit width k (default: 7)\n"
           "  --max-payload <bytes>   Maximum payload size (default: 1024)\n"
           "  --port <port>           Receiver local UDP port (default: 5003)\n"
           "  --emu-port <port>       Emulator East port (default: 5002)\n"
           "  --out <file>            Output reconstructed file (default: output.bin)\n"
           "  --log <file>            Receiver log path (default: logs/receiver.log)\n"
           "  --time-wait <ms>        TIME_WAIT linger after FIN in ms (default: 500)\n",
           prog);
}

int main(int argc, char **argv) {
    ReceiverConfig cfg;
    config_init_defaults(&cfg);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--proto") == 0 && i + 1 < argc) {
            const char *p = argv[++i];
            if (strcmp(p, "snw") == 0)      cfg.protocol = PROTO_SNW;
            else if (strcmp(p, "gbn") == 0) cfg.protocol = PROTO_GBN;
            else if (strcmp(p, "sr") == 0)  cfg.protocol = PROTO_SR;
            else {
                fprintf(stderr, "Invalid protocol '%s' (use snw, gbn, or sr)\n", p);
                return 1;
            }
        } else if ((strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--window") == 0) && i + 1 < argc) {
            cfg.window_size = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-k") == 0 && i + 1 < argc) {
            cfg.seq_width_k = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--max-payload") == 0 && i + 1 < argc) {
            cfg.max_payload_size = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            cfg.listen_port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--emu-port") == 0 && i + 1 < argc) {
            cfg.emulator_port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            snprintf(cfg.output_path, sizeof(cfg.output_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
            snprintf(cfg.log_path, sizeof(cfg.log_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--time-wait") == 0 && i + 1 < argc) {
            cfg.time_wait_ms = atoi(argv[++i]);
        } else {
            fprintf(stderr, "Unknown or incomplete option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (cfg.seq_width_k < 3 || cfg.seq_width_k > 8) {
        fprintf(stderr, "Error: k must satisfy 3 <= k <= 8 (got %d)\n", cfg.seq_width_k);
        return 1;
    }
    if (cfg.protocol == PROTO_SNW) {
        cfg.window_size = 1;
    }
    int seq_modulus = 1 << cfg.seq_width_k; /* M = 2^k */
    if (cfg.window_size < 1 || cfg.window_size > seq_modulus) {
        fprintf(stderr, "Error: window size W must satisfy 1 <= W <= 2^k (%d)\n", seq_modulus);
        return 1;
    }

    signal(SIGINT, handle_stop_signal);
    signal(SIGTERM, handle_stop_signal);
    memset(g_sr_window, 0, sizeof(g_sr_window));

    Logger logger;
    if (!log_open(&logger, cfg.log_path, "RECEIVER")) {
        return 1;
    }

    FILE *output_file = fopen(cfg.output_path, "wb");
    if (output_file == NULL) {
        perror("Failed to open output file");
        log_close(&logger);
        return 1;
    }

    int socket_fd = udp_open_and_bind(cfg.listen_port);
    if (socket_fd < 0) {
        fclose(output_file);
        log_close(&logger);
        return 1;
    }

    struct sockaddr_in reply_addr; //socket opening and operations
    udp_make_address("127.0.0.1", cfg.emulator_port, &reply_addr);

    log_event(&logger, "START", "proto=%s,w=%d,k=%d,mod=%d,port=%u,emu_port=%u,out=%s",
              proto_to_str(cfg.protocol), cfg.window_size, cfg.seq_width_k,
              seq_modulus, cfg.listen_port, cfg.emulator_port, cfg.output_path);

    /* Protocol tracking variables */
    ReceiverState state            = STATE_RECEIVING;
    uint64_t      time_wait_end_us = 0;
    uint8_t       expected_seq     = 0;     /* Used by SnW / GBN */
    bool          has_acked_any    = false; /* Used by SnW / GBN */
    uint8_t       last_acked_seq   = 0;     /* Used by SnW / GBN */
    uint8_t       recv_base        = 0;     /* Used by SR        */

    /* Summary counters */
    uint64_t total_bytes_written = 0;
    uint64_t corrupt_drops       = 0;
    uint64_t dup_or_ooo_count    = 0;

    struct pollfd watcher = { .fd = socket_fd, .events = POLLIN };

    /* =====================================================================
     * MAIN RECEIVER EVENT LOOP
     * ===================================================================== */
    while (g_keep_running) {//function to keep the receiver up
        int wait_ms = 100;
        if (state == STATE_TIME_WAIT) {
            uint64_t current_us = now_us();
            if (current_us >= time_wait_end_us) {
                break; /* TIME_WAIT finished cleanly! Exit loop. */
            }
            wait_ms = (int)((time_wait_end_us - current_us) / 1000ULL) + 1;
        }

        int ready = poll(&watcher, 1, wait_ms);
        if (ready < 0) {
            if (errno == EINTR) continue;
            perror("poll() failed in receiver");
            break;
        }
        if (ready == 0) {
            continue; /* Timeout tick: loop checks TIME_WAIT or Ctrl+C */
        }

        /* Read incoming UDP datagram */
        uint8_t raw_buf[MAX_PACKET_SIZE];
        struct sockaddr_in from_addr;
        socklen_t from_len = sizeof(from_addr);
        ssize_t raw_len = recvfrom(socket_fd, raw_buf, sizeof(raw_buf), 0,
                                   (struct sockaddr *)&from_addr, &from_len);
        if (raw_len <= 0) continue;

        /* Reply back to the exact socket (Emulator East port) that delivered the packet */
        reply_addr = from_addr;

        /* Step 1: Validate IEEE 802.3 CRC-32 & header framing */
        PacketHeader hdr;
        const uint8_t *payload = NULL;
        if (!pkt_parse_and_verify(raw_buf, (size_t)raw_len, &hdr, &payload) ||
            hdr.payload_len > cfg.max_payload_size) {
            corrupt_drops++;
            log_event(&logger, "DROP_CRC", "raw_len=%zd", raw_len);
            continue;
        }

        /* Step 2: Handle PKT_FIN (End-of-transfer handshake) */
        if (hdr.type == PKT_FIN) {
            //close only when fin packet arrives, waits cfg.time_waits ms times 1000 , customizable through cfg or default settings!
            fflush(output_file);
            log_event(&logger, "FIN_RECV", "seq=%u,total_bytes=%llu",
                      hdr.seq_num, (unsigned long long)total_bytes_written);
            send_control_packet(socket_fd, &reply_addr, PKT_FIN_ACK, hdr.seq_num, &logger);

            if (state == STATE_RECEIVING) {
                state = STATE_TIME_WAIT;
                time_wait_end_us = now_us() + ((uint64_t)cfg.time_wait_ms * 1000ULL);
            }
            continue;
        }

        /* Ignore stray non-DATA packets or late DATA during TIME_WAIT */
        if (hdr.type != PKT_DATA) continue;

        if (state == STATE_TIME_WAIT) {
            /* If an old duplicate DATA arrives during TIME_WAIT, still ACK it harmlessly */
            send_control_packet(socket_fd, &reply_addr, PKT_ACK, hdr.seq_num, &logger);
            continue;
        }

        /* Step 3: Dispatch PKT_DATA to the active ARQ protocol handler, set through config or default above.*/
        if (cfg.protocol == PROTO_SR) {
            handle_data_selective_repeat(socket_fd, &reply_addr, &hdr, payload,
                                         seq_modulus, cfg.window_size, &recv_base,
                                         output_file, &total_bytes_written,
                                         &dup_or_ooo_count, &logger);
        } else {
            handle_data_gbn_or_snw(socket_fd, &reply_addr, &hdr, payload,
                                   seq_modulus, &expected_seq, &has_acked_any,
                                   &last_acked_seq, output_file,
                                   &total_bytes_written, &dup_or_ooo_count, &logger);
        }
    }

    fflush(output_file);
    fclose(output_file);
    close(socket_fd);

    log_event(&logger, "COMPLETE", "bytes_written=%llu,corrupt_drops=%llu,dup_or_ooo=%llu",
              (unsigned long long)total_bytes_written,
              (unsigned long long)corrupt_drops,
              (unsigned long long)dup_or_ooo_count);
    log_close(&logger);
    return 0;
}
