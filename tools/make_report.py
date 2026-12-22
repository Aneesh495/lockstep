#!/usr/bin/env python3
"""
Verification and report generation for Lockstep exchange engine.
"""

import argparse
import json
import math
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def valid_nonnegative_number(value):
    return ((type(value) is int or (type(value) is float and math.isfinite(value)))
            and value >= 0)


def verify_reports(root=ROOT):
    acc_path = root / "results/verified/ACCEPTANCE.json"
    if not acc_path.exists():
        print(f"FAIL: Missing {acc_path}", file=sys.stderr)
        return 1

    try:
        with open(acc_path, "r") as f:
            acc = json.load(f)
    except Exception as e:
        print(f"FAIL: Failed to parse {acc_path}: {e}", file=sys.stderr)
        return 1

    if acc.get("status") != "PASSED":
        print(f"FAIL: Acceptance status is not PASSED: {acc.get('status')}", file=sys.stderr)
        return 1

    perf = acc.get("performance", {})
    allocations = perf.get("hot_path_allocations")
    if type(allocations) is not int or allocations != 0:
        print("FAIL: Hot path allocations must be 0", file=sys.stderr)
        return 1

    throughput = perf.get("median_commands_per_second")
    throughput_gate = perf.get("throughput_gate_commands_per_sec")
    if (
        not valid_nonnegative_number(throughput)
        or not valid_nonnegative_number(throughput_gate)
        or throughput_gate == 0
    ):
        print("FAIL: Missing or invalid throughput evidence", file=sys.stderr)
        return 1
    if throughput < throughput_gate:
        print("FAIL: Throughput gate not met", file=sys.stderr)
        return 1

    latency = perf.get("median_p99_latency_ns")
    latency_gate = perf.get("p99_latency_gate_ns")
    if not valid_nonnegative_number(latency) or not valid_nonnegative_number(latency_gate) or latency_gate == 0:
        print("FAIL: Missing or invalid p99 latency evidence", file=sys.stderr)
        return 1
    if latency > latency_gate:
        print(f"FAIL: p99 latency gate not met ({latency} ns > {latency_gate} ns)",
              file=sys.stderr)
        return 1

    res = acc.get("resilience", {})
    mismatches = res.get("state_mismatches")
    if type(mismatches) is not int or mismatches != 0:
        print("FAIL: State mismatches must be 0", file=sys.stderr)
        return 1

    print("Lockstep acceptance verification passed:")
    print(f"  Platform:    {acc.get('platform', 'unknown')}")
    print(f"  Throughput:  {throughput:,} commands/s (gate: {throughput_gate:,})")
    print(f"  p99 Latency: {latency} ns (gate: {latency_gate} ns)")
    print(f"  Resilience:  {res.get('logical_events', 0):,} events, {res.get('recovery_scenarios', 0):,} recoveries, {res.get('state_mismatches', 0)} mismatches")
    return 0


def generate_benchmark_summary(input_dir, output_file):
    input_path = Path(input_dir) / "benchmark.json"
    if not input_path.exists():
        print(f"FAIL: {input_path} not found", file=sys.stderr)
        return 1

    with open(input_path, "r") as f:
        data = json.load(f)

    with open(output_file, "w") as f:
        json.dump(data, f, indent=2)
    print(f"Wrote benchmark summary to {output_file}")
    return 0


def main():
    parser = argparse.ArgumentParser(description="Lockstep acceptance and report generator")
    parser.add_argument("--verify", action="store_true", help="Verify acceptance evidence")
    parser.add_argument("--benchmark", type=Path, help="Benchmark output directory")
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args()

    if args.verify:
        return verify_reports(args.root)
    elif args.benchmark:
        return generate_benchmark_summary(args.benchmark, args.benchmark / "summary.json")
    else:
        parser.print_help()
        return 1


if __name__ == "__main__":
    sys.exit(main())
