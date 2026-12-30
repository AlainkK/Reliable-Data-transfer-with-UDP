#!/usr/bin/env python3
"""
BLG 337E - Automated Reproducible Experiment Runner (Experiments 1 - 5)

Generates the deterministic 256 KiB baseline test file (if not already present),
runs Sender + Impairment Emulator + Receiver over 127.0.0.1 for every required
configuration in Section 3.2, archives every run's logs under `logs/runs/`,
verifies SHA-256 hashes, saves raw results to JSON/Markdown, and produces all plots.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import json
import os
import random
import subprocess
import time
from typing import Dict, List

from analyze import (
    compute_run_metrics,
    generate_suite_plots,
    plot_rtt_rto_trace,
    theory_ideal_metrics,
    theory_loss_metrics,
)


BASELINE_FILE = "data/test_file_256k.bin"
BASELINE_SIZE = 262144  # Exact 256 KiB = 256 chunks of 1024 bytes


def ensure_baseline_test_file(path: str = BASELINE_FILE) -> None:
    os.makedirs(os.path.dirname(path), exist_ok=True)
    if os.path.exists(path) and os.path.getsize(path) == BASELINE_SIZE:
        with open(path, "rb") as chk:
            sample = chk.read(64)
            if sample and all(b in (48, 49) for b in sample):
                return
    rng = random.Random(20260337)
    # Generate 262,144 pure ASCII '0' and '1' characters (readable in any editor, unique per chunk)
    bits_bytes = bytes(rng.choices(b"01", k=BASELINE_SIZE))
    with open(path, "wb") as f:
        f.write(bits_bytes)
    print(f"Created deterministic 256 KiB '0'/'1' test file: {path} ({len(bits_bytes)} bytes)")


def wait_until_log_has_start(log_path: str, timeout_s: float = 3.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if os.path.exists(log_path):
            with open(log_path, "r", encoding="utf-8", errors="replace") as f:
                if "START" in f.read(512):
                    return
        time.sleep(0.015)


def execute_single_transfer(spec: Dict, slot_id: int) -> Dict:
    run_id = spec["run_id"]
    run_dir = os.path.join("logs", "runs", run_id)
    os.makedirs(run_dir, exist_ok=True)

    sender_log = os.path.join(run_dir, "sender.log")
    emu_log = os.path.join(run_dir, "emulator.log")
    recv_log = os.path.join(run_dir, "receiver.log")
    recv_out = os.path.join(run_dir, "received.bin")

    for p in (sender_log, emu_log, recv_log, recv_out):
        if os.path.exists(p):
            os.remove(p)

    # Isolated port group per worker slot so parallel runs never collide
    base_port = 18000 + slot_id * 10
    sender_local_port = base_port + 0
    emu_west_port = base_port + 1
    emu_east_port = base_port + 2
    recv_port = base_port + 3

    emu_cmd = [
        "./emulator",
        "--scenario", spec["scenario"],
        "--sender-port", str(emu_west_port),
        "--receiver-port", str(emu_east_port),
        "--target-port", str(recv_port),
        "--seed", str(spec.get("seed", 12345)),
        "--log", emu_log,
    ]
    recv_cmd = [
        "./receiver",
        "--proto", spec["proto"].lower(),
        "-w", str(spec["window_w"]),
        "-k", str(spec.get("seq_k", 7)),
        "--max-payload", str(spec.get("max_payload", 1024)),
        "--port", str(recv_port),
        "--emu-port", str(emu_east_port),
        "--out", recv_out,
        "--log", recv_log,
        "--time-wait", "200",
    ]
    sender_cmd = [
        "./sender",
        "--proto", spec["proto"].lower(),
        "-w", str(spec["window_w"]),
        "-k", str(spec.get("seq_k", 7)),
        "--max-payload", str(spec.get("max_payload", 1024)),
        "--local-port", str(sender_local_port),
        "--emu-port", str(emu_west_port),
        "--in", BASELINE_FILE,
        "--log", sender_log,
    ]

    emu_proc = subprocess.Popen(emu_cmd)
    recv_proc = subprocess.Popen(recv_cmd)
    try:
        wait_until_log_has_start(emu_log)
        wait_until_log_has_start(recv_log)

        subprocess.run(sender_cmd, check=True, timeout=600)
        recv_proc.wait(timeout=10)
    finally:
        if recv_proc.poll() is None:
            recv_proc.terminate()
            recv_proc.wait(timeout=3)
        if emu_proc.poll() is None:
            emu_proc.terminate()
            emu_proc.wait(timeout=3)

    metrics = compute_run_metrics(
        sender_log=sender_log,
        emulator_log=emu_log,
        receiver_log=recv_log,
        orig_file=BASELINE_FILE,
        recv_file=recv_out,
        link_rate_bps=1000000.0,
    )

    # Save RTT/RTO trace plots for Experiment 3 runs
    if spec["experiment"] == "exp3":
        trace_plot = os.path.join("plots", f"exp3_rtt_rto_{run_id}.png")
        plot_rtt_rto_trace(
            metrics,
            trace_plot,
            title=f"Exp 3 RTT & Adaptive RTO: {spec['proto']} W={spec['window_w']}, Delay={spec['delay_ms']}ms",
        )

    # Remove bulky received.bin copy after SHA-256 verification to keep workspace tidy
    if os.path.exists(recv_out):
        os.remove(recv_out)

    # Strip raw per-packet series before writing compact summary JSON
    compact = {k: v for k, v in metrics.items() if k not in ("rtt_series", "rto_timeline")}
    compact.update(spec)
    return compact


def build_experiment_specs() -> List[Dict]:
    specs: List[Dict] = []

    # 3.2.1 Experiment 1: Ideal Network
    specs.append({
        "run_id": "exp1_snw_w1",
        "experiment": "exp1",
        "proto": "SNW",
        "window_w": 1,
        "seq_k": 7,
        "scenario": "scenarios/baseline.cfg",
        "theory": theory_ideal_metrics(BASELINE_SIZE, 1024, 1, 1e6, 20.0),
    })
    for proto in ("GBN", "SR"):
        for w in (1, 2, 4, 8, 16, 32):
            specs.append({
                "run_id": f"exp1_{proto.lower()}_w{w}",
                "experiment": "exp1",
                "proto": proto,
                "window_w": w,
                "seq_k": 7,
                "scenario": "scenarios/baseline.cfg",
                "theory": theory_ideal_metrics(BASELINE_SIZE, 1024, w, 1e6, 20.0),
            })

    # 3.2.2 Experiment 2: Packet Loss (0%, 5%, 10%)
    loss_scenarios = [
        (0, 0.0, "scenarios/baseline.cfg"),
        (5, 0.05, "scenarios/exp2_loss_5.cfg"),
        (10, 0.10, "scenarios/exp2_loss_10.cfg"),
    ]
    for proto, w in [("SNW", 1), ("GBN", 16), ("SR", 16)]:
        for loss_pct, loss_p, sc_path in loss_scenarios:
            specs.append({
                "run_id": f"exp2_{proto.lower()}_loss{loss_pct}",
                "experiment": "exp2",
                "proto": proto,
                "window_w": w,
                "seq_k": 7,
                "loss_pct": loss_pct,
                "scenario": sc_path,
                "theory": theory_loss_metrics(proto, BASELINE_SIZE, 1024, w, 1e6, 20.0, loss_p),
            })

    # 3.2.3 Experiment 3: Propagation Delay (20, 50, 100, 200 ms with jitter = 10%)
    for delay_ms in (20, 50, 100, 200):
        sc_path = f"scenarios/exp3_delay_{delay_ms}.cfg"
        specs.append({
            "run_id": f"exp3_snw_d{delay_ms}",
            "experiment": "exp3",
            "proto": "SNW",
            "window_w": 1,
            "seq_k": 7,
            "delay_ms": delay_ms,
            "scenario": sc_path,
            "theory": theory_ideal_metrics(BASELINE_SIZE, 1024, 1, 1e6, float(delay_ms)),
        })
        for w in (16, 64):
            specs.append({
                "run_id": f"exp3_sr_w{w}_d{delay_ms}",
                "experiment": "exp3",
                "proto": "SR",
                "window_w": w,
                "seq_k": 7,
                "delay_ms": delay_ms,
                "scenario": sc_path,
                "theory": theory_ideal_metrics(BASELINE_SIZE, 1024, w, 1e6, float(delay_ms)),
            })

    # 3.2.4 Experiment 4: Corruption, Reordering, Duplication & ACK Loss (5% each)
    impairments = [
        ("corrupt_5", "scenarios/exp4_corrupt_5.cfg"),
        ("reorder_5", "scenarios/exp4_reorder_5.cfg"),
        ("dup_5", "scenarios/exp4_dup_5.cfg"),
        ("ackloss_5", "scenarios/exp4_ackloss_5.cfg"),
    ]
    for imp_tag, sc_path in impairments:
        for proto, w in [("SNW", 1), ("GBN", 16), ("SR", 16)]:
            specs.append({
                "run_id": f"exp4_{proto.lower()}_{imp_tag}",
                "experiment": "exp4",
                "proto": proto,
                "window_w": w,
                "seq_k": 7,
                "impairment_tag": imp_tag,
                "scenario": sc_path,
            })

    # 3.2.5 Experiment 5: Sequence-Number Limits (EVERY window 1..W_max plus W_max+1 for k=3 and k=4)
    # k = 3 (2^3 = 8): GBN safe for EVERY W in 1..7 (fails at W=8); SR safe for EVERY W in 1..4 (fails at W=5)
    for w in range(1, 9):  # W = 1, 2, 3, 4, 5, 6, 7 (PASS), 8 (FAIL)
        specs.append({
            "run_id": f"exp5_gbn_k3_w{w}",
            "experiment": "exp5",
            "proto": "GBN",
            "window_w": w,
            "seq_k": 3,
            "expect_pass": (w <= 7),
            "scenario": "scenarios/exp5_k3.cfg",
        })
    for w in range(1, 6):  # W = 1, 2, 3, 4 (PASS), 5 (FAIL)
        specs.append({
            "run_id": f"exp5_sr_k3_w{w}",
            "experiment": "exp5",
            "proto": "SR",
            "window_w": w,
            "seq_k": 3,
            "expect_pass": (w <= 4),
            "scenario": "scenarios/exp5_k3.cfg",
        })

    # k = 4 (2^4 = 16): GBN safe for EVERY W in 1..15 (fails at W=16); SR safe for EVERY W in 1..8 (fails at W=9)
    for w in range(1, 17):  # W = 1..15 (PASS), 16 (FAIL)
        specs.append({
            "run_id": f"exp5_gbn_k4_w{w}",
            "experiment": "exp5",
            "proto": "GBN",
            "window_w": w,
            "seq_k": 4,
            "expect_pass": (w <= 15),
            "scenario": "scenarios/exp5_k4.cfg",
        })
    for w in range(1, 10):  # W = 1..8 (PASS), 9 (FAIL)
        specs.append({
            "run_id": f"exp5_sr_k4_w{w}",
            "experiment": "exp5",
            "proto": "SR",
            "window_w": w,
            "seq_k": 4,
            "expect_pass": (w <= 8),
            "scenario": "scenarios/exp5_k4.cfg",
        })

    return specs


def write_markdown_summary(results: List[Dict], md_path: str) -> None:
    lines = [
        "# Experimental Results Summary (All 5 Experiments)",
        "",
        "| Run ID | Exp | Proto | W | k | Time (s) | Goodput (kbit/s) | Retrans Overhead | Link Util | SHA-256 Integrity |",
        "| :--- | :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |",
    ]
    for r in results:
        lines.append(
            f"| `{r['run_id']}` | {r['experiment']} | {r['proto']} | {r['window_w']} | {r['seq_k']} "
            f"| {r['completion_s']:.3f} | {r['goodput_bps']/1000.0:.1f} "
            f"| {r['retrans_overhead']*100.0:.2f}% | {r['link_utilization']*100.0:.2f}% "
            f"| {'PASS' if r['integrity_ok'] else 'FAIL (Expected in Exp5 > limit)'} |"
        )
    with open(md_path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")


def main() -> None:
    parser = argparse.ArgumentParser(description="Run BLG 337E Experiments 1-5")
    parser.add_argument("--exp", default="all", help="all, exp1, exp2, exp3, exp4, or exp5")
    parser.add_argument("--jobs", type=int, default=4, help="Parallel isolated port groups (default: 4)")
    args = parser.parse_args()

    ensure_baseline_test_file()
    all_specs = build_experiment_specs()
    if args.exp != "all":
        all_specs = [s for s in all_specs if s["experiment"] == args.exp]

    print(f"Running {len(all_specs)} transfer scenarios (jobs={args.jobs})...")
    start_wall = time.monotonic()

    ordered_results: Dict[str, Dict] = {}
    if args.jobs <= 1:
        for spec in all_specs:
            res = execute_single_transfer(spec, 0)
            ordered_results[spec["run_id"]] = res
            print(
                f"  [DONE] {spec['run_id']:<20} | time={res['completion_s']:6.2f}s | "
                f"goodput={res['goodput_bps']/1000.0:6.1f} kbps | "
                f"util={res['link_utilization']*100.0:5.1f}% | sha={'PASS' if res['integrity_ok'] else 'FAIL'}"
            )
    else:
        # Use a pool of worker slot IDs so each active run gets unique UDP ports
        slot_pool = list(range(args.jobs))
        import threading
        lock = threading.Lock()

        def task_wrapper(sp: Dict) -> Dict:
            with lock:
                slot = slot_pool.pop(0)
            try:
                return execute_single_transfer(sp, slot)
            finally:
                with lock:
                    slot_pool.append(slot)

        with ThreadPoolExecutor(max_workers=args.jobs) as ex:
            future_map = {ex.submit(task_wrapper, sp): sp for sp in all_specs}
            for fut in as_completed(future_map):
                sp = future_map[fut]
                res = fut.result()
                ordered_results[sp["run_id"]] = res
                print(
                    f"  [DONE] {sp['run_id']:<20} | time={res['completion_s']:6.2f}s | "
                    f"goodput={res['goodput_bps']/1000.0:6.1f} kbps | "
                    f"util={res['link_utilization']*100.0:5.1f}% | sha={'PASS' if res['integrity_ok'] else 'FAIL'}"
                )

    final_list = [ordered_results[s["run_id"]] for s in all_specs]
    os.makedirs("logs", exist_ok=True)
    summary_json = "logs/experiments_summary.json"
    summary_md = "logs/experiments_summary.md"

    if args.exp != "all" and os.path.exists(summary_json):
        with open(summary_json, "r", encoding="utf-8") as f:
            prev_list = json.load(f)
        merged_map = {item["run_id"]: item for item in prev_list}
        for item in final_list:
            merged_map[item["run_id"]] = item
        full_order = [s["run_id"] for s in build_experiment_specs()]
        final_list = [merged_map[rid] for rid in full_order if rid in merged_map]

    with open(summary_json, "w", encoding="utf-8") as f:
        json.dump(final_list, f, indent=2)
    write_markdown_summary(final_list, summary_md)
    generate_suite_plots(summary_json, "plots")

    # Assert integrity expectations!
    for r in final_list:
        if r["experiment"] != "exp5":
            assert r["integrity_ok"], f"Unexpected SHA-256 failure in {r['run_id']}!"
        else:
            expected = r["expect_pass"]
            assert r["integrity_ok"] == expected, (
                f"Exp 5 expectation mismatch in {r['run_id']}: got {r['integrity_ok']}, expected {expected}"
            )

    elapsed = time.monotonic() - start_wall
    print(f"\nAll {len(final_list)} runs completed & verified in {elapsed:.1f}s!")
    print(f"Summary JSON : {summary_json}")
    print(f"Summary Table: {summary_md}")
    print("Plots saved  : plots/")


if __name__ == "__main__":
    main()
