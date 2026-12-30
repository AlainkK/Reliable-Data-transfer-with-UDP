# Technical Report - BLG 337E Project 1
**Reliable Data Transfer Protocol over UDP**

---

## 1. Methodology & Metric Definitions

All experiments transmit the identical deterministic **256 KiB** (`262,144` bytes = `256` chunks of `1,024` ASCII `'0'`/`'1'` payload bytes + `8` binary header bytes = `1,032` wire bytes per packet) test file (`data/test_file_256k.bin`) over Linux UDP loopback (`127.0.0.1`) via our two-interface full-duplex Impairment Emulator (`seed = 12345`, `1 Mbit/s` per direction, queue capacity `128` packets, baseline propagation delay `20 ms`).Our emulator has 2 ports,mimicking a real-world client-server-client connection with 2 directions: Forward and Reverse. Forward (`DATA`) and Reverse (`ACK`) Emulator directions use independent 64-bit SplitMix64 PRNG (inspired by Java's SplittableRandom library) states initialized from `seed`, guaranteeing strict run-to-run reproducibility independent of packet/ACK arrival interleaving.

Every metric reported below is computed directly from the microsecond-resolution (`CLOCK_MONOTONIC`) event logs by `scripts/analyze.py`:

```text
1. Completion Time (T)     = (last_data_ack_us - first_data_send_us) / 1,000,000   [seconds]
2. Goodput                 = (8 * file_bytes) / T                                  [bit/s]
3. Retransmission Overhead = retrans_wire_bytes / (new_wire_bytes + retrans_wire_bytes)
4. Link Utilization (U)    = (8 * new_wire_bytes) / (link_rate_bps * T)
5. File Integrity          = SHA-256(original_file) == SHA-256(received_file)
6. RTT & Adaptive RTO      = Sampled RTT, SRTT, RTTVAR, and RTO (RFC 6298, max 60 s)
```

Baseline timing constants (`F = 262,144 bytes`, `N = 256 packets`, `R = 1,000,000 bit/s`, `d = 20 ms`):
- Data packet serialization time: `t_d = (8 * 1032) / 1,000,000 = 8.256 ms`
- ACK packet serialization time: `t_a = (8 * 8) / 1,000,000 = 0.064 ms`
- Clean single-packet round-trip cycle: `T_cycle = t_d + t_a + 2*d = 48.320 ms`

---

## 2. Experimental Results, Mathematical Derivations & Analysis

### 2.1 Experiment 1: Ideal Network (Window Pipelining)
- **Parameters:** Error-free baseline (`1 Mbit/s`, `d = 20 ms`, `k = 7`), varying `W` across `{1, 2, 4, 8, 16, 32}` for Stop-and-Wait (`W = 1`), Go-Back-N, and Selective Repeat.
- **Mathematical Derivation:**
  ```text
  Minimum saturation window : W* = ceil(T_cycle / t_d) = ceil(48.320 / 8.256) = 6 packets
  If W * t_d >= T_cycle     : T_theory(W) = N * t_d + 2*d + t_a = 2.1536 s
  If W * t_d <  T_cycle     : T_theory(W) = q * T_cycle + r * t_d + 2*d + t_a
                              where q = floor((N - 1) / W) and r = N - q*W
  Goodput_theory(W)         = (8 * 262,144) / T_theory(W)
  Utilization_theory(W)     = (N * t_d) / T_theory(W)
  ```
- **Theory vs. Measurements (`plots/exp1_ideal_window.png`):**

| Window `W` | Theory Time (s) | Theory Goodput (kbps) | Theory Util (%) | GBN Measured Goodput / Util | SR Measured Goodput / Util |
| :---: | :---: | :---: | :---: | :---: | :---: |
| `1` (SnW/GBN/SR) | `12.370` | `169.5` | `17.09%` | `139.0 kbps` (`14.01%`) | `146.0 kbps` (`14.71%`) |
| `2` | `6.206` | `337.9` | `34.06%` | `276.6 kbps` (`27.87%`) | `292.6 kbps` (`29.49%`) |
| `4` | `3.124` | `671.3` | `67.66%` | `523.6 kbps` (`52.77%`) | `560.6 kbps` (`56.49%`) |
| `8` (`> W*`) | `2.154` | `973.8` | `98.14%` | `861.8 kbps` (`86.85%`) | `906.9 kbps` (`91.39%`) |
| `16` (`> W*`) | `2.154` | `973.8` | `98.14%` | `936.4 kbps` (`94.37%`) | `965.4 kbps` (`97.29%`) |
| `32` (`> W*`) | `2.154` | `973.8` | `98.14%` | `956.4 kbps` (`96.38%`) | `972.3 kbps` (`97.99%`) |

- **Interpretation:** For `W < 6`, the sender pauses waiting for ACKs every burst, so utilization grows roughly linearly with `W`. Once `W >= 8 > W*`, the pipeline stays full continuously, achieving **`0.00%` retransmission overhead** and **`96.4% - 98.0%` link utilization** (`2.16 - 2.19 s`), matching finite-file theory (`2.154 s`) within `< 1%`.

---

### 2.2 Experiment 2: Data Packet Loss (`0%`, `5%`, `10%`)
- **Parameters:** Baseline (`k = 7`, `d = 20 ms`), comparing SnW (`W = 1`), GBN (`W = 16`), and SR (`W = 16`) under forward data packet loss `p` in `{0.00, 0.05, 0.10}`.
- **Closed-Form Derivations (Retransmission Overhead, Completion Time & Goodput):**
  ```text
  1. Stop-and-Wait (W = 1):
     Expected transmissions per packet : E[M] = 1 / (1 - p)
     Retransmission Overhead           : (E[M] - 1) / E[M] = p
     Expected Completion Time          : E[T_SnW] = N * ( T_cycle + (p / (1 - 2*p)) * RTO_snw )
                                         where RTO_snw ≈ T_cycle + G = 63.3 ms
     Theoretical Goodput               : G_SnW(p) = (8 * F) / E[T_SnW]

  2. Selective Repeat (W = 16):
     Expected transmissions per packet : E[M] = 1 / (1 - p)
     Retransmission Overhead           : p
     Head-of-line window stall         : stall = max(0, RTO_base - W*t_d + T_cycle) ≈ 71.2 ms
     Expected Completion Time          : E[T_SR] = (N * t_d)/(1 - p) + 2*d + t_a + N*(p/(1 - p))*stall
     Theoretical Goodput               : G_SR(p) = (8 * F) / E[T_SR]

  3. Go-Back-N (W = 16):
     Expected transmissions per packet : E[M_GBN] = (1 + (W - 1)*p) / (1 - p)
     Retransmission Overhead           : (W * p) / (1 + (W - 1)*p)
     Expected loss rollbacks           : E[N_loss] = N * (p / (1 - p))
     Expected Completion Time          : E[T_GBN] = N * t_d + 2*d + t_a + E[N_loss] * RTO_eff(p)
     Theoretical Goodput               : G_GBN(p) = (8 * F) / E[T_GBN]
  ```
- **Theory vs. Measurements (`plots/exp2_packet_loss.png`):**

| Protocol & Loss | Theory Time (s) | Measured Time (s) | Theory Goodput (kbps) | Measured Goodput (kbps) | Theory Overhead | Measured Overhead |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **SnW (`0%`)** | `12.37` | `15.50` | `169.5` | `135.3` | `0.00%` | `2.29%` |
| **SnW (`5%`)** | `13.32` | `16.64` | `157.4` | `126.0` | `5.00%` | `7.91%` |
| **SnW (`10%`)** | `14.62` | `17.57` | `143.5` | `119.3` | `10.00%` | `12.03%` |
| **GBN (`0%`)** | `2.15` | `2.17` | `973.8` | `964.7` | `0.00%` | `0.00%` |
| **GBN (`5%`)** | `5.61` | `6.53` | `373.8` | `321.2` | `45.71%` | `45.18%` |
| **GBN (`10%`)** | `13.11` | `9.48` | `160.0` | `221.3` | `64.00%` | `58.24%` |
| **SR (`0%`)** | `2.15` | `2.50` | `973.8` | `838.0` | `0.00%` | `4.12%` |
| **SR (`5%`)** | `3.22` | `3.57` | `650.4` | `588.3` | `5.00%` | `5.19%` |
| **SR (`10%`)** | `4.40` | `4.28` | `476.6` | `489.6` | `10.00%` | `9.22%` |

- **Interpretation:** Across both loss rates, **Selective Repeat > Go-Back-N > Stop-and-Wait** in goodput (`489.6 > 221.3 > 119.3 kbps` at `10%` loss). Both SR and SnW retransmit only the lost packets (`5.19%` and `9.22%` measured SR overhead vs. `5%` and `10%` theory), whereas GBN discards up to `W - 1 = 15` subsequent in-flight packets per drop, inflating GBN's retransmission overhead to **`45.18%` (`5%` loss)** and **`58.24%` (`10%` loss)**!

---

### 2.3 Experiment 3: Propagation Delay & Jitter (`d = 20, 50, 100, 200 ms`, `j = 10%`)
- **Parameters:** SnW (`W = 1`), SR (`W = 16`), and SR (`W = 64`) at `d = 20, 50, 100, 200 ms` with uniform order-preserving jitter `[-0.1*d, +0.1*d]`.
- **Theory vs. Measurements (`plots/exp3_propagation_delay.png` & `plots/exp3_rtt_rto_*.png`):**

| Delay `d` (ms) | Saturation `W*` | SnW Util (Theory / Meas) | SR `W=16` Util (Theory / Meas) | SR `W=64` Util (Theory / Meas) |
| :---: | :---: | :---: | :---: | :---: |
| `20 ms` | `6 pkts` | `17.09%` / `13.90%` | `98.14%` / `87.38%` | `98.14%` / **`96.72%`** |
| `50 ms` | `14 pkts` | `7.62%` / `6.94%` | `95.48%` / `89.68%` | `95.48%` / **`94.54%`** |
| `100 ms` | `26 pkts` | `3.96%` / `3.78%` | `61.18%` / `55.58%` | `91.35%` / **`90.73%`** |
| `200 ms` | `50 pkts` | `2.02%` / `1.97%` | `31.83%` / `29.57%` | `84.08%` / **`78.14%`** |

- **Interpretation:**
  - As `d` grows to `200 ms` (`T_cycle = 408.32 ms`), `W*` grows to `50` packets: `SR (W = 16)` drops to `29.57%` utilization once `W < W*`, while **`SR (W = 64 > 50)`** keeps the link continuously saturated (`96.7% -> 94.5% -> 90.7% -> 78.1%`, where the theoretical finite-file ceiling at `200 ms` is `84.1%` due to the initial/final `2*d = 400 ms` propagation transit).
  - **Adaptive RTO Tracking:** In `plots/exp3_rtt_rto_*.png`, `SRTT` tracks `2*d + t_d + queue_delay` smoothly while `4 * RTTVAR` expands the timeout safety margin automatically as jitter grows from `+-2 ms` up to `+-20 ms` (`0.00%` retransmission overhead at `W = 64, d = 20, 100, 200 ms`!).
  - **Expected Go-Back-N Behavior (Not Run):** Because jitter is order-preserving and packet loss is `0%`, GBN at `W = 16` and `W = 64` would achieve virtually the same link utilization as SR (`~30%` and `~78-84%` at `200 ms`), except that any extreme jitter outlier causing a single spurious timeout at `W = 64` would cost GBN `64` retransmitted packets (`528 ms`) instead of `1` packet (`8.26 ms`).

---

### 2.4 Experiment 4: Corruption, Reordering, Duplication & ACK Loss (`5%` Each)
- **Integrity:** Every single run (`12 / 12`) delivered the exact 256 KiB file (`SHA-256 PASS`).
- **Measured Comparison (`plots/exp4_impairments.png`):**

| Impairment (`5%`) | SnW Goodput / Overhead | GBN (`W=16`) Goodput / Overhead | SR (`W=16`) Goodput / Overhead |
| :--- | :---: | :---: | :---: |
| **1. Corruption** | `116.7 kbps` (`12.33%`) | `373.4 kbps` (`43.86%`) | **`524.2 kbps`** (`11.72%`) |
| **2. Reordering** | `118.1 kbps` (`11.11%`) | `346.3 kbps` (`44.83%`) | **`857.7 kbps` (`0.00%`)** |
| **3. Duplication** | `135.5 kbps` (`1.92%`) | **`918.4 kbps` (`0.00%`)** | **`897.7 kbps`** (`0.78%`) |
| **4. ACK Loss** | `122.7 kbps` (`10.80%`) | **`953.4 kbps` (`0.00%`)** | `516.8 kbps` (`6.23%`) |

- **Why Protocol Costs Differ:**
  1. **Corruption (`5%` both directions):** Caught 100% by our custom IEEE 802.3 CRC-32 (`DROP_CRC`). Forward corruption triggers expensive full-window rollbacks in **GBN (`43.86%` overhead)**, whereas **SR (`524.2 kbps`, `11.72%` overhead)** only resends corrupted packets (`~5%` forward + `~5%` reverse individual ACK corruptions).
  2. **Reordering (`5%` both directions):** **Selective Repeat (`857.7 kbps`, `0.00%` overhead)** buffers `n+1` in `g_sr_window[]` and flushes both as soon as held-back packet `n` arrives `8.26 ms` later—zero retransmissions! **GBN (`346.3 kbps`, `44.83%` overhead)** discards out-of-order `n+1` and rolls back the window, while **SnW (`118.1 kbps`)** waits for a timeout whenever its single packet sits on the reorder hold shelf.
  3. **Duplication (`5%` both directions):** Handled with near-zero retransmission overhead by both **GBN (`918.4 kbps`)** and **SR (`897.7 kbps`)**, costing only ~5% extra link serialization slots in the Emulator.
  4. **ACK Loss (`5%`):** **Go-Back-N (`953.4 kbps`, `0.00%` overhead)** beats **SR (`516.8 kbps`, `6.23%` overhead)** because GBN uses **cumulative ACKs**—when `ACK(n)` drops, `ACK(n+1)` arriving `8.26 ms` later acknowledges packet `n` for free! Because SR uses **individual ACKs**, `ACK(n+1)` cannot cover `n`, forcing a timeout retransmission of `n`.

---

### 2.5 Experiment 5: Sequence-Number Space Window Limits (`k = 3` and `k = 4`, Every Window Tested)
- **Mathematical Derivation:**
  - **Go-Back-N:** Receiver accepts 1 sequence number (`expected_seq`), so `W + 1 <= 2^k`, giving **`W_max = 2^k - 1`** (`7` for `k = 3`; `15` for `k = 4`).
  - **Selective Repeat:** Both sender and receiver maintain windows of size `W`, so `W + W <= 2^k`, giving **`W_max = 2^(k-1)`** (`4` for `k = 3`; `8` for `k = 4`).
- **Exhaustive Experimental Verification (`38` runs across every integer `W = 1 .. W_max + 1`, `plots/exp5_seq_limits.png`):**
  - **`k = 3` (`2^3 = 8`):**
    - **GBN:** Every `W` in `{1, 2, 3, 4, 5, 6, 7}` -> **`SHA-256 PASS`**; `W = 8` -> **`SHA-256 FAIL`**.
    - **SR:** Every `W` in `{1, 2, 3, 4}` -> **`SHA-256 PASS`**; `W = 5` -> **`SHA-256 FAIL`**.
  - **`k = 4` (`2^4 = 16`):**
    - **GBN:** Every `W` in `{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}` -> **`SHA-256 PASS`**; `W = 16` -> **`SHA-256 FAIL`**.
    - **SR:** Every `W` in `{1, 2, 3, 4, 5, 6, 7, 8}` -> **`SHA-256 PASS`**; `W = 9` -> **`SHA-256 FAIL`**.

---

## 3. Failure Conditions & Design Limitations

1. **Sequence-Number Wrap-Around (`W > W_max`):** Demonstrated deterministically in Experiment 5; avoided in normal operation by enforcing `W <= 2^k - 1` (GBN) and `W <= 2^(k-1)` (SR).
2. **Residual Multi-Bit CRC Collision Probability:** IEEE 802.3 CRC-32 catches all 1-bit, 2-bit, odd-bit, and `<= 32`-bit burst errors, leaves a small probability of uncatched errors.
3. **Total Blackout at Teardown:** `PKT_FIN` retries up to `15` times before logging `FIN_GIVEUP` and closing cleanly.
4. **Connection disruption**: If the connection gets disrupted,receiver will not close until hitting CTRL+C.

---

## 4. Division of Work Among Team Members


- **Student 1 ([Mehmet Efe Pelit 150240416]):** Two port full duplex emulator,per pipe PRNG,sender.c,emulator.c and reports.
- **Student 2 ([Tuna Ünlü 150240408]):** RFC 6298 Karn's algorithm implementation,initial library and crc functions,python log analyzer and plotter,receiver.c.

---

## 5. AI Use Statement

Gemini was used to help with the C libraries, format the report,turn python graphs into tables for the experiments,python codes, and debugging ,Help on Parsing and file operation codes.
