#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Alternate 32-carrier throughput runs across decoder builds and budgets."""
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
    parser.add_argument("--variant", nargs=3, action="append", required=True,
                        metavar=("LABEL", "EXECUTABLE", "WORKERS"))
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--carriers", type=int, default=32)
    parser.add_argument("--sample-rate", type=int, default=48000)
    parser.add_argument("--mode", choices=("audio", "iq", "spectrum"),
                        default="audio")
    parser.add_argument("--rounds", type=int, default=7)
    parser.add_argument("--cpus", type=int, nargs="+",
                        help="Linux CPU affinity for all measured processes")
    args = parser.parse_args()
    variants = []
    labels = set()
    for label, executable, worker_text in args.variant:
        path = Path(executable).resolve()
        try:
            workers = int(worker_text)
        except ValueError:
            parser.error(f"{label}: WORKERS must be an integer")
        if label in labels or workers < 0 or not path.is_file():
            parser.error(f"invalid or duplicate variant: {label} {path} {workers}")
        labels.add(label)
        variants.append((label, path, workers))
    if args.carriers < 1 or args.carriers > 32:
        parser.error("--carriers must be in 1..32")
    if args.sample_rate <= 0 or args.rounds < 1:
        parser.error("sample rate and rounds must be positive")
    if args.cpus:
        if not hasattr(os, "sched_setaffinity"):
            parser.error("CPU affinity is unavailable on this platform")
        os.sched_setaffinity(0, set(args.cpus))

    result = {
        "carriers": args.carriers,
        "sample_rate": args.sample_rate,
        "mode": args.mode,
        "rounds": args.rounds,
        "cpu_affinity": sorted(os.sched_getaffinity(0))
        if hasattr(os, "sched_getaffinity") else None,
        "variants": {
            label: {"executable": str(path), "sha256": sha256(path),
                   "requested_threads": workers}
            for label, path, workers in variants
        },
        "runs": [],
        "complete": False,
    }
    for round_index in range(args.rounds):
        order = variants if round_index % 2 == 0 else list(reversed(variants))
        for label, executable, workers in order:
            command = [str(executable), str(args.carriers), str(workers),
                       args.mode, str(args.sample_rate)]
            row = json.loads(subprocess.check_output(command, text=True))
            if row.get("requested_threads") != workers:
                raise RuntimeError(f"{label}: wrong worker budget in result")
            if row.get("active_channels") != args.carriers:
                raise RuntimeError(f"{label}: failed to acquire all channels")
            if row.get("median_wall_seconds", 0) <= 0 or \
                    row.get("median_cpu_seconds", 0) <= 0:
                raise RuntimeError(f"{label}: invalid timing")
            row.update(label=label, round=round_index)
            result["runs"].append(row)

    result["summary"] = {}
    for label, executable, _ in variants:
        rows = [row for row in result["runs"] if row["label"] == label]
        digests = {row["output_fnv1a64"] for row in rows}
        if len(digests) != 1:
            raise RuntimeError(f"{label}: output digest changed between runs")
        result["summary"][label] = {
            "runs": len(rows),
            "resolved_threads": sorted({row["resolved_threads"]
                                         for row in rows}),
            "active_channels": args.carriers,
            "median_wall_seconds": statistics.median(
                row["median_wall_seconds"] for row in rows),
            "median_cpu_seconds": statistics.median(
                row["median_cpu_seconds"] for row in rows),
            "median_hop_us": statistics.median(
                row["hop_median_us"] for row in rows),
            "median_p99_hop_us": statistics.median(
                row["hop_p99_us"] for row in rows),
            "deadline_misses": sum(row["deadline_misses"] for row in rows),
            "output_fnv1a64": next(iter(digests)),
        }
        if sha256(executable) != result["variants"][label]["sha256"]:
            raise RuntimeError(f"{label}: executable changed during measurement")
    result["complete"] = True
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result["summary"], indent=2))


if __name__ == "__main__":
    main()
