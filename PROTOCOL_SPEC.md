# Protocol Specification & Mathematical Derivations

## 1. System Topology & Deterministic Full-Duplex Emulation

All communication occurs strictly via UDP datagrams over `127.0.0.1`. Endpoints never communicate directly; the Impairment Emulator binds two separate UDP interfaces (`West` facing the Sender, `East` facing the Receiver) with independent full-duplex serialization clocks, `128`-packet FIFO buffers, and **independent per-direction PRNG states**:

```mermaid
flowchart LR
    S["Sender (:5000)"] -- "DATA / FIN" --> EW["Emulator West (:5001)"]
    EW -- "Forward Pipe + Forward SplitMix64 PRNG" --> EE["Emulator East (:5002)"]
    EE -- "DATA / FIN" --> R["Receiver (:5003)"]
    R -- "ACK / FIN_ACK" --> EE
    EE -- "Reverse Pipe + Reverse SplitMix64 PRNG" --> EW
    EW -- "ACK / FIN_ACK" --> S
```

### Reproducibility Guarantee (Independent Per-Direction PRNGs)
Using a single shared `rand()` generator across both directions makes deterministic reproduction fragile: a microsecond OS scheduling shift that changes whether an arriving `ACK` is processed just before or just after an arriving `DATA` packet swaps which packet consumes which random draw. To guarantee **strict same-seed reproducibility**,We applied Java's splittablerandom library algortihm, giving each `LinkPipe`  a dedicated 64-bit SplitMix64 state (`pipe->rng_state`), initialized from `seed` with distinct domain-separation constants (`0x243F6A8885A308D3` for `FORWARD`, `0x13198A2E03707344` for `REVERSE`). Forward packet `#i` and Reverse packet `#j` always receive identical impairment decisions across runs regardless of arrival interleaving.

---

## 2. Binary Wire Format (8 Bytes Fixed Header)

Every UDP datagram begins with an **8-byte fixed-size binary header** in Big-Endian (Network Byte Order), followed by `0 .. max_payload_size` bytes of payload:

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|     type      |    seq_num    |          payload_len          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                             crc32                             |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     payload (0 .. N bytes)                    |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Field | Size | C Type | Justification & Semantics |
| :--- | :---: | :---: | :--- |
| `type` | 1 B | `uint8_t` | `1 = PKT_DATA`, `2 = PKT_ACK`, `3 = PKT_FIN`, `4 = PKT_FIN_ACK`. `FIN` / `FIN_ACK` handshake provides clean session termination without arbitrary silence timeouts,making implementation simpler. |
| `seq_num` | 1 B | `uint8_t` | Carries data sequence number in `PKT_DATA` and acknowledgment number in `PKT_ACK`, counted modulo `2^k` (`3 <= k <= 8`). Fixed 8-bit width holds `0..255`. |
| `payload_len` | 2 B | `uint16_t` | Number of payload bytes (`0` for `ACK`/`FIN`/`FIN_ACK`). Using 16 bits (`0..65535`) makes `1 + 1 + 2 + 4 = 8` bytes align naturally in memory with **zero compiler padding** (verified at compile time via `_Static_assert`). |
| `crc32` | 4 B | `uint32_t` | Custom bitwise IEEE 802.3 CRC-32 (`0xEDB88320` reflected polynomial, initial `0xFFFFFFFF`, final XOR `0xFFFFFFFF`). Computed over all `8 + payload_len` bytes with `crc32` set to `0` prior to calculation like the best practice.  |

---

## 3. Protocol State Machines

### 3.1 Sender State Machine

```mermaid
stateDiagram-v2
    [*] --> SENDING_DATA : Load file chunks (base = 0, next = 0)
    SENDING_DATA --> SENDING_DATA : next < total and next - base < W / Send DATA(next mod 2^k)
    SENDING_DATA --> SENDING_DATA : Valid ACK arrives / Update RFC 6298 SRTT & base_rto (if retrans==0), slide window
    SENDING_DATA --> SENDING_DATA : Bad CRC or duplicate ACK / Ignore
    SENDING_DATA --> SENDING_DATA : Timer expires (GBN) / rto = min(60s, 2*rto), retransmit [base .. next-1]
    SENDING_DATA --> SENDING_DATA : Chunk deadline expires (SR) / chunk_rto = min(60s, base_rto * 2^(retrans+1)), retransmit chunk
    SENDING_DATA --> FIN_WAIT : base == total_chunks / Record completion_time, send PKT_FIN
    FIN_WAIT --> FIN_WAIT : Timeout / Resend PKT_FIN (up to 15 tries)
    FIN_WAIT --> [*] : Valid PKT_FIN_ACK arrives / Close socket & log
```

### 3.2 Receiver State Machine

```mermaid
stateDiagram-v2
    [*] --> RECEIVING : Bind UDP port, open output file
    RECEIVING --> RECEIVING : Corrupt packet (CRC mismatch) / Drop silently
    RECEIVING --> RECEIVING : Valid PKT_DATA (GBN/SnW) / Write if seq==expected, send cumulative ACK
    RECEIVING --> RECEIVING : Valid PKT_DATA (SR) / Buffer if in [recv_base, recv_base+W), send individual ACK, flush contiguous
    RECEIVING --> TIME_WAIT : Valid PKT_FIN / Flush file, send PKT_FIN_ACK, start linger timer
    TIME_WAIT --> TIME_WAIT : Duplicate PKT_FIN arrives / Re-send PKT_FIN_ACK
    TIME_WAIT --> [*] : Linger timer expires / Close file & exit cleanly
```

---

## 4. Adaptive Retransmission Timer (RFC 6298 + Karn's Algorithm)

### 4.1 Estimator Formulas
The Sender maintains `SRTT`, `RTTVAR`, and `base_rto` using **RFC 6298**:

```text
First unambiguous RTT sample R (where retrans_count == 0):
    SRTT     = R
    RTTVAR   = R / 2
    RTO_base = clamp( SRTT + max(G, 4 * RTTVAR), RTO_min, RTO_max )

Subsequent unambiguous RTT samples R (where retrans_count == 0):
    RTTVAR   = 0.75 * RTTVAR + 0.25 * |SRTT - R|
    SRTT     = 0.875 * SRTT  + 0.125 * R
    RTO_base = clamp( SRTT + max(G, 4 * RTTVAR), RTO_min, RTO_max )
```

### 4.2 Justification of Estimator Parameters
| Parameter | Value | Engineering Justification |
| :--- | :---: | :--- |
| `alpha`, `beta`, `K` | `1/8`, `1/4`, `4` | Standard RFC 6298 smoothing and safety margin. |
| `RTO_init` | `1000 ms` (`1 s`) | Exact RFC 6298 Section 2.1 default.  |
| `RTO_max` | `60000 ms` (`60 s`) | Exact RFC 6298 Section 2.4 default (`60 seconds` upper bound on exponential backoff). |
| `RTO_min` | `20 ms` | **Justified adaptation from RFC 6298's `1 s` floor:** RFC 6298's `1 s` minimum was standardized for wide-area TCP endpoints using `200 ms` delayed-ACK timers. Here, the Receiver sends immediate ACKs (zero delayed-ACK wait) and baseline loopback RTT is `48.32 ms`. Keeping a `1000 ms` floor would clamp `RTO` at a flat `1000 ms` across all runs, violating Section 2.3 (*"A fixed timeout is not permitted"*) and hiding RTT tracking in Experiment 3. Setting `RTO_min = 20 ms` (`< 40 ms` minimum round-trip propagation time) lets `RTO` track `RTT` freely while preventing near-zero timer thrashing (analogous to Linux's reduced `TCP_RTO_MIN`). |
| `G` | `15 ms` | **Clock / Scheduler Granularity:** POSIX `poll()` takes integer millisecond timeouts, and Linux/WSL2 process wakeup scheduling introduces `1-10 ms` jitter. On zero-jitter links (Experiment 1), `RTTVAR` decays toward `0`; without `G`, `RTO` would collapse to `SRTT + 0 ms`, causing tiny OS wakeup delays to trigger false timeouts. Setting `G = 15 ms` absorbs OS scheduler jitter on calm links while allowing `4 * RTTVAR` (`30-160 ms`) to dominate whenever network jitter is active. |

### 4.3 Handling Retransmissions (Karn's Algorithm & Dynamic SR Deadlines)
1. **Karn's Algorithm:** direct quote: Any chunk with `retrans_count > 0` produces an **ambiguous** returning `ACK` (Sender cannot tell whether the `ACK` came from the initial send or a retransmission). Therefore, `SRTT` and `RTTVAR` are **never updated** when `retrans_count > 0`.
2. **Go-Back-N / Stop-and-Wait Timer (RFC 6298 Section 5.3):** paraphrasing from RFC 6298: Uses one shared window timer (`gbn_timer_start + rto`). On timeout, `rto` doubles (`rto = min(60s, 2 * rto)`). When a cumulative `ACK` advances `base_chunk` to new unacknowledged data (and `has_measurement` is true), the window timer restarts using the preserved `RTO_base` without updating `SRTT`/`RTTVAR` if the ACKed chunk was retransmitted.
3. **Selective Repeat Dynamic Deadlines:**
   When a burst of `W` packets enters an empty link (`t_d = 8.256 ms` per packet), Packet `#0` returns in `48.3 ms` while Packet `#(W-1)` waits behind `W-1` queued packets (`RTT = 48.3 + (W-1)*8.256 ms`). Freezing Packet `#(W-1)`'s deadline at Packet `#0`'s small initial `RTO` causes false timeouts while the queue fills! Instead, SR computes each chunk's deadline dynamically against the live `RTO_base`:
   ```text
   deadline(chunk) = last_send(chunk) + clamp( RTO_base * 2^(chunk.retrans_count), 20ms, 60s )
   ```
   During a linear RTT ramp (`R_n = R_0 + n * 8.256 ms`), EWMA yields `SRTT_n -> R_n - 7*8.256 ms` and `RTTVAR_n -> 7*8.256 ms`, so `RTO_base -> R_n + 21*8.256 ms > R_n` (always greater than in-flight packet age!), eliminating spurious timeouts completely while backing off each lost packet individually.

---

## 5. Mathematical Derivations for Experiments 1-5

Baseline constants:
- File size `F = 262,144 bytes` (`N = 256` chunks of `P = 1,024 bytes`), header `H = 8 bytes`
- Link rate `R = 1,000,000 bit/s`, baseline one-way propagation delay `d = 0.020 s` (`20 ms`)
- Data packet transmission time: `t_d = 8 * (1024 + 8) / 1,000,000 = 0.008256 s` (`8.256 ms`)
- ACK packet transmission time: `t_a = 8 * 8 / 1,000,000 = 0.000064 s` (`0.064 ms`)
- Single-packet round-trip cycle: `T_cycle = t_d + t_a + 2*d` (`48.32 ms` at `d = 20 ms`)

### 5.1 Experiment 1 & 3: Window Pipelining, Completion Time & Link Utilization
In one round-trip cycle `T_cycle`, a window of `W` packets keeps the forward link busy for `W * t_d` seconds:
```text
Steady-State Utilization  U_inf(W) = min( 1.0, (W * t_d) / (t_d + t_a + 2*d) )
Minimum Saturation Window W*       = ceil( (t_d + t_a + 2*d) / t_d )

Finite N-Packet Completion Time T(W):
  - If W * t_d >= T_cycle (continuous full pipeline):
        T(W) = N * t_d + 2*d + t_a
  - If W * t_d < T_cycle (window-limited bursts, with q = floor((N - 1) / W) and r = N - q*W):
        T(W) = q * T_cycle + r * t_d + 2*d + t_a

Theoretical Goodput (bit/s)    = (8 * F) / T(W)
Finite-File Link Utilization U = (N * t_d) / T(W)
```

### 5.2 Experiment 2: Packet Loss Derivations (Overhead, Completion Time & Goodput)
With independent forward data loss probability `p`:

1. **Stop-and-Wait (`W = 1`):**
   Each packet succeeds with probability `1 - p`, requiring `E[M] = 1 / (1 - p)` transmissions per packet and failing `p / (1 - p)` times per packet (with Karn's `2^(j-1)` timeout backoff on consecutive drops of the same packet, `RTO_snw ≈ T_cycle + G = 63.3 ms`):
   ```text
   Retransmission Overhead = (E[M] - 1) / E[M] = p
   E[T_SnW(p)]             ≈ N * ( T_cycle + (p / (1 - 2*p)) * RTO_snw )
   Goodput_SnW(p)          = (8 * F) / E[T_SnW(p)]
   ```

2. **Selective Repeat (`W = 16`):**
   Only dropped packets are resent (`E[M] = 1 / (1 - p)`). Total link serialization takes `(N * t_d) / (1 - p)`, plus a head-of-line window stall whenever `base_chunk` drops (`N * p / (1 - p)` events) and the `W`-packet window fills (`W * t_d = 132.1 ms`) before `base_chunk`'s timeout + recovery completes (`stall = max(0, RTO_base - W*t_d + T_cycle)`):
   ```text
   Retransmission Overhead = p
   E[T_SR(p)]              = (N * t_d) / (1 - p) + 2*d + t_a + N * (p / (1 - p)) * stall
   Goodput_SR(p)           = (8 * F) / E[T_SR(p)]
   ```

3. **Go-Back-N (`W = 16`):**
   When 1 packet drops, up to `W - 1` subsequent pipelined packets are discarded by the receiver and must be resent, requiring `E[M_GBN] = (1 + (W - 1)*p) / (1 - p)` transmissions per delivered packet, while each of the `N * p / (1 - p)` loss events stalls forward progress for a full-window timeout `RTO_gbn` (amplified when multiple drops occur within the resent window):
   ```text
   Retransmission Overhead = (W * p) / (1 + (W - 1) * p)
   E[T_GBN(p)]             = N * t_d + 2*d + t_a + N * (p / (1 - p)) * RTO_eff(p)
   Goodput_GBN(p)          = (8 * F) / E[T_GBN(p)]
   ```

### 5.3 Experiment 5: Sequence-Number Space Window Limits (`M = 2^k`)
1. **Go-Back-N (`W_max = 2^k - 1`):**
   Receiver accepts only 1 sequence number (`expected_seq`), so non-overlapping sequence identification requires `W + 1 <= 2^k`, giving `W_max = 2^k - 1`. At `W = 2^k`, delivering `0 .. 2^k - 1` wraps `expected_seq` back to `0`; if those `2^k` ACKs drop, Sender retransmits old chunk `0` and Receiver writes it again as new chunk `2^k`.
2. **Selective Repeat (`W_max = 2^(k-1)`):**
   Both Sender and Receiver maintain windows of width `W`, requiring `W + W <= 2^k`, giving `W_max = 2^(k-1)`. At `W = 2^(k-1) + 1`, sliding the receive window by `W` slots wraps `(2*W - 1) mod 2^k` past `0`, causing retransmitted old chunk `0` to be buffered inside the active receive window as new chunk `2^k`.
