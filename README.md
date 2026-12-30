<<<<<<< HEAD
# BLG 337E - Reliable Data Transfer over UDP (Project 1)

A complete POSIX C implementation of a reliable, unidirectional file transfer protocol over UDP sockets (`127.0.0.1`), featuring a two-interface full-duplex network impairment emulator, custom IEEE 802.3 CRC-32 integrity verification, runtime-selectable ARQ protocols (**Stop-and-Wait**, **Go-Back-N**, and **Selective Repeat**), and **RFC 6298 + Karn's Algorithm** adaptive retransmission timers.

---

## 1. Project Layout

```text
comcomProje_v2/
├── include/
│   ├── protocol.h          # 8-byte binary header, packet types, CRC-32 & wire APIs
│   └── utils.h             # Microsecond monotonic clock, UDP socket helpers, CSV logger
├── src/
│   ├── crc32.c             # Custom IEEE 802.3 CRC-32 + packet serialize/validate
│   ├── utils.c             # clock_gettime(CLOCK_MONOTONIC), socket bind, flushed logging
│   ├── emulator.c          # Full-duplex two-port router emulator + per-pipe SplitMix64 PRNG
│   ├── receiver.c          # SnW / GBN / SR receiver + TIME_WAIT teardown
│   └── sender.c            # SnW / GBN / SR sender + RFC 6298 adaptive RTO (max 60 s)
├── scenarios/              # Reproducible scenario files for Baseline & Experiments 1-5
├── scripts/
│   ├── analyze.py          # Parses microsecond logs, computes metrics, checks SHA-256 & plots
│   └── run_experiments.py  # Automated reproducible runner for Experiments 1-5
├── tests/                  # Standalone C unit tests (CRC-32, sockets, emulator, receiver)
├── PROTOCOL_SPEC.md        # Wire specification, state machines, RTO & math derivations
├── REPORT.md               # Technical report with experimental data, analysis & AI statement
├── STUDY_GUIDE.md          # Complete file-by-file & function-by-function personal guide
└── Makefile                # Build & test automation
```

---

## 2. Building on Linux / WSL

Requires only `gcc` and standard POSIX `libc` (`-lm`). No external C libraries are used.

```bash
# Build sender, emulator, and receiver
make

# (Optional) Build and run C unit tests
make tests && ./test_crc && ./test_utils && ./test_emulator && ./test_receiver
```

---

## 3. Running a Transfer Manually (3 Terminals / Live Demo)

All parameters (`--proto`, `-w`, `-k`, `--max-payload`, `--seed`, link rates, delays, loss/corruption/duplication/reordering probabilities) are configurable at run time without recompiling.

### Terminal 1 - Start the Impairment Emulator (Router)
```bash
./emulator --scenario scenarios/baseline.cfg \
           --sender-port 5001 \
           --receiver-port 5002 \
           --target-port 5003 \
           --seed 12345 \
           --log logs/emulator.log
```
You can override any scenario parameter directly on the command line during a live demo:
```bash
./emulator --scenario scenarios/baseline.cfg --data-loss 0.05 --delay 50 --jitter 5 --seed 42
```

### Terminal 2 - Start the Receiver
```bash
./receiver --proto sr -w 16 -k 7 \
           --max-payload 1024 \
           --port 5003 --emu-port 5002 \
           --out output.bin \
           --log logs/receiver.log
```

### Terminal 3 - Run the Sender
```bash
./sender --proto sr -w 16 -k 7 \
         --max-payload 1024 \
         --local-port 5000 --emu-port 5001 \
         --in data/test_file_256k.bin \
         --log logs/sender.log
```

### Analyze the Logs & Verify SHA-256 Integrity
```bash
python3 scripts/analyze.py \
    --sender-log logs/sender.log \
    --emu-log logs/emulator.log \
    --recv-log logs/receiver.log \
    --orig data/test_file_256k.bin \
    --recv output.bin \
    --rate 1000000 \
    --plot plots/demo_rtt_rto.png
```

---

## 4. Command-Line Options Reference

### `./sender`
| Option | Default | Description |
| :--- | :--- | :--- |
| `--proto <snw\|gbn\|sr>` | `gbn` | ARQ protocol (`snw` forces `W = 1`) |
| `-w, --window <W>` | `16` | Send window size `W` (`1 <= W <= 2^k`) |
| `-k <3..8>` | `7` | Sequence-number bit width `k` (modulo `2^k`) |
| `--max-payload <bytes>` | `1024` | Maximum payload bytes per `DATA` packet |
| `--local-port <port>` | `5000` | Sender local UDP port |
| `--emu-port <port>` | `5001` | Emulator West interface port |
| `--in <file>` | `test_input.bin` | Input file path |
| `--log <file>` | `logs/sender.log` | Microsecond event log path |

### `./receiver`
| Option | Default | Description |
| :--- | :--- | :--- |
| `--proto <snw\|gbn\|sr>` | `gbn` | ARQ protocol (`snw` forces `W = 1`) |
| `-w, --window <W>` | `16` | Receive window size `W` |
| `-k <3..8>` | `7` | Sequence-number bit width `k` (modulo `2^k`) |
| `--max-payload <bytes>` | `1024` | Maximum accepted payload size |
| `--port <port>` | `5003` | Receiver local UDP listening port |
| `--emu-port <port>` | `5002` | Emulator East interface port |
| `--out <file>` | `output.bin` | Reconstructed output file path |
| `--time-wait <ms>` | `500` | Linger window after `FIN` to re-ACK duplicate `FIN`s |
| `--log <file>` | `logs/receiver.log` | Microsecond event log path |

### `./emulator`
| Option | Default | Description |
| :--- | :--- | :--- |
| `--scenario <file>` | *(none)* | Scenario configuration file |
| `--sender-port <port>` | `5001` | Emulator West port (faces Sender) |
| `--receiver-port <port>` | `5002` | Emulator East port (faces Receiver) |
| `--target-port <port>` | `5003` | Receiver's listening port |
| `--seed <uint>` | `12345` | Deterministic PRNG seed |
| `--rate <bps>` | `1000000` | Full-duplex link rate in bit/s |
| `--delay <ms>` | `20.0` | One-way propagation delay in ms |
| `--jitter <ms>` | `0.0` | Uniform jitter offset in `[-j, +j]` ms (order-preserving) |
| `--queue <pkts>` | `128` | FIFO queue capacity per direction |
| `--data-loss <0..1>` | `0.0` | Forward data packet drop probability |
| `--ack-loss <0..1>` | `0.0` | Reverse ACK drop probability |
| `--corrupt <0..1>` | `0.0` | Single random bit-flip probability (both directions) |
| `--dup <0..1>` | `0.0` | Immediate packet duplication probability (both directions) |
| `--reorder <0..1>` | `0.0` | Hold-and-swap packet reordering probability (both directions) |
| `--log <file>` | `logs/emulator.log` | Microsecond event log path |

---

## 5. Scenario File Format (`scenarios/*.cfg`)

Scenario files use `key = value` pairs plus optional deterministic per-packet `rule` directives:

```ini
seed            = 12345
link_rate_bps   = 1000000     # or separate forward_rate_bps / reverse_rate_bps
prop_delay_ms   = 20.0        # or separate forward_prop_ms / reverse_prop_ms
jitter_ms       = 0.0
queue_capacity  = 128
data_loss_prob  = 0.0
ack_loss_prob   = 0.0
corrupt_prob    = 0.0
dup_prob        = 0.0
reorder_prob    = 0.0

# Deterministic actions on 1-based arrival numbers (single packet or range):
# rule <forward|reverse> <pkt_no_or_range> <drop|corrupt|dup|reorder|delay> [extra_ms]
rule forward 12 drop
rule reverse 30 delay 200
rule reverse 21-28 drop
```

---

## 6. Reproducing All 5 Experiments Automatically

Requires `python3` and `matplotlib`:

```bash
# Run all 84 configurations across Experiments 1-5, archive logs, and generate plots,jobs number runs the experiments paralelly.
python3 scripts/run_experiments.py --exp all --jobs 6

# Or run a single experiment (exp1, exp2, exp3, exp4, or exp5)
python3 scripts/run_experiments.py --exp exp2 --jobs 2
```

Outputs:
- **Per-run event logs:** `logs/runs/<run_id>/{sender,emulator,receiver}.log`
- **Raw data & metrics:** `logs/experiments_summary.json` and `logs/experiments_summary.md`
- **Generated plots:** `plots/exp1_ideal_window.png`, `plots/exp2_packet_loss.png`, `plots/exp3_propagation_delay.png`, `plots/exp3_rtt_rto_*.png`, `plots/exp4_impairments.png`, `plots/exp5_seq_limits.png`
=======
# Reliable-Data-transfer-with-UDP
This project basically adds new headers and checks to make reliable data transfer with UDP, using windowed control algorithms.
>>>>>>> f09c80ece3db9969a7af6b88ca8f79c7d1108e66
