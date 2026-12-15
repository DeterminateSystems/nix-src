#!/usr/bin/env python3
"""Compare warm process startup for Nix binaries, interleaving variants in each round."""

import argparse
import csv
import random
import statistics
import subprocess
import time
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path, nargs="+", metavar="NIX")
    parser.add_argument("--runs", type=int, default=200, help="measured rounds (default: 200)")
    parser.add_argument("--warmup", type=int, default=20, help="unmeasured rounds (default: 20)")
    parser.add_argument("--csv", type=Path, help="write individual wall-clock measurements")
    args = parser.parse_args()
    if args.runs < 1 or args.warmup < 0:
        parser.error("--runs must be positive and --warmup must be nonnegative")

    commands = {
        "version": ["--version"],
        "eval": ["eval", "--offline", "--store", "dummy://", "--expr", "1"],
    }
    binaries = [binary.resolve() for binary in args.binaries]
    if len(set(binaries)) != len(binaries):
        parser.error("each binary must resolve to a distinct path")
    cases = [(binary, name) for binary in binaries for name in commands]
    samples = {case: [] for case in cases}
    order = cases.copy()
    rng = random.Random(0)
    for round_number in range(-args.warmup, args.runs):
        rng.shuffle(order)
        for binary, name in order:
            command = [binary, *commands[name]]
            start = time.perf_counter_ns()
            subprocess.run(command, stdout=subprocess.DEVNULL, check=True)
            elapsed = time.perf_counter_ns() - start
            if round_number >= 0:
                samples[binary, name].append(elapsed)

    if args.csv:
        with args.csv.open("w", newline="") as output:
            writer = csv.writer(output)
            writer.writerow(["binary", "command", "round", "elapsed_ns"])
            for (binary, name), values in samples.items():
                for round_number, elapsed in enumerate(values, start=1):
                    writer.writerow([binary, name, round_number, elapsed])

    print("median_ms\tcommand\tbinary")
    for (binary, name), values in samples.items():
        print(f"{statistics.median(values) / 1e6:.3f}\t{name}\t{binary}")


if __name__ == "__main__":
    main()
