#!/usr/bin/env python3
"""Run and summarize Thread-Metric all-in-one benchmark on QEMU."""

from __future__ import annotations

import argparse
import csv
import json
import re
import shutil
import statistics
import subprocess
import sys
from datetime import datetime
from pathlib import Path


ROOT = Path(__file__).resolve().parent
DEFAULT_OUTDIR = ROOT / "tm-results"

# Default configuration - must match Makefile
DEFAULT_GIC_VERSION = 3
DEFAULT_MEM_BASE = "0x3f880000"  # Results in RAM_ORIGIN=0x40000000

# Test configuration
TESTS = [
    "Basic Single Thread Processing",
    "Cooperative Scheduling",
    "Preemptive Scheduling",
    "Interrupt Processing",
    "Interrupt Preemption",
    "Message Processing",
    "Synchronization",
    "Memory Allocation",
]

# Regex patterns for parsing output
TEST_HEADER_RE = re.compile(r"\[(\d+)/8\]\s+(.+)")
OPERATIONS_RE = re.compile(r"(Operations|Task \d+|Total|Preemptions|Interrupts|Messages|Sync operations|Alloc/dealloc cycles):\s+(\d+)")
SUMMARY_RE = re.compile(r"All tests completed!")


def run_command(command: list[str], *, timeout: int | None = None) -> subprocess.CompletedProcess[str]:
    print("$ " + " ".join(command), flush=True)
    return subprocess.run(
        command,
        cwd=ROOT,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=timeout,
        check=False,
    )


def build_binary(gic_version: int = DEFAULT_GIC_VERSION, mem_base: str = DEFAULT_MEM_BASE) -> None:
    """Build tm_all_in_one.bin"""
    result = run_command(["make", "clean"])
    if result.returncode != 0:
        raise RuntimeError(result.stdout)

    result = run_command(["make", "tm_all_in_one", f"GIC_VERSION={gic_version}", f"MEM_BASE={mem_base}"])
    if result.returncode != 0:
        raise RuntimeError(result.stdout)

    print(f"[build] tm_all_in_one.bin built successfully (GICv{gic_version})", flush=True)


def parse_log(text: str, round_index: int) -> dict[str, any]:
    """Parse Thread-Metric all-in-one output"""
    results = {
        "round": round_index,
        "tests": {},
        "raw_output": text,
    }

    current_test = None
    test_data = {}

    for line in text.splitlines():
        # Check for test header
        header_match = TEST_HEADER_RE.search(line)
        if header_match:
            # Save previous test data
            if current_test and test_data:
                results["tests"][current_test] = test_data

            test_num = int(header_match.group(1))
            current_test = header_match.group(2).strip()
            test_data = {"test_num": test_num}
            continue

        # Check for operation counts
        ops_match = OPERATIONS_RE.search(line)
        if ops_match and current_test:
            metric_name = ops_match.group(1).strip()
            count = int(ops_match.group(2))
            test_data[metric_name] = count
            continue

        # Check for completion
        if SUMMARY_RE.search(line):
            results["completed"] = True

    # Save last test
    if current_test and test_data:
        results["tests"][current_test] = test_data

    return results


def run_round(round_index: int, args: argparse.Namespace, outdir: Path) -> dict[str, any]:
    """Run a single round of the benchmark"""
    log_path = outdir / "logs" / f"round-{round_index:03d}.log"
    dtb_path = ROOT / f"freertos-gicv{args.gic}.dtb"

    # Ensure DTB exists
    if not dtb_path.exists():
        print(f"[info] generating {dtb_path.name}...", flush=True)
        ensure_dtb(dtb_path, args.qemu, args.gic)

    command = [
        args.qemu,
        "-M",
        f"virt,gic-version={args.gic}",
        "-cpu",
        "cortex-a72",
        "-nographic",
        "-smp",
        "1",
        "-m",
        "256M",
        "-kernel",
        str(ROOT / "tm_all_in_one.bin"),
        "-dtb",
        str(dtb_path),
    ]

    print(f"[run] round {round_index}/{args.rounds}", flush=True)
    result = subprocess.run(
        command,
        cwd=ROOT,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=args.timeout,
        check=False,
    )
    log_path.write_text(result.stdout, encoding="utf-8")

    if result.returncode != 0:
        print(f"[warn] round {round_index}: qemu exited with {result.returncode}", flush=True)

    return parse_log(result.stdout, round_index)


def ensure_dtb(dtb_path: Path, qemu: str, gic_version: int) -> None:
    """Generate DTB if it doesn't exist"""
    if dtb_path.exists():
        return

    result = run_command(
        [
            qemu,
            "-M",
            f"virt,gic-version={gic_version},dumpdtb={dtb_path}",
            "-cpu",
            "cortex-a72",
            "-nographic",
            "-smp",
            "1",
            "-m",
            "256M",
        ]
    )
    if not dtb_path.exists():
        raise RuntimeError(f"failed to generate {dtb_path}:\n{result.stdout}")


def write_results(all_results: list[dict], outdir: Path) -> dict[str, dict]:
    """Write results to CSV and JSON"""

    # Write detailed CSV
    csv_path = outdir / "results.csv"
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        writer = csv.writer(f)
        writer.writerow(["round", "test", "metric", "value"])

        for result in all_results:
            round_num = result["round"]
            for test_name, test_data in result["tests"].items():
                for metric, value in test_data.items():
                    if metric != "test_num":
                        writer.writerow([round_num, test_name, metric, value])

    # Calculate statistics per test
    stats = {}
    for test_name in TESTS:
        test_stats = {}

        # Collect all metrics for this test across rounds
        metrics_data = {}
        for result in all_results:
            if test_name in result["tests"]:
                test_data = result["tests"][test_name]
                for metric, value in test_data.items():
                    if metric != "test_num" and isinstance(value, (int, float)):
                        if metric not in metrics_data:
                            metrics_data[metric] = []
                        metrics_data[metric].append(value)

        # Calculate statistics for each metric
        for metric, values in metrics_data.items():
            if values:
                test_stats[metric] = {
                    "rounds": len(values),
                    "mean": statistics.fmean(values),
                    "median": statistics.median(values),
                    "min": min(values),
                    "max": max(values),
                    "stdev": statistics.stdev(values) if len(values) > 1 else 0.0,
                }

        stats[test_name] = test_stats

    # Write summary JSON
    json_path = outdir / "summary.json"
    with json_path.open("w", encoding="utf-8") as f:
        json.dump(stats, f, indent=2)

    # Write summary CSV
    summary_csv_path = outdir / "summary.csv"
    with summary_csv_path.open("w", newline="", encoding="utf-8") as f:
        writer = csv.writer(f)
        writer.writerow(["test", "metric", "rounds", "mean", "median", "min", "max", "stdev"])

        for test_name, test_stats in stats.items():
            for metric, metric_stats in test_stats.items():
                writer.writerow([
                    test_name,
                    metric,
                    metric_stats["rounds"],
                    f"{metric_stats['mean']:.1f}",
                    f"{metric_stats['median']:.1f}",
                    metric_stats["min"],
                    metric_stats["max"],
                    f"{metric_stats['stdev']:.1f}",
                ])

    return stats


def plot_results(all_results: list[dict], outdir: Path) -> None:
    """Generate plots"""
    try:
        import matplotlib.pyplot as plt
    except ImportError:
        print("[plot] skipped: matplotlib is not installed", flush=True)
        return

    # Prepare data for plotting
    test_names_short = [name.split()[0] for name in TESTS]  # Short names for x-axis

    # Collect primary metric (operations) for each test across rounds
    primary_metrics = {}
    for result in all_results:
        for test_name, test_data in result["tests"].items():
            if test_name not in primary_metrics:
                primary_metrics[test_name] = []

            # Find the primary metric (usually the first numeric one)
            for metric, value in test_data.items():
                if metric != "test_num" and isinstance(value, (int, float)):
                    primary_metrics[test_name].append(value)
                    break

    if not primary_metrics:
        print("[plot] no data to plot", flush=True)
        return

    # Plot 1: Operations per test (bar chart)
    fig, ax = plt.subplots(figsize=(12, 6))

    means = []
    stdevs = []
    labels = []
    for test_name in TESTS:
        if test_name in primary_metrics and primary_metrics[test_name]:
            means.append(statistics.mean(primary_metrics[test_name]))
            stdevs.append(statistics.stdev(primary_metrics[test_name]) if len(primary_metrics[test_name]) > 1 else 0)
            labels.append(test_name.split()[0])  # Short name

    x = range(len(labels))
    bars = ax.bar(x, means, yerr=stdevs, capsize=5, alpha=0.7, color='steelblue')

    ax.set_xlabel('Test')
    ax.set_ylabel('Operations')
    ax.set_title('Thread-Metric Benchmark Results (GICv3)')
    ax.set_xticks(x)
    ax.set_xticklabels(labels, rotation=45, ha='right')
    ax.grid(True, axis='y', alpha=0.3)

    # Add value labels on bars
    for bar, mean in zip(bars, means):
        ax.text(bar.get_x() + bar.get_width()/2., bar.get_height(),
                f'{mean:.0f}', ha='center', va='bottom', fontsize=9)

    fig.tight_layout()
    fig.savefig(outdir / "tm-benchmark-bar.png", dpi=160)
    plt.close(fig)
    print(f"[plot] wrote {outdir / 'tm-benchmark-bar.png'}", flush=True)

    # Plot 2: Box plot of operations across rounds
    fig, ax = plt.subplots(figsize=(12, 6))

    box_data = []
    box_labels = []
    for test_name in TESTS:
        if test_name in primary_metrics and primary_metrics[test_name]:
            box_data.append(primary_metrics[test_name])
            box_labels.append(test_name.split()[0])

    if box_data:
        ax.boxplot(box_data, labels=box_labels, showmeans=True)
        ax.set_xlabel('Test')
        ax.set_ylabel('Operations')
        ax.set_title('Thread-Metric Benchmark Distribution (GICv3)')
        ax.tick_params(axis='x', rotation=45)
        ax.grid(True, axis='y', alpha=0.3)

    fig.tight_layout()
    fig.savefig(outdir / "tm-benchmark-boxplot.png", dpi=160)
    plt.close(fig)
    print(f"[plot] wrote {outdir / 'tm-benchmark-boxplot.png'}", flush=True)

    # Plot 3: Line plot showing progression across rounds
    if len(all_results) > 1:
        fig, axes = plt.subplots(2, 4, figsize=(16, 8))
        axes = axes.flatten()

        for idx, test_name in enumerate(TESTS):
            if idx >= len(axes):
                break
            if test_name in primary_metrics and primary_metrics[test_name]:
                rounds = list(range(1, len(primary_metrics[test_name]) + 1))
                axes[idx].plot(rounds, primary_metrics[test_name], marker='o', linewidth=2)
                axes[idx].set_title(test_name.split()[0], fontsize=10)
                axes[idx].set_xlabel('Round')
                axes[idx].set_ylabel('Operations')
                axes[idx].grid(True, alpha=0.3)

        fig.suptitle('Thread-Metric Benchmark Progression (GICv3)', fontsize=14)
        fig.tight_layout()
        fig.savefig(outdir / "tm-benchmark-lines.png", dpi=160)
        plt.close(fig)
        print(f"[plot] wrote {outdir / 'tm-benchmark-lines.png'}", flush=True)


def print_summary(stats: dict[str, dict]) -> None:
    """Print summary to console"""
    print("\n" + "=" * 70)
    print("Thread-Metric Benchmark Summary")
    print("=" * 70)

    for test_name in TESTS:
        if test_name in stats and stats[test_name]:
            print(f"\n{test_name}:")
            for metric, metric_stats in stats[test_name].items():
                print(f"  {metric}: mean={metric_stats['mean']:.1f}, "
                      f"median={metric_stats['median']:.1f}, "
                      f"min={metric_stats['min']}, max={metric_stats['max']}")

    print("\n" + "=" * 70)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-n", "--rounds", type=int, default=3,
                        help="number of benchmark rounds (default: 3)")
    parser.add_argument("-o", "--outdir", type=Path, default=None,
                        help="output directory")
    parser.add_argument("--timeout", type=int, default=120,
                        help="timeout per round in seconds (default: 120)")
    parser.add_argument("--qemu", default="qemu-system-aarch64",
                        help="QEMU executable")
    parser.add_argument("--skip-build", action="store_true",
                        help="reuse existing tm_all_in_one.bin")
    parser.add_argument("--no-plot", action="store_true",
                        help="skip matplotlib charts")
    parser.add_argument("--gic", type=int, choices=[2, 3], default=3,
                        help="GIC version (2 or 3, default: 3)")
    return parser.parse_args()


def main() -> int:
    args = parse_args()

    if args.rounds <= 0:
        print("rounds must be positive", file=sys.stderr)
        return 2

    timestamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    outdir = args.outdir or DEFAULT_OUTDIR / f"gicv{args.gic}-{timestamp}"
    (outdir / "logs").mkdir(parents=True, exist_ok=True)

    print(f"Thread-Metric Benchmark Runner")
    print(f"GIC version: v{args.gic}")
    print(f"Rounds: {args.rounds}")
    print(f"Timeout: {args.timeout}s per round")
    print(f"Output: {outdir}")
    print("")

    # Ensure DTB exists
    dtb_path = ROOT / f"freertos-gicv{args.gic}.dtb"
    ensure_dtb(dtb_path, args.qemu, args.gic)

    # Build if needed
    if not args.skip_build:
        build_binary(args.gic)

    # Run benchmark rounds
    all_results = []
    for round_index in range(1, args.rounds + 1):
        result = run_round(round_index, args, outdir)
        all_results.append(result)

        # Print round summary
        if result.get("completed"):
            print(f"[round {round_index}] completed successfully", flush=True)
        else:
            print(f"[round {round_index}] may not have completed fully", flush=True)

    # Process results
    stats = write_results(all_results, outdir)

    if not args.no_plot:
        plot_results(all_results, outdir)

    print_summary(stats)

    print(f"\nResults saved to: {outdir}")
    print(f"  - results.csv: detailed per-round data")
    print(f"  - summary.csv: statistical summary")
    print(f"  - summary.json: machine-readable summary")
    if not args.no_plot:
        print(f"  - tm-benchmark-bar.png: bar chart")
        print(f"  - tm-benchmark-boxplot.png: box plot")
        if args.rounds > 1:
            print(f"  - tm-benchmark-lines.png: progression plot")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
