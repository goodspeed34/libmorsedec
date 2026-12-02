#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare per-call public snapshots from two immutable decoder builds."""
import argparse
import hashlib
import json
from pathlib import Path
import platform
import subprocess


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(executable, audio, mode):
    result = subprocess.run([str(executable), str(audio), mode], check=True,
                            capture_output=True, text=True, timeout=60)
    return json.loads(result.stdout)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, required=True,
                        help="baseline snapshot executable")
    parser.add_argument("--worktree", type=Path, required=True,
                        help="worktree snapshot executable")
    parser.add_argument("--baseline-library", type=Path)
    parser.add_argument("--worktree-library", type=Path)
    parser.add_argument("--audio-dir", type=Path, action="append", required=True,
                        help="directory of cached mono WAV inputs; order is preserved")
    parser.add_argument("--limit", type=int, default=0,
                        help="compare only the first N inputs from the listed directories")
    parser.add_argument("--mode", choices=("fixed", "variable"), default="fixed",
                        help="fixed one-hop chunks or deterministic variable chunks")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.limit < 0:
        parser.error("--limit cannot be negative")

    audio = []
    seen = set()
    for directory in args.audio_dir:
        paths = sorted(directory.glob("*.wav"))
        for path in paths:
            resolved = path.resolve()
            if resolved not in seen:
                audio.append(resolved)
                seen.add(resolved)
    if args.limit:
        audio = audio[:args.limit]
    if not audio or (args.limit and len(audio) != args.limit):
        parser.error(f"found {len(audio)} WAVs, expected {args.limit or 'at least one'}")

    executables = {"baseline": args.baseline.resolve(),
                   "worktree": args.worktree.resolve()}
    libraries = {}
    if args.baseline_library:
        libraries["baseline"] = args.baseline_library.resolve()
    if args.worktree_library:
        libraries["worktree"] = args.worktree_library.resolve()
    tracked = list(executables.values()) + list(libraries.values()) + audio
    hashes = {str(path): sha(path) for path in tracked}
    result = {"platform": platform.platform(), "mode": args.mode,
              "executables": {name: str(path) for name, path in executables.items()},
              "libraries": {name: str(path) for name, path in libraries.items()},
              "sha256": hashes, "cases": [], "complete": False}
    args.output.parent.mkdir(parents=True, exist_ok=True)
    for index, path in enumerate(audio):
        order = ("baseline", "worktree") if index % 2 == 0 else (
            "worktree", "baseline")
        rows = {name: run(executables[name], path, args.mode) for name in order}
        same = rows["baseline"] == rows["worktree"]
        result["cases"].append({"audio": str(path), "sha256": sha(path),
                                "baseline": rows["baseline"],
                                "worktree": rows["worktree"],
                                "identical": same})
        if (index + 1) % 20 == 0 or index + 1 == len(audio):
            result["summary"] = {
                "cases": index + 1,
                "identical_cases": sum(row["identical"] for row in result["cases"]),
                "mismatched_cases": sum(not row["identical"]
                                         for row in result["cases"]),
                "snapshots_baseline": sum(row["baseline"]["snapshots"]
                                          for row in result["cases"]),
                "snapshots_worktree": sum(row["worktree"]["snapshots"]
                                          for row in result["cases"])}
            args.output.write_text(json.dumps(result, indent=2) + "\n")
            print(f"{index + 1}/{len(audio)}", flush=True)

    if any(sha(path) != digest for path, digest in hashes.items()):
        raise RuntimeError("An executable, library, or WAV changed during comparison")
    result["complete"] = True
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result["summary"], indent=2))
    if result["summary"]["mismatched_cases"]:
        raise SystemExit("Snapshot mismatch; see report for per-file digests")


if __name__ == "__main__":
    main()
