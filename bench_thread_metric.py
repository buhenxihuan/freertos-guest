#!/usr/bin/env python3
"""Run the Thread-Metric all-in-one benchmark on QEMU for N rounds.

The all-in-one binary runs all 8 Thread-Metric tests back-to-back, then
halts in a `wfi` loop and never exits QEMU on its own.  So this script
drives QEMU itself: per round it streams the guest UART output, stops
QEMU the moment the "All tests completed!" marker appears (or a hard
per-round timeout fires), parses the metrics, and aggregates them across
rounds into CSV/JSON plus optional charts.
"""

from __future__ import annotations

import argparse
import csv
import json
import re
import statistics
import subprocess
import sys
import threading
import time
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parent
DEFAULT_OUTDIR = ROOT / "tm-results"

DEFAULT_GIC = 3
DEFAULT_MEM_BASE = "0x3f880000"  # -> RAM_ORIGIN 0x40080000 (QEMU virt -kernel load addr)
DEFAULT_ROUNDS = 3
DEFAULT_TIMEOUT = 360            # per-round hard cap (one round is 8x30s ≈ 245s)

COMPLETION_MARKER = "All tests completed!"

# Canonical test order, matching tm_all_in_one.c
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

# The single headline number reported per test (used for the console table).
PRIMARY_METRIC = {
    "Basic Single Thread Processing": "Operations",
    "Cooperative Scheduling": "Total",
    "Preemptive Scheduling": "Preemptions",
    "Interrupt Processing": "Interrupts",
    "Interrupt Preemption": "Preempted interrupts",
    "Message Processing": "Messages",
    "Synchronization": "Sync operations",
    "Memory Allocation": "Alloc/dealloc cycles",
}

# 中文说明：每个测试的指标含义（值越大越好；均指 10 秒内的累计计数）
TEST_DESCRIPTIONS = {
    "Basic Single Thread Processing": {
        "zh": "基本单线程处理",
        "metric": "Operations",
        "meaning": "单任务独占 CPU 时的纯计算吞吐量——无调度、无同步、无中断开销的基准线。"
                   "值为固定时间内完成的运算次数，越大表示单线程处理越快。",
    },
    "Cooperative Scheduling": {
        "zh": "协作式调度",
        "metric": "Total",
        "meaning": "多个同优先级任务通过 taskYIELD() 主动让步互相切换的效率。"
                   "Total 为全部任务操作数之和；各 Task 数值越接近，说明时间片分配越公平。"
                   "值越大表示协作式上下文切换开销越小。",
    },
    "Preemptive Scheduling": {
        "zh": "抢占式调度",
        "metric": "Preemptions",
        "meaning": "抢占式上下文切换次数。低优先级任务释放信号量，高优先级任务被立即唤醒抢占 CPU。"
                   "值越大表示抢占切换开销越小、高优先级响应越快。",
    },
    "Interrupt Processing": {
        "zh": "中断处理",
        "metric": "Interrupts",
        "meaning": "中断处理路径吞吐。用任务阻塞在信号量上模拟中断处理"
                   "（低优先级任务触发、高优先级任务响应），值表示固定时间内处理的中断数，"
                   "越大表示中断到处理的开销越小。",
    },
    "Interrupt Preemption": {
        "zh": "中断抢占",
        "metric": "Preempted interrupts",
        "meaning": "中断处理任务被抢占调度执行的效率。结构与中断处理测试等价；"
                   "原版 Thread-Metric 用以衡量更高优先级中断嵌套抢占的开销，"
                   "此简化实现下两者数值接近属正常。",
    },
    "Message Processing": {
        "zh": "消息处理",
        "metric": "Messages",
        "meaning": "消息队列收发吞吐。一次发送 + 接收计为 1 条消息，"
                   "值越大表示队列操作开销越小。",
    },
    "Synchronization": {
        "zh": "同步",
        "metric": "Sync operations",
        "meaning": "信号量同步操作吞吐。一次获取 + 释放信号量计为 1 次同步操作，"
                   "值越大表示信号量同步开销越小。",
    },
    "Memory Allocation": {
        "zh": "内存分配",
        "metric": "Alloc/dealloc cycles",
        "meaning": "内存分配/释放吞吐。一次分配 + 释放计为 1 个周期；"
                   "本实现采用 O(1) 定长块池，因此数值极高，反映该内存池的近零开销特性。"
                   "值越大表示内存管理开销越小。",
    },
}

TEST_HEADER_RE = re.compile(r"\[(\d+)/8\]\s+(.+)")
METRIC_RE = re.compile(
    r"(Operations|Total|Preemptions|Interrupts|Preempted interrupts|"
    r"Messages|Sync operations|Alloc/dealloc cycles|Task \d+):\s+(\d+)"
)


# ──────────────────────────────────────────────────────────────────────
# Build / DTB helpers
# ──────────────────────────────────────────────────────────────────────

def run_cmd(command: list[str], *, timeout: int | None = None) -> subprocess.CompletedProcess[str]:
    print("$ " + " ".join(command), flush=True)
    return subprocess.run(
        command, cwd=ROOT, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        timeout=timeout, check=False,
    )


def ensure_dtb(gic: int, qemu: str) -> Path:
    dtb_path = ROOT / f"freertos-gicv{gic}.dtb"
    if dtb_path.exists():
        return dtb_path
    print(f"[dtb] generating {dtb_path.name} ...", flush=True)
    run_cmd([
        qemu, "-M", f"virt,gic-version={gic},dumpdtb={dtb_path}",
        "-cpu", "cortex-a72", "-nographic", "-smp", "1", "-m", "256M",
    ])
    if not dtb_path.exists():
        raise RuntimeError(f"failed to generate {dtb_path}")
    return dtb_path


def build_binary(gic: int, mem_base: str) -> Path:
    run_cmd(["make", "clean"])
    r = run_cmd(["make", "tm_all_in_one", f"GIC_VERSION={gic}", f"MEM_BASE={mem_base}"])
    if r.returncode != 0:
        raise RuntimeError(f"build failed:\n{r.stdout}")
    bin_path = ROOT / "tm_all_in_one.bin"
    if not bin_path.exists():
        raise RuntimeError("build produced no tm_all_in_one.bin")
    print("[build] tm_all_in_one.bin ready", flush=True)
    return bin_path


# ──────────────────────────────────────────────────────────────────────
# Run one round
# ──────────────────────────────────────────────────────────────────────

def run_round(round_index: int, args: argparse.Namespace,
              bin_path: Path, dtb_path: Path, outdir: Path) -> dict:
    log_path = outdir / "logs" / f"round-{round_index:03d}.log"
    command = [
        args.qemu,
        "-M", f"virt,gic-version={args.gic}",
        "-cpu", "cortex-a72",
        "-nographic",
        "-smp", "1",
        "-m", "256M",
        "-kernel", str(bin_path),
        "-dtb", str(dtb_path),
    ]

    print(f"\n[run] round {round_index}/{args.rounds} "
          f"(timeout {args.timeout}s)", flush=True)
    t0 = time.monotonic()

    proc = subprocess.Popen(
        command, cwd=ROOT,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, bufsize=1,
    )

    lines: list[str] = []
    completed = threading.Event()

    def reader() -> None:
        assert proc.stdout is not None
        for line in proc.stdout:
            lines.append(line)
            if not args.quiet:
                sys.stdout.write(line)
                sys.stdout.flush()
            if COMPLETION_MARKER in line:
                completed.set()

    th = threading.Thread(target=reader, daemon=True)
    th.start()

    # Wait until the guest signals completion, or the hard timeout fires.
    finished = completed.wait(timeout=args.timeout)
    if not finished:
        print(f"[warn] round {round_index}: no completion marker within "
              f"{args.timeout}s", flush=True)

    # The guest halts in a wfi loop after finishing, so QEMU must be
    # stopped by us rather than waited on.
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
    th.join(timeout=5)

    elapsed = time.monotonic() - t0
    output = "".join(lines)
    log_path.write_text(output, encoding="utf-8")

    result = parse_round(output, round_index)
    status = "completed" if result["completed"] else "incomplete/timeout"
    print(f"[round {round_index}] {status} — "
          f"{len(result['tests'])}/8 tests parsed, {elapsed:.1f}s", flush=True)
    return result


# ──────────────────────────────────────────────────────────────────────
# Parse + aggregate
# ──────────────────────────────────────────────────────────────────────

def parse_round(text: str, round_index: int) -> dict:
    results = {"round": round_index, "completed": False, "tests": {}}
    current: str | None = None
    data: dict = {}

    for line in text.splitlines():
        header = TEST_HEADER_RE.search(line)
        if header:
            if current and data:
                results["tests"][current] = data
            current = header.group(2).strip()
            data = {"index": int(header.group(1))}
            continue

        metric = METRIC_RE.search(line)
        if metric and current:
            data[metric.group(1)] = int(metric.group(2))
            continue

        if COMPLETION_MARKER in line:
            results["completed"] = True

    if current and data:
        results["tests"][current] = data
    return results


def aggregate(results: list[dict]) -> dict[str, dict[str, dict]]:
    bucket: dict[str, dict[str, list[int]]] = {}
    for res in results:
        for tname, tdata in res["tests"].items():
            for metric, val in tdata.items():
                if metric == "index" or not isinstance(val, (int, float)):
                    continue
                bucket.setdefault(tname, {}).setdefault(metric, []).append(val)

    stats: dict[str, dict[str, dict]] = {}
    for tname, metrics in bucket.items():
        stats[tname] = {}
        for metric, vals in metrics.items():
            stats[tname][metric] = {
                "rounds": len(vals),
                "mean": statistics.fmean(vals),
                "median": statistics.median(vals),
                "min": min(vals),
                "max": max(vals),
                "stdev": statistics.stdev(vals) if len(vals) > 1 else 0.0,
            }
    return stats


def primary_series(results: list[dict], tname: str) -> list[int | None]:
    metric = PRIMARY_METRIC.get(tname)
    if metric is None:
        return [None] * len(results)
    return [r["tests"].get(tname, {}).get(metric) for r in results]


# ──────────────────────────────────────────────────────────────────────
# Output: console, CSV, JSON, charts
# ──────────────────────────────────────────────────────────────────────

def print_summary(results: list[dict], stats: dict) -> None:
    n = len(results)
    col = 13
    print("\n" + "=" * (34 + n * col + col))
    print("Thread-Metric Benchmark Summary")
    print("=" * (34 + n * col + col))

    header = f"{'Test':<32}  " + " ".join(f"{'R'+str(i+1):>{col}}" for i in range(n)) \
             + f" {'mean':>{col}}"
    print(header)
    print("-" * len(header))
    for tname in TESTS:
        vals = primary_series(results, tname)
        cells = " ".join(
            f"{v:>{col},}" if v is not None else f"{'--':>{col}}" for v in vals
        )
        present = [v for v in vals if v is not None]
        mean = statistics.fmean(present) if present else None
        mean_s = f"{mean:>{col},.0f}" if mean is not None else f"{'--':>{col}}"
        print(f"{tname[:30]:<32}  {cells} {mean_s}")

    print("\nAggregated stats (mean / median / min / max / stdev):")
    for tname in TESTS:
        if tname not in stats:
            continue
        print(f"\n  {tname}:")
        for metric, s in stats[tname].items():
            print(f"    {metric:<22} mean={s['mean']:.0f}  median={s['median']:.0f}  "
                  f"min={s['min']}  max={s['max']}  stdev={s['stdev']:.0f}  "
                  f"(n={s['rounds']})")
    print("=" * (34 + n * col + col))


def write_guide(outdir: Path) -> None:
    """Write a Chinese explanation of each test/metric into the result dir."""
    lines = [
        "# Thread-Metric 各测试指标含义",
        "",
        "每个测试运行 10 秒，指标均为该时段内的累计计数，**值越大越好**。",
        "不同测试的数值量级差异巨大（如内存分配采用 O(1) 池），不直接可比；",
        "仅在相同硬件、相同配置下横向对比才有意义。",
        "",
        "| # | 测试（中文 / 英文） | 指标 | 含义 |",
        "|---|---|---|---|",
    ]
    for i, tname in enumerate(TESTS, 1):
        d = TEST_DESCRIPTIONS[tname]
        lines.append(f"| {i} | {d['zh']} / {tname} | {d['metric']} | {d['meaning']} |")
    lines += [
        "",
        "## 三轮统计字段说明",
        "- mean：三轮均值；median：中位数；min/max：最小/最大值；stdev：标准差（越小越稳定）。",
        "- rounds：参与统计的有效轮数。",
    ]
    (outdir / "metrics-guide.md").write_text("\n".join(lines), encoding="utf-8")


def write_outputs(results: list[dict], stats: dict, outdir: Path) -> None:
    # Per-round detail
    with (outdir / "results.csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["round", "test", "metric", "value"])
        for res in results:
            for tname, tdata in res["tests"].items():
                for metric, val in tdata.items():
                    if metric == "index":
                        continue
                    w.writerow([res["round"], tname, metric, val])

    # Aggregated summary JSON — embed Chinese metric descriptions so the
    # file is self-documenting when opened in an editor.
    payload = dict(stats)
    payload["_说明"] = {
        t: {"中文名": d["zh"], "指标": d["metric"], "含义": d["meaning"]}
        for t, d in TEST_DESCRIPTIONS.items()
    }
    with (outdir / "summary.json").open("w", encoding="utf-8") as f:
        json.dump(payload, f, indent=2, ensure_ascii=False)

    # Aggregated summary CSV
    with (outdir / "summary.csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["test", "metric", "rounds", "mean", "median", "min", "max", "stdev"])
        for tname in TESTS:
            for metric, s in stats.get(tname, {}).items():
                w.writerow([tname, metric, s["rounds"],
                            f"{s['mean']:.1f}", f"{s['median']:.1f}",
                            s["min"], s["max"], f"{s['stdev']:.1f}"])


def plot_results(results: list[dict], stats: dict, outdir: Path) -> None:
    try:
        import matplotlib.pyplot as plt
    except ImportError:
        print("[plot] skipped: matplotlib not installed", flush=True)
        return

    short = [t.split()[0] for t in TESTS]

    # Bar chart of primary-metric means with stdev error bars.
    means, sds = [], []
    for tname in TESTS:
        s = stats.get(tname, {}).get(PRIMARY_METRIC.get(tname, ""))
        if s:
            means.append(s["mean"])
            sds.append(s["stdev"])
        else:
            means.append(0)
            sds.append(0)

    fig, ax = plt.subplots(figsize=(12, 6))
    x = range(len(TESTS))
    ax.bar(x, means, yerr=sds, capsize=5, alpha=0.75, color="steelblue")
    ax.set_xticks(x)
    ax.set_xticklabels(short, rotation=45, ha="right")
    ax.set_ylabel("Operations / cycles")
    ax.set_title("Thread-Metric Benchmark (mean across rounds)")
    ax.grid(True, axis="y", alpha=0.3)
    for xi, m in zip(x, means):
        ax.text(xi, m, f"{m:,.0f}", ha="center", va="bottom", fontsize=8)
    fig.tight_layout()
    fig.savefig(outdir / "tm-benchmark-bar.png", dpi=160)
    plt.close(fig)
    print(f"[plot] wrote {outdir / 'tm-benchmark-bar.png'}", flush=True)

    # Per-round progression (only meaningful with >1 round).
    if len(results) > 1:
        fig, axes = plt.subplots(2, 4, figsize=(16, 8))
        axes = axes.flatten()
        for idx, tname in enumerate(TESTS):
            vals = primary_series(results, tname)
            present = [(i + 1, v) for i, v in enumerate(vals) if v is not None]
            if present:
                xs, ys = zip(*present)
                axes[idx].plot(xs, ys, marker="o", linewidth=2)
            axes[idx].set_title(short[idx], fontsize=10)
            axes[idx].set_xlabel("Round")
            axes[idx].grid(True, alpha=0.3)
        fig.suptitle("Thread-Metric Benchmark Progression", fontsize=14)
        fig.tight_layout()
        fig.savefig(outdir / "tm-benchmark-lines.png", dpi=160)
        plt.close(fig)
        print(f"[plot] wrote {outdir / 'tm-benchmark-lines.png'}", flush=True)


# ──────────────────────────────────────────────────────────────────────
# CLI
# ──────────────────────────────────────────────────────────────────────

def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("-n", "--rounds", type=int, default=DEFAULT_ROUNDS,
                   help=f"number of rounds (default: {DEFAULT_ROUNDS})")
    p.add_argument("--timeout", type=int, default=DEFAULT_TIMEOUT,
                   help=f"per-round hard timeout in seconds (default: {DEFAULT_TIMEOUT})")
    p.add_argument("--gic", type=int, choices=[2, 3], default=DEFAULT_GIC,
                   help=f"GIC version (default: v{DEFAULT_GIC})")
    p.add_argument("--mem-base", default=DEFAULT_MEM_BASE,
                   help="MEM_BASE passed to make (default matches QEMU load addr)")
    p.add_argument("--qemu", default="qemu-system-aarch64", help="QEMU executable")
    p.add_argument("-o", "--outdir", type=Path, default=None, help="output directory")
    p.add_argument("--skip-build", action="store_true", help="reuse existing tm_all_in_one.bin")
    p.add_argument("--no-plot", action="store_true", help="skip matplotlib charts")
    p.add_argument("--quiet", action="store_true", help="don't echo guest UART to console")
    return p.parse_args()


def main() -> int:
    args = parse_args()
    if args.rounds <= 0:
        print("rounds must be positive", file=sys.stderr)
        return 2

    timestamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    outdir = args.outdir or DEFAULT_OUTDIR / f"gicv{args.gic}-{timestamp}"
    (outdir / "logs").mkdir(parents=True, exist_ok=True)

    print("Thread-Metric Benchmark Runner")
    print(f"  GIC:     v{args.gic}")
    print(f"  Rounds:  {args.rounds}")
    print(f"  Timeout: {args.timeout}s per round")
    print(f"  Output:  {outdir}")
    print()

    try:
        dtb_path = ensure_dtb(args.gic, args.qemu)
        bin_path = (build_binary(args.gic, args.mem_base)
                    if not args.skip_build else ROOT / "tm_all_in_one.bin")
        if not bin_path.exists():
            raise RuntimeError(f"{bin_path} not found (build it or drop --skip-build)")
    except RuntimeError as e:
        print(f"[error] {e}", file=sys.stderr)
        return 1

    results: list[dict] = []
    for r in range(1, args.rounds + 1):
        try:
            results.append(run_round(r, args, bin_path, dtb_path, outdir))
        except FileNotFoundError as e:
            print(f"[error] cannot start QEMU: {e}", file=sys.stderr)
            return 1

    stats = aggregate(results)
    write_outputs(results, stats, outdir)
    write_guide(outdir)
    if not args.no_plot:
        plot_results(results, stats, outdir)
    print_summary(results, stats)

    print(f"\nResults saved to: {outdir}")
    print("  - results.csv      per-round raw metrics")
    print("  - summary.csv      aggregated stats")
    print("  - summary.json     machine-readable stats (含中文指标说明)")
    print("  - metrics-guide.md 各测试指标含义说明（中文）")
    print("  - logs/            full UART log per round")
    if not args.no_plot:
        print("  - tm-benchmark-bar.png   mean per test")
        if args.rounds > 1:
            print("  - tm-benchmark-lines.png per-round progression")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
