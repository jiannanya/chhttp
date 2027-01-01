#!/usr/bin/env python3
"""Alternate two equally configured benchmark builds and report medians."""

import argparse
import itertools
import json
import re
import statistics
import subprocess
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--rounds", type=int, default=5)
    parser.add_argument("--scale", type=int, default=2)
    parser.add_argument("--idle-scale", type=int, default=0,
                        help="Also compare resident memory with N x 64 idle TCP pairs")
    parser.add_argument("--baseline-control", action="store_true",
                        help="Run the baseline twice per round to measure baseline spread")
    parser.add_argument("--cases", nargs="+", default=[
        "parse", "chunked", "encoding", "url-decode", "sse", "websocket", "streaming",
        "keep-alive", "8-conn", "64-conn", "static", "echo", "routing", "multipart",
        "form-read", "query-fields", "url-resolve", "url-encode", "body-writers",
        "parameter-routes", "ws-messages", "ws-matrix", "ws-rtt", "small-file",
        "event-wire", "query-wire"])
    parser.add_argument("--output", type=Path, help="Save all measurements and raw output as JSON")
    args = parser.parse_args()
    if args.rounds < 1 or args.scale < 1:
        parser.error("rounds and scale must be positive")
    if args.idle_scale < 0:
        parser.error("idle scale must be non-negative")
    pattern = re.compile(
        r"^(.*?)\s+(\d+) ops/s\s+wall\s+([\d.]+) us\s+"
        r"user\s+([\d.]+) us\s+sys\s+([\d.]+) us$", re.MULTILINE)
    records = []
    builds = [("baseline", args.baseline), ("candidate", args.candidate)]
    if args.baseline_control:
        builds.append(("control", args.baseline))
    orders = list(itertools.permutations(builds))
    for case in args.cases:
        expected_names = None
        # Warm both executables before collecting results for this workload.
        for executable in (args.baseline, args.candidate):
            subprocess.run([str(executable.resolve()), "1", case],
                           check=True, capture_output=True, text=True, timeout=300)
        for index in range(args.rounds):
            order = orders[index % len(orders)]
            for label, executable in order:
                result = subprocess.run(
                    [str(executable.resolve()), str(args.scale), case],
                    check=True, capture_output=True, text=True, timeout=300)
                matches = pattern.findall(result.stdout)
                if not matches:
                    raise RuntimeError(f"No measurements for {case}: {result.stdout}")
                names = [row[0].strip() for row in matches]
                if expected_names is None:
                    expected_names = names
                elif names != expected_names:
                    raise RuntimeError(f"Measurements changed for {case}: expected {expected_names}, got {names}")
                for name, ops, wall, user, system in matches:
                    records.append(dict(case=case, round=index, build=label, name=name.strip(),
                                        ops=float(ops), wall=float(wall), user=float(user),
                                        system=float(system), stdout=result.stdout))
            print(f"{case}: {index + 1}/{args.rounds}", flush=True)
        if args.output:
            # Keep earlier completed cases intact even if a later save fails
            # (for example, because the filesystem runs out of space).
            temporary = None
            try:
                with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", delete=False,
                                                 dir=args.output.resolve().parent) as output:
                    temporary = Path(output.name)
                    json.dump(records, output, indent=2)
                    output.write("\n")
                temporary.replace(args.output)
            finally:
                if temporary is not None:
                    temporary.unlink(missing_ok=True)
    control_columns = " Paired throughput | Baseline spread |" if args.baseline_control else ""
    print("\n| Case | Baseline ops/s | Candidate ops/s | Throughput | User CPU |" + control_columns)
    print("|---|---:|---:|---:|---:|" + ("---:|---:|" if args.baseline_control else ""))
    printed = set()
    for record in records:
        case, name = record["case"], record["name"]
        if name in printed:
            continue
        printed.add(name)
        medians = {}
        measurements = {}
        for build in ("baseline", "candidate"):
            matching = [row for row in records if row["case"] == case and
                        row["name"] == name and row["build"] == build]
            measurements[build] = [row["ops"] for row in matching]
            medians[build] = {metric: statistics.median(record[metric] for record in matching)
                              for metric in ("ops", "user")}
        old, new = medians["baseline"], medians["candidate"]
        cpu = f"{(new['user'] / old['user'] - 1) * 100:+.1f}%" if old["user"] else "n/a"
        control = ""
        if args.baseline_control:
            repeated = [row["ops"] for row in records if row["case"] == case and
                        row["name"] == name and row["build"] == "control"]
            pairs = [(first + second) / 2 for first, second in zip(measurements["baseline"], repeated)]
            change = statistics.median(candidate / reference - 1 for candidate, reference in
                                       zip(measurements["candidate"], pairs))
            spread = statistics.median(abs(first - second) / reference for first, second, reference in
                                       zip(measurements["baseline"], repeated, pairs))
            control = f" {change * 100:+.1f}% | {spread * 100:.1f}% |"
        print(f"| {name} | {old['ops']:.0f} | {new['ops']:.0f} | "
              f"{(new['ops'] / old['ops'] - 1) * 100:+.1f}% | {cpu} |{control}")

    if args.idle_scale:
        compare_idle(orders, args.rounds, args.idle_scale)


def compare_idle(orders, rounds, scale):
    # Both ends live in this process. Compare the whole idle resident set,
    # including the loop itself, even on platforms without heap statistics.
    samples = {"baseline": [], "candidate": [], "control": []}
    for index in range(rounds):
        for label, executable in orders[index % len(orders)]:
            result = subprocess.run([str(executable.resolve()), str(scale), "memory-idle"],
                                    check=True, capture_output=True, text=True, timeout=300)
            match = re.search(r"^\s+all idle\s+([\d.]+) MiB", result.stdout, re.MULTILINE)
            if not match or float(match[1]) <= 0:
                raise RuntimeError(f"No idle resident measurement: {result.stdout}")
            samples[label].append(float(match[1]))
    old = statistics.median(samples["baseline"] + samples["control"])
    new = statistics.median(samples["candidate"])
    print("\n| Case | Baseline MiB | Candidate MiB | Change |")
    print("|---|---:|---:|---:|")
    print(f"| Idle RSS ({64 * scale} pairs) | {old:.2f} | {new:.2f} | {(new / old - 1)*100:+.1f}% |")


if __name__ == "__main__":
    main()
