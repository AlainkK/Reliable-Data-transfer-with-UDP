/*
 Used a router kind of model in the emulator with 2 full duplex ports for sender and receiver,each serving operations
 for the other.There is:
    -Forward pipe: for sender to receiver
    -Reverse pipe: for receiver to sender
 each pipe (direction) has its own intependent queue and link serialization,clock , propagation delay
 jitter etc.
 Emulator acts like a network router placed between them. Adding way more reality to our environment.

 */

#include <ctype.h>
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


// * 1. CONSTANTS & DATA STRUCTURES


#define MAX_PIPE_BUFFER_SLOTS 512   // Internal ring-buffer slots for packets in flight 
#define DEFAULT_QUEUE_CAP     128   // Baseline max packets waiting at link gate        
#define MAX_SCENARIO_RULES    128   // Max deterministic per-packet rules               

typedef enum {
    DIR_FORWARD = 0,    /* Sender -> Receiver (Data direction) */
    DIR_REVERSE = 1     /* Receiver -> Sender (ACK direction)  */
} PipeDirection;

typedef enum {//the actions taken on the packet
    RULE_NONE    = 0,
    RULE_DROP    = 1,
    RULE_CORRUPT = 2,
    RULE_DUP     = 3,
    RULE_REORDER = 4,
    RULE_DELAY   = 5
} RuleAction;

/* Deterministic rules to get the desired result for the desired problem */
typedef struct {
    PipeDirection direction;      /* DIR_FORWARD or DIR_REVERSE                  */
    uint32_t      start_pkt_no;   /* 1-based arrival number start (inclusive)    */
    uint32_t      end_pkt_no;     /* 1-based arrival number end (inclusive)      */
    RuleAction    action;         /* Action to apply                             */
    double        extra_delay_ms; /* Extra delay if action == RULE_DELAY         */
} PacketRule;

/* All configurable scenario parameters settable via cfg file (recommended) or on command line */
typedef struct {
    uint16_t sender_side_port;      /* Emulator West port facing Sender (e.g. 5001)   */
    uint16_t receiver_side_port;    /* Emulator East port facing Receiver (e.g. 5002) */
    uint16_t receiver_listen_port;  /* Receiver's own inbox port (e.g. 5003)          */

    unsigned int random_seed;       /* Seed for deterministic PRNG reproduction       */
    char log_file_path[256];        /* Output path for emulator event log             */

    double forward_rate_bps;        /* Link rate Sender->Receiver in bits/sec         */
    double reverse_rate_bps;        /* Link rate Receiver->Sender in bits/sec         */
    double forward_prop_ms;         /* Propagation delay Sender->Receiver in ms       */
    double reverse_prop_ms;         /* Propagation delay Receiver->Sender in ms       */
    double jitter_ms;               /* Uniform jitter range [-jitter_ms, +jitter_ms]  */
    int    queue_capacity;          /* Max FIFO packets waiting at link entrance      */

    double data_loss_prob;          /* Probability [0..1] of dropping forward packet  */
    double ack_loss_prob;           /* Probability [0..1] of dropping reverse packet  */
    double corrupt_prob;            /* Probability [0..1] of flipping 1 random bit    */
    double dup_prob;                /* Probability [0..1] of duplicating packet       */
    double reorder_prob;            /* Probability [0..1] of holding packet back by 1 */

    PacketRule rules[MAX_SCENARIO_RULES];
    int        rule_count;
} EmulatorConfig;

/* One packet stamped with its scheduled timestamps inside a Pipe queue */
typedef struct {
    uint8_t  bytes[MAX_PACKET_SIZE]; /* Raw UDP datagram bytes                        */
    size_t   length;                 /* Number of bytes in datagram                   */
    uint32_t arrival_no;             /* 1-based counter of packets entering this pipe */
    uint64_t finish_push_us;         /* Stopwatch time when last bit enters the wire  */
    uint64_t deliver_at_us;          /* Sticky-note time to call sendto()             */
} QueuedPacket;

/* State of one unidirectional pipe (Forward or Reverse) */
typedef struct {
    const char  *name;               /* "FORWARD" or "REVERSE" for readable logs      */
    PipeDirection direction;
    uint64_t     rng_state;          /* Seperate PRNG state for each direction to get same result.*/

    /* Circular FIFO array of packets currently queued or propagating on the wire */
    QueuedPacket slots[MAX_PIPE_BUFFER_SLOTS];
    int          head_index;         // Index of front (oldest) packet  
    int          tail_index;         // Index where next packet will be inserted      
    int          slot_count;         /* Total packets currently stored in `slots`     */

    /* Link timing state */
    uint64_t link_free_at_us;        /* Stopwatch time when wire entrance becomes free*/
    uint64_t last_deliver_at_us;     /* Ensures jitter never swaps normal FIFO order  */
    uint32_t total_arrivals;         /* Counts every packet entering this direction   */

    /* Reordering station, 1-packet hold shelf */
    bool     has_held_packet;
    uint8_t  held_bytes[MAX_PACKET_SIZE];
    size_t   held_length;
    uint32_t held_arrival_no;
    double   held_extra_delay_ms;
} LinkPipe;

/* Placed in static memory, the pipes gonna be used in most of the functions.
 (not on the 8 MB C call stack!) */
static LinkPipe g_forward_pipe;
static LinkPipe g_reverse_pipe;

static volatile sig_atomic_t g_keep_running = 1;

static void handle_stop_signal(int signal_number) {
    (void)signal_number;
    g_keep_running = 0;
}

/* 
 * 2. INDEPENDENT PER-DIRECTION PRNG (SplitMix64)---------------------
 
 Giving Forward and Reverse pipes separate `rng_state` variables guarantees
 100% deterministic reproduction for a given `seed` even if OS scheduling
 slightly shifts how DATA and ACK arrivals interleave in wall-clock time.
 */

static uint64_t pipe_next_u64(LinkPipe *pipe) {
    uint64_t z = (pipe->rng_state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

/* Returns a uniform random double in [0.0, 1.0) using 53 random mantissa bits */
static double pipe_random_unit(LinkPipe *pipe) {
    return (double)(pipe_next_u64(pipe) >> 11) * (1.0 / 9007199254740992.0);
}

/* Returns true with probability `probability` */
static bool roll_probability(LinkPipe *pipe, double probability) {
    if (probability <= 0.0) return false;
    if (probability >= 1.0) return true;
    return pipe_random_unit(pipe) < probability;
}

/* Returns uniform random jitter in [-jitter_ms, +jitter_ms] converted to microseconds */
static int64_t roll_jitter_us(LinkPipe *pipe, double jitter_ms) {
    if (jitter_ms <= 0.0) return 0;
    double offset_ms = ((pipe_random_unit(pipe) * 2.0) - 1.0) * jitter_ms;
    return (int64_t)(offset_ms * 1000.0);
}

/* Flips 1 uniformly chosen random bit across the entire packet (header or payload) */
static void flip_one_random_bit(LinkPipe *pipe, uint8_t *packet_bytes, size_t packet_len,
                                size_t *out_byte_idx, int *out_bit_idx) {
    size_t total_bits = packet_len * 8;
    size_t chosen_bit = (size_t)(pipe_random_unit(pipe) * (double)total_bits);
    if (chosen_bit >= total_bits) {
        chosen_bit = total_bits - 1;
    }

    size_t byte_index = chosen_bit / 8;
    int    bit_index  = (int)(chosen_bit % 8);
    packet_bytes[byte_index] ^= (uint8_t)(1u << bit_index);

    if (out_byte_idx) *out_byte_idx = byte_index;
    if (out_bit_idx)  *out_bit_idx  = bit_index;
}

/*
 * 3. SCENARIO FILE & COMMAND-LINE CONFIGURATION PARSER, made with AI help.
  */

static void config_init_baseline(EmulatorConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->sender_side_port     = 5001;
    cfg->receiver_side_port   = 5002;
    cfg->receiver_listen_port = 5003;
    cfg->random_seed          = 12345;
    snprintf(cfg->log_file_path, sizeof(cfg->log_file_path), "logs/emulator.log");

    /* Section 3.1 Baseline Configuration */
    cfg->forward_rate_bps = 1000000.0; /* 1 Mbit/s */
    cfg->reverse_rate_bps = 1000000.0; /* 1 Mbit/s */
    cfg->forward_prop_ms  = 20.0;      /* 20 ms    */
    cfg->reverse_prop_ms  = 20.0;      /* 20 ms    */
    cfg->jitter_ms        = 0.0;
    cfg->queue_capacity   = DEFAULT_QUEUE_CAP; /* 128 packets */

    cfg->data_loss_prob   = 0.0;
    cfg->ack_loss_prob    = 0.0;
    cfg->corrupt_prob     = 0.0;
    cfg->dup_prob         = 0.0;
    cfg->reorder_prob     = 0.0;
}

static char *trim_whitespace(char *text) {
    while (*text && isspace((unsigned char)*text)) text++;
    if (*text == '\0') return text;
    char *end = text + strlen(text) - 1;
    while (end > text && isspace((unsigned char)*end)) {
        *end = '\0';
        end--;
    }
    return text;
}

/*
 * Parses a deterministic rule line:
 *   rule forward 12 drop
 *   rule reverse 1-5 drop
 *   rule reverse 30 delay 200
 */
static bool parse_rule_line(EmulatorConfig *cfg, const char *line) {
    if (cfg->rule_count >= MAX_SCENARIO_RULES) return false;

    char dir_str[32] = {0};
    char range_str[32] = {0};
    char action_str[32] = {0};
    double extra_ms = 0.0;

    int matched = sscanf(line, "rule %31s %31s %31s %lf",
                         dir_str, range_str, action_str, &extra_ms);
    if (matched < 3) return false;

    PacketRule *rule = &cfg->rules[cfg->rule_count];
    if (strcmp(dir_str, "forward") == 0 || strcmp(dir_str, "data") == 0) {
        rule->direction = DIR_FORWARD;
    } else if (strcmp(dir_str, "reverse") == 0 || strcmp(dir_str, "ack") == 0) {
        rule->direction = DIR_REVERSE;
    } else {
        return false;
    }

    unsigned int start_no = 0, end_no = 0;
    if (sscanf(range_str, "%u-%u", &start_no, &end_no) == 2) {
        rule->start_pkt_no = start_no;
        rule->end_pkt_no   = end_no;
    } else if (sscanf(range_str, "%u", &start_no) == 1) {
        rule->start_pkt_no = start_no;
        rule->end_pkt_no   = start_no;
    } else {
        return false;
    }

    if (strcmp(action_str, "drop") == 0)         rule->action = RULE_DROP;
    else if (strcmp(action_str, "corrupt") == 0) rule->action = RULE_CORRUPT;
    else if (strcmp(action_str, "dup") == 0)     rule->action = RULE_DUP;
    else if (strcmp(action_str, "reorder") == 0) rule->action = RULE_REORDER;
    else if (strcmp(action_str, "delay") == 0)   rule->action = RULE_DELAY;
    else return false;

    rule->extra_delay_ms = extra_ms;
    cfg->rule_count++;
    return true;
}

static bool load_scenario_file(EmulatorConfig *cfg, const char *file_path) {
    FILE *fp = fopen(file_path, "r");
    if (fp == NULL) {
        perror("Failed to open scenario file");
        return false;
    }

    char raw_line[512];
    while (fgets(raw_line, sizeof(raw_line), fp) != NULL) {
        char *comment = strchr(raw_line, '#');
        if (comment) *comment = '\0';

        char *line = trim_whitespace(raw_line);
        if (*line == '\0') continue;

        if (strncmp(line, "rule ", 5) == 0) {
            if (!parse_rule_line(cfg, line)) {
                fprintf(stderr, "Invalid rule in scenario file: %s\n", line);
                fclose(fp);
                return false;
            }
            continue;
        }

        char *equals = strchr(line, '=');
        if (!equals) continue;
        *equals = '\0';
        char *key   = trim_whitespace(line);
        char *value = trim_whitespace(equals + 1);

        if (strcmp(key, "link_rate_bps") == 0) {
            cfg->forward_rate_bps = cfg->reverse_rate_bps = atof(value);
        } else if (strcmp(key, "forward_rate_bps") == 0) {
            cfg->forward_rate_bps = atof(value);
        } else if (strcmp(key, "reverse_rate_bps") == 0) {
            cfg->reverse_rate_bps = atof(value);
        } else if (strcmp(key, "prop_delay_ms") == 0) {
            cfg->forward_prop_ms = cfg->reverse_prop_ms = atof(value);
        } else if (strcmp(key, "forward_prop_ms") == 0) {
            cfg->forward_prop_ms = atof(value);
        } else if (strcmp(key, "reverse_prop_ms") == 0) {
            cfg->reverse_prop_ms = atof(value);
        } else if (strcmp(key, "jitter_ms") == 0) {
            cfg->jitter_ms = atof(value);
        } else if (strcmp(key, "queue_capacity") == 0) {
            cfg->queue_capacity = atoi(value);
        } else if (strcmp(key, "data_loss_prob") == 0) {
            cfg->data_loss_prob = atof(value);
        } else if (strcmp(key, "ack_loss_prob") == 0) {
            cfg->ack_loss_prob = atof(value);
        } else if (strcmp(key, "corrupt_prob") == 0) {
            cfg->corrupt_prob = atof(value);
        } else if (strcmp(key, "dup_prob") == 0) {
            cfg->dup_prob = atof(value);
        } else if (strcmp(key, "reorder_prob") == 0) {
            cfg->reorder_prob = atof(value);
        } else if (strcmp(key, "seed") == 0) {
            cfg->random_seed = (unsigned int)strtoul(value, NULL, 10);
        }
    }

    fclose(fp);
    return true;
}

/*
 * 4. packet pipeline,stations and queue timestamping
  */

static void pipe_init(LinkPipe *pipe,
                      const char *name,
                      PipeDirection direction,
                      unsigned int base_seed) {
    memset(pipe, 0, sizeof(*pipe));
    pipe->name      = name;
    pipe->direction = direction;

    /* Distinct domain-separated initial state for Forward vs Reverse PRNG */
    uint64_t domain_salt = (direction == DIR_FORWARD)
                           ? 0x243F6A8885A308D3ULL
                           : 0x13198A2E03707344ULL;
    pipe->rng_state = ((uint64_t)base_seed * 0x9E3779B97F4A7C15ULL) ^ domain_salt;
    (void)pipe_next_u64(pipe); /* Warm up initial state */
}

/* Counts how many packets in `pipe` are STILL waiting/transmitting at the link gate */
static int count_packets_waiting_at_link(const LinkPipe *pipe, uint64_t current_us) {
    int waiting_count = 0;
    for (int i = 0; i < pipe->slot_count; i++) {
        int idx = (pipe->head_index + i) % MAX_PIPE_BUFFER_SLOTS;
        if (pipe->slots[idx].finish_push_us > current_us) {
            waiting_count++;
        }
    }
    return waiting_count;
}

/* Looks up if a deterministic scenario rule matches this direction & arrival number */
static const PacketRule *find_matching_rule(const EmulatorConfig *cfg,
                                            PipeDirection direction,
                                            uint32_t arrival_no) {
    for (int i = 0; i < cfg->rule_count; i++) {
        const PacketRule *rule = &cfg->rules[i];
        if (rule->direction == direction &&
            arrival_no >= rule->start_pkt_no &&
            arrival_no <= rule->end_pkt_no) {
            return rule;
        }
    }
    return NULL;
}

/*
 * Stamps `deliver_at_us` onto one packet and appends it to the FIFO queue.
 */
static void stamp_and_enqueue_packet(LinkPipe *pipe,
                                     const EmulatorConfig *cfg,
                                     Logger *logger,
                                     const uint8_t *packet_bytes,
                                     size_t packet_len,
                                     uint32_t arrival_no,
                                     double extra_rule_delay_ms,
                                     bool is_duplicate_copy) {
    uint64_t current_us = now_us();

    int waiting_at_link = count_packets_waiting_at_link(pipe, current_us);
    if (waiting_at_link >= cfg->queue_capacity || pipe->slot_count >= MAX_PIPE_BUFFER_SLOTS) {
        log_event(logger, "DROP_QUEUE", "dir=%s,pkt_no=%u,len=%zu,waiting=%d",
                  pipe->name, arrival_no, packet_len, waiting_at_link);
        return;
    }

    double rate_bps = (pipe->direction == DIR_FORWARD) ? cfg->forward_rate_bps : cfg->reverse_rate_bps;
    double prop_ms  = (pipe->direction == DIR_FORWARD) ? cfg->forward_prop_ms  : cfg->reverse_prop_ms;

    uint64_t push_duration_us = 0;
    if (rate_bps > 0.0) {
        push_duration_us = (uint64_t)(((double)(packet_len * 8) * 1000000.0) / rate_bps);
    }

    uint64_t start_push_us  = (current_us > pipe->link_free_at_us) ? current_us : pipe->link_free_at_us;
    uint64_t finish_push_us = start_push_us + push_duration_us;
    pipe->link_free_at_us   = finish_push_us;

    int64_t prop_us   = (int64_t)(prop_ms * 1000.0);
    int64_t extra_us  = (int64_t)(extra_rule_delay_ms * 1000.0);
    int64_t jitter_us = is_duplicate_copy ? 0 : roll_jitter_us(pipe, cfg->jitter_ms);

    int64_t total_travel_us = prop_us + extra_us + jitter_us;
    if (total_travel_us < 0) {
        total_travel_us = 0;
    }

    uint64_t deliver_at_us = finish_push_us + (uint64_t)total_travel_us;

    /* RULE SO THE JITTER DOESNT CHANGE THE ORDER OF THE PACKETS */
    if (deliver_at_us < pipe->last_deliver_at_us) {
        deliver_at_us = pipe->last_deliver_at_us;
    }
    pipe->last_deliver_at_us = deliver_at_us;

    QueuedPacket *slot = &pipe->slots[pipe->tail_index];
    memcpy(slot->bytes, packet_bytes, packet_len);
    slot->length         = packet_len;
    slot->arrival_no     = arrival_no;
    slot->finish_push_us = finish_push_us;
    slot->deliver_at_us  = deliver_at_us;

    pipe->tail_index = (pipe->tail_index + 1) % MAX_PIPE_BUFFER_SLOTS;
    pipe->slot_count++;

    log_event(logger, "ENQUEUE", "dir=%s,pkt_no=%u,len=%zu,dup=%d,deliver_in_us=%llu",
              pipe->name, arrival_no, packet_len, is_duplicate_copy ? 1 : 0,
              (unsigned long long)(deliver_at_us - current_us));
}

/*
 * Runs  (Duplication),  (Corruption), and  (Stamping) on a packet
 * that is ready to enter the stamping queue.
 */
static void process_ready_packet(LinkPipe *pipe,
                                 const EmulatorConfig *cfg,
                                 Logger *logger,
                                 uint8_t *packet_bytes,
                                 size_t packet_len,
                                 uint32_t arrival_no,
                                 const PacketRule *rule,
                                 double extra_delay_ms) {
    bool do_dup     = (rule && rule->action == RULE_DUP)     || roll_probability(pipe, cfg->dup_prob);
    //do duplication if probability or the Pre-set rule matches
    bool do_corrupt = (rule && rule->action == RULE_CORRUPT) || roll_probability(pipe, cfg->corrupt_prob);
    //corrupt the file if rule or probablity matches.

    if (do_corrupt && packet_len > 0) {
        size_t flipped_byte = 0;
        int    flipped_bit  = 0;
        flip_one_random_bit(pipe, packet_bytes, packet_len, &flipped_byte, &flipped_bit);
        log_event(logger, "CORRUPT", "dir=%s,pkt_no=%u,byte=%zu,bit=%d",
                  pipe->name, arrival_no, flipped_byte, flipped_bit);
    }

    stamp_and_enqueue_packet(pipe, cfg, logger, packet_bytes, packet_len,
                             arrival_no, extra_delay_ms, false);

    if (do_dup) {//done after stamping the packet.
        log_event(logger, "DUPLICATE", "dir=%s,pkt_no=%u,len=%zu",
                  pipe->name, arrival_no, packet_len);
        stamp_and_enqueue_packet(pipe, cfg, logger, packet_bytes, packet_len,
                                 arrival_no, extra_delay_ms, true);
    }
}

/*
 * Entry point when a new UDP datagram arrives on either interface:
 * Runs  (Loss) and (Reordering), then forwards to the duplication stamping and corrupting steps.
 done before sending the data.
 */
static void handle_arriving_packet(LinkPipe *pipe,
                                   const EmulatorConfig *cfg,
                                   Logger *logger,
                                   uint8_t *packet_bytes,
                                   size_t packet_len) {
    pipe->total_arrivals++;
    uint32_t arrival_no = pipe->total_arrivals;

    uint8_t peek_type = (packet_len >= 1) ? packet_bytes[0] : 0;
    uint8_t peek_seq  = (packet_len >= 2) ? packet_bytes[1] : 0;

    log_event(logger, "RECV", "dir=%s,pkt_no=%u,type=%s,seq=%u,len=%zu",
              pipe->name, arrival_no, pkt_type_str(peek_type), peek_seq, packet_len);

    const PacketRule *rule = find_matching_rule(cfg, pipe->direction, arrival_no);

    double loss_prob = (pipe->direction == DIR_FORWARD) ? cfg->data_loss_prob : cfg->ack_loss_prob;
    if (rule && rule->action == RULE_DROP) {
        log_event(logger, "DROP_RULE", "dir=%s,pkt_no=%u,type=%s,seq=%u,len=%zu",
                  pipe->name, arrival_no, pkt_type_str(peek_type), peek_seq, packet_len);
        return;
    }
    if (roll_probability(pipe, loss_prob)) {
        log_event(logger, "DROP_LOSS", "dir=%s,pkt_no=%u,type=%s,seq=%u,len=%zu",
                  pipe->name, arrival_no, pkt_type_str(peek_type), peek_seq, packet_len);
        return;
    }

    double extra_delay_ms = (rule && rule->action == RULE_DELAY) ? rule->extra_delay_ms : 0.0;

    if (pipe->has_held_packet) {
        process_ready_packet(pipe, cfg, logger, packet_bytes, packet_len,
                             arrival_no, rule, extra_delay_ms);

        pipe->has_held_packet = false;
        log_event(logger, "REORDER_RELEASE", "dir=%s,pkt_no=%u,after_pkt_no=%u",
                  pipe->name, pipe->held_arrival_no, arrival_no);

        const PacketRule *held_rule = find_matching_rule(cfg, pipe->direction, pipe->held_arrival_no);
        process_ready_packet(pipe, cfg, logger, pipe->held_bytes, pipe->held_length,
                             pipe->held_arrival_no, held_rule, pipe->held_extra_delay_ms);
        return;
    }

    bool do_reorder = (rule && rule->action == RULE_REORDER) || roll_probability(pipe, cfg->reorder_prob);
    if (do_reorder) {
        memcpy(pipe->held_bytes, packet_bytes, packet_len);
        pipe->held_length         = packet_len;
        pipe->held_arrival_no     = arrival_no;
        pipe->held_extra_delay_ms = extra_delay_ms;
        pipe->has_held_packet     = true;

        log_event(logger, "REORDER_HOLD", "dir=%s,pkt_no=%u,len=%zu",
                  pipe->name, arrival_no, packet_len);
        return;
    }

    process_ready_packet(pipe, cfg, logger, packet_bytes, packet_len,
                         arrival_no, rule, extra_delay_ms);
}

static void flush_due_packets(LinkPipe *pipe,
                              int outgoing_socket_fd,
                              const struct sockaddr_in *dest_addr,
                              bool dest_addr_known,
                              Logger *logger) {
    while (pipe->slot_count > 0) {
        QueuedPacket *front = &pipe->slots[pipe->head_index];
        uint64_t current_us = now_us();
        if (current_us < front->deliver_at_us) {
            break;
        }

        if (dest_addr_known) {
            ssize_t sent = sendto(outgoing_socket_fd, front->bytes, front->length, 0,
                                  (const struct sockaddr *)dest_addr, sizeof(*dest_addr));
            uint8_t peek_type = (front->length >= 1) ? front->bytes[0] : 0;
            uint8_t peek_seq  = (front->length >= 2) ? front->bytes[1] : 0;
            log_event(logger, "FORWARD", "dir=%s,pkt_no=%u,type=%s,seq=%u,bytes=%zd",
                      pipe->name, front->arrival_no, pkt_type_str(peek_type), peek_seq, sent);
        }

        pipe->head_index = (pipe->head_index + 1) % MAX_PIPE_BUFFER_SLOTS;
        pipe->slot_count--;
    }
}

/* Command line usage and main loop (made with AI help) */

static void print_usage(const char *prog) {
    printf("Usage: %s [options]\n"
           "  --scenario <file>       Path to scenario config file\n"
           "  --sender-port <port>    Emulator port facing Sender (default: 5001)\n"
           "  --receiver-port <port>  Emulator port facing Receiver (default: 5002)\n"
           "  --target-port <port>    Receiver's listening port (default: 5003)\n"
           "  --seed <uint>           Random seed override\n"
           "  --rate <bps>            Link rate (both directions) in bit/s\n"
           "  --delay <ms>            Propagation delay (both directions) in ms\n"
           "  --jitter <ms>           Jitter range [-j, +j] in ms\n"
           "  --queue <packets>       Queue capacity per direction\n"
           "  --data-loss <0..1>      Data packet loss probability\n"
           "  --ack-loss <0..1>       ACK packet loss probability\n"
           "  --corrupt <0..1>        Bit corruption probability\n"
           "  --dup <0..1>            Packet duplication probability\n"
           "  --reorder <0..1>        Packet reordering probability\n"
           "  --log <file>            Emulator log output path (default: logs/emulator.log)\n",
           prog);
}

int main(int argc, char **argv) {
    EmulatorConfig cfg;
    config_init_baseline(&cfg);

    for (int i = 1; i < argc - 1; i++) {
        if (strcmp(argv[i], "--scenario") == 0) {
            if (!load_scenario_file(&cfg, argv[i + 1])) {
                return 1;
            }
        }
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--scenario") == 0 && i + 1 < argc) {
            i++;
        } else if (strcmp(argv[i], "--sender-port") == 0 && i + 1 < argc) {
            cfg.sender_side_port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--receiver-port") == 0 && i + 1 < argc) {
            cfg.receiver_side_port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--target-port") == 0 && i + 1 < argc) {
            cfg.receiver_listen_port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            cfg.random_seed = (unsigned int)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
            cfg.forward_rate_bps = cfg.reverse_rate_bps = atof(argv[++i]);
        } else if (strcmp(argv[i], "--delay") == 0 && i + 1 < argc) {
            cfg.forward_prop_ms = cfg.reverse_prop_ms = atof(argv[++i]);
        } else if (strcmp(argv[i], "--jitter") == 0 && i + 1 < argc) {
            cfg.jitter_ms = atof(argv[++i]);
        } else if (strcmp(argv[i], "--queue") == 0 && i + 1 < argc) {
            cfg.queue_capacity = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--data-loss") == 0 && i + 1 < argc) {
            cfg.data_loss_prob = atof(argv[++i]);
        } else if (strcmp(argv[i], "--ack-loss") == 0 && i + 1 < argc) {
            cfg.ack_loss_prob = atof(argv[++i]);
        } else if (strcmp(argv[i], "--corrupt") == 0 && i + 1 < argc) {
            cfg.corrupt_prob = atof(argv[++i]);
        } else if (strcmp(argv[i], "--dup") == 0 && i + 1 < argc) {
            cfg.dup_prob = atof(argv[++i]);
        } else if (strcmp(argv[i], "--reorder") == 0 && i + 1 < argc) {
            cfg.reorder_prob = atof(argv[++i]);
        } else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
            snprintf(cfg.log_file_path, sizeof(cfg.log_file_path), "%s", argv[++i]);
        } else {
            fprintf(stderr, "Unknown or incomplete argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    signal(SIGINT, handle_stop_signal);
    signal(SIGTERM, handle_stop_signal);

    Logger logger;
    if (!log_open(&logger, cfg.log_file_path, "EMULATOR")) {
        return 1;
    }

    int sender_side_fd   = udp_open_and_bind(cfg.sender_side_port);
    int receiver_side_fd = udp_open_and_bind(cfg.receiver_side_port);
    if (sender_side_fd < 0 || receiver_side_fd < 0) {
        log_close(&logger);
        return 1;
    }

    struct sockaddr_in receiver_addr;
    udp_make_address("127.0.0.1", cfg.receiver_listen_port, &receiver_addr);

    struct sockaddr_in sender_return_addr;
    memset(&sender_return_addr, 0, sizeof(sender_return_addr));
    bool sender_addr_known = false;

    pipe_init(&g_forward_pipe, "FORWARD", DIR_FORWARD, cfg.random_seed);
    pipe_init(&g_reverse_pipe, "REVERSE", DIR_REVERSE, cfg.random_seed);

    log_event(&logger, "START",
              "seed=%u,sender_port=%u,receiver_port=%u,target_port=%u,"
              "rate_bps=%.0f,delay_ms=%.2f,jitter_ms=%.2f,queue=%d,"
              "data_loss=%.4f,ack_loss=%.4f,corrupt=%.4f,dup=%.4f,reorder=%.4f,rules=%d",
              cfg.random_seed, cfg.sender_side_port, cfg.receiver_side_port, cfg.receiver_listen_port,
              cfg.forward_rate_bps, cfg.forward_prop_ms, cfg.jitter_ms, cfg.queue_capacity,
              cfg.data_loss_prob, cfg.ack_loss_prob, cfg.corrupt_prob, cfg.dup_prob,
              cfg.reorder_prob, cfg.rule_count);

    struct pollfd watchers[2];
    watchers[0].fd     = sender_side_fd;
    watchers[0].events = POLLIN;
    watchers[1].fd     = receiver_side_fd;
    watchers[1].events = POLLIN;

    while (g_keep_running) {
        int wait_ms = 100;
        uint64_t soonest_us = UINT64_MAX;

        if (g_forward_pipe.slot_count > 0) {
            uint64_t fwd_due = g_forward_pipe.slots[g_forward_pipe.head_index].deliver_at_us;
            if (fwd_due < soonest_us) soonest_us = fwd_due;
        }
        if (g_reverse_pipe.slot_count > 0) {
            uint64_t rev_due = g_reverse_pipe.slots[g_reverse_pipe.head_index].deliver_at_us;
            if (rev_due < soonest_us) soonest_us = rev_due;
        }

        if (soonest_us != UINT64_MAX) {
            uint64_t current_us = now_us();
            wait_ms = (current_us >= soonest_us)
                      ? 0
                      : (int)((soonest_us - current_us) / 1000ULL);
        }

        int ready = poll(watchers, 2, wait_ms);
        if (ready < 0) {
            if (errno == EINTR) continue;
            perror("poll() failed in emulator");
            break;
        }

        if (ready > 0 && (watchers[0].revents & POLLIN)) {
            uint8_t recv_buf[MAX_PACKET_SIZE];
            struct sockaddr_in from_addr;
            socklen_t from_len = sizeof(from_addr);
            ssize_t bytes = recvfrom(sender_side_fd, recv_buf, sizeof(recv_buf), 0,
                                     (struct sockaddr *)&from_addr, &from_len);
            if (bytes > 0) {
                sender_return_addr = from_addr;
                sender_addr_known  = true;
                handle_arriving_packet(&g_forward_pipe, &cfg, &logger, recv_buf, (size_t)bytes);
            }
        }

        if (ready > 0 && (watchers[1].revents & POLLIN)) {
            uint8_t recv_buf[MAX_PACKET_SIZE];
            struct sockaddr_in from_addr;
            socklen_t from_len = sizeof(from_addr);
            ssize_t bytes = recvfrom(receiver_side_fd, recv_buf, sizeof(recv_buf), 0,
                                     (struct sockaddr *)&from_addr, &from_len);
            if (bytes > 0) {
                receiver_addr = from_addr;
                handle_arriving_packet(&g_reverse_pipe, &cfg, &logger, recv_buf, (size_t)bytes);
            }
        }

        flush_due_packets(&g_forward_pipe, receiver_side_fd, &receiver_addr, true, &logger);
        flush_due_packets(&g_reverse_pipe, sender_side_fd, &sender_return_addr, sender_addr_known, &logger);
    }

    log_event(&logger, "STOP", "fwd_total=%u,rev_total=%u",
              g_forward_pipe.total_arrivals, g_reverse_pipe.total_arrivals);
    close(sender_side_fd);
    close(receiver_side_fd);
    log_close(&logger);
    return 0;
}
