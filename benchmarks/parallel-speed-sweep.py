#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Alternate multi-carrier throughput runs across worker budgets."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import statistics
import subprocess


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--executable", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--carriers", type=int, default=32)
    parser.add_argument("--sample-rate", type=int, default=48000)
    parser.add_argument("--mode", choices=("audio", "iq", "spectrum"),
                        default="audio")
    parser.add_argument("--workers", type=int, nargs="+",
                        default=[1, 2, 4, 8, 0],
                        help="Worker budgets; zero selects automatic scheduling")
    parser.add_argument("--rounds", type=int, default=7)
    parser.add_argument("--cpus", type=int, nargs="+",
                        help="Linux CPU affinity for all measured processes")
    args = parser.parse_args()
    executable = args.executable.resolve()
    if not executable.is_file():
        parser.error(f"benchmark executable not found: {executable}")
    if args.carriers < 1 or args.carriers > 32:
        parser.error("--carriers must be in 1..32")
    if args.sample_rate <= 0 or args.rounds < 1:
        parser.error("sample rate and rounds must be positive")
    if not args.workers or any(worker < 0 for worker in args.workers):
        parser.error("worker budgets must be nonnegative")
    if args.cpus:
        if not hasattr(os, "sched_setaffinity"):
            parser.error("CPU affinity is unavailable on this platform")
        os.sched_setaffinity(0, set(args.cpus))

    executable_hash = sha256(executable)
    result = {
        "executable": str(executable),
        "executable_sha256": executable_hash,
        "carriers": args.carriers,
        "sample_rate": args.sample_rate,
        "mode": args.mode,
        "rounds": args.rounds,
        "cpu_affinity": sorted(os.sched_getaffinity(0))
        if hasattr(os, "sched_getaffinity") else None,
        "runs": [],
        "complete": False,
    }
    for round_index in range(args.rounds):
        budgets = args.workers if round_index % 2 == 0 else args.workers[::-1]
        for workers in budgets:
            command = [str(executable), str(args.carriers), str(workers),
                       args.mode, str(args.sample_rate)]
            row = json.loads(subprocess.check_output(command, text=True))
            if row.get("requested_threads") != workers:
                raise RuntimeError("benchmark returned the wrong worker budget")
            if row.get("active_channels") != args.carriers:
                raise RuntimeError("benchmark did not acquire every requested channel")
            if row.get("median_wall_seconds", 0) <= 0 or \
                    row.get("median_cpu_seconds", 0) <= 0:
                raise RuntimeError("benchmark returned invalid timing")
            row["round"] = round_index
            result["runs"].append(row)

    result["summary"] = {}
    hashes = set()
    for workers in args.workers:
        rows = [row for row in result["runs"]
                if row["requested_threads"] == workers]
        hashes.update(row["output_fnv1a64"] for row in rows)
        label = "automatic" if workers == 0 else str(workers)
        result["summary"][label] = {
            "samples": len(rows),
            "resolved_threads": sorted({row["resolved_threads"]
                                         for row in rows}),
            "active_channels": sorted({row["active_channels"]
                                        for row in rows}),
            "median_wall_seconds": statistics.median(
                row["median_wall_seconds"] for row in rows),
            "median_cpu_seconds": statistics.median(
                row["median_cpu_seconds"] for row in rows),
            "median_hop_us": statistics.median(
                row["hop_median_us"] for row in rows),
            "median_p99_hop_us": statistics.median(
                row["hop_p99_us"] for row in rows),
            "median_max_hop_us": statistics.median(
                row["hop_max_us"] for row in rows),
            "deadline_misses": sum(row["deadline_misses"] for row in rows),
            "output_hashes": sorted({row["output_fnv1a64"] for row in rows}),
        }
    if len(hashes) != 1:
        raise RuntimeError("worker budgets produced different output hashes")
    result["output_fnv1a64"] = next(iter(hashes))
    if sha256(executable) != executable_hash:
        raise RuntimeError("benchmark executable changed during the run")
    result["complete"] = True
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result["summary"], indent=2))


if __name__ == "__main__":
    main()
