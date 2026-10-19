#!/usr/bin/env python3
"""Runs the MiniFS benchmark matrix and records the results (MFS-068/069).

Every workload runs in its own process (so peak memory is per workload), REPEATS times.
Only runs that the benchmark itself marks valid (no errors, verification passed) are used
for the figures; any invalid or failed run is listed prominently and makes this script
exit non-zero. Nothing here estimates, defaults or fills in a number: every figure in the
output files is aggregated from the JSON the benchmark binary printed.

usage: scripts/run_benchmarks.py [--binary build-release/bench] [--repeats 3] [--quick]
                                 [--only SUBSTRING] [--out-dir benchmarks/results] [--no-write]
Stdlib only.
"""
import argparse
import datetime
import json
import os
import platform
import socket
import statistics
import subprocess
import sys
import time

# (label, benchmark arguments). Sizes are chosen so each run lasts long enough to measure
# (hundreds of ms or more) but the whole matrix stays within a few minutes.
MATRIX = [
    ("fs_create",                 ["--workload", "fs_create"]),
    ("fs_read_random",            ["--workload", "fs_read_random"]),
    ("fs_mixed",                  ["--workload", "fs_mixed"]),
    ("srv_create",                ["--workload", "srv_create"]),
    ("srv_read_random",           ["--workload", "srv_read_random"]),
    ("srv_read_tcp",              ["--workload", "srv_read_tcp"]),
    ("srv_read_tls",              ["--workload", "srv_read_tls"]),
    ("srv_mixed",                 ["--workload", "srv_mixed"]),
    ("srv_create_durable/none",   ["--workload", "srv_create_durable", "--sync", "none", "--ops", "5000"]),
    ("srv_create_durable/fsync",  ["--workload", "srv_create_durable", "--sync", "fsync", "--ops", "3000"]),
    ("srv_create_durable/full",   ["--workload", "srv_create_durable", "--sync", "full", "--ops", "300", "--warmup", "20"]),
] + [
    (f"srv_concurrent_read/{c}",   ["--workload", "srv_concurrent_read", "--clients", str(c)]) for c in (1, 2, 4, 8)
] + [
    (f"srv_concurrent_create/{c}", ["--workload", "srv_concurrent_create", "--clients", str(c)]) for c in (1, 2, 4, 8)
] + [
    ("recovery_wal",              ["--workload", "recovery_wal"]),
    ("recovery_snapshot",         ["--workload", "recovery_snapshot"]),
    ("recovery_snapshot_plus_wal", ["--workload", "recovery_snapshot_plus_wal"]),
]

# --quick: tiny sizes, for checking that the pipeline works (NOT for publishing numbers).
QUICK_OVERRIDES = {"--ops": "300", "--warmup": "20", "--files": "300"}

GROUPS = [
    ("Direct filesystem operations (no network, no disk)", ("fs_",)),
    ("Through the protocol - memory-only server (client-observed round trips)", ("srv_create", "srv_read", "srv_mixed")),
    ("Durable writes - persistent server, by sync mode", ("srv_create_durable",)),
    ("Concurrent clients", ("srv_concurrent",)),
    ("Startup recovery", ("recovery_",)),
]


def median(xs):
    return statistics.median(xs)


def run_one(binary, args, timeout):
    t0 = time.time()
    try:
        p = subprocess.run([binary] + args, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return {"failed": f"timed out after {timeout}s"}
    result = None
    for line in p.stdout.splitlines():
        line = line.strip()
        if line.startswith("{"):
            try:
                result = json.loads(line)
            except json.JSONDecodeError:
                pass
    if result is None:
        return {"failed": f"no JSON output (exit {p.returncode}): {p.stderr.strip()[:300]}"}
    result["_exit"] = p.returncode
    result["_wall_s"] = round(time.time() - t0, 2)
    if p.returncode != 0 or not result.get("valid"):
        result["failed"] = f"run is INVALID (exit {p.returncode}): {result.get('verification', '')} errors={result.get('errors')}"
    return result


def aggregate(label, runs):
    """Figures for one workload from its repeats. Only valid runs contribute."""
    good = [r for r in runs if "failed" not in r]
    bad = [r for r in runs if "failed" in r]
    agg = {"label": label, "runs_total": len(runs), "runs_valid": len(good),
           "failures": [r["failed"] for r in bad]}
    if not good:
        return agg
    first = good[0]
    agg.update({
        "workload": first["workload"],
        "description": first["description"],
        "params": first["params"],
        "verification": first["verification"],
        "ops_per_run": first["ops"],
        "peak_rss_bytes_max": max(r["peak_rss_bytes"] for r in good),
    })
    ops = [r["ops_per_sec"] for r in good]
    agg["ops_per_sec"] = {"median": median(ops), "min": min(ops), "max": max(ops), "all": ops}
    secs = [r["seconds"] for r in good]
    agg["seconds"] = {"median": median(secs), "all": secs}
    if all("latency_us" in r for r in good):
        agg["latency_us"] = {k: {"median": median([r["latency_us"][k] for r in good]),
                                 "min": min(r["latency_us"][k] for r in good),
                                 "max": max(r["latency_us"][k] for r in good)}
                             for k in ("min", "p50", "p95", "p99", "max", "mean")}
        agg["latency_samples_per_run"] = good[0]["latency_us"]["samples"]
    metric_names = sorted({k for r in good for k in r.get("metrics", {})})
    agg["metrics"] = {k: {"median": median([r["metrics"][k] for r in good if k in r["metrics"]]),
                          "all": [r["metrics"][k] for r in good if k in r["metrics"]]} for k in metric_names}
    notes = {}
    for r in good:
        notes.update(r.get("notes", {}))
    agg["notes"] = notes
    return agg


def git_info():
    def run(*a):
        try:
            return subprocess.run(["git"] + list(a), capture_output=True, text=True, timeout=10).stdout.strip()
        except Exception:
            return ""
    sha = run("rev-parse", "HEAD")
    dirty = bool(run("status", "--porcelain", "--untracked-files=no"))
    return {"commit": sha, "uncommitted_changes": dirty}


def fmt_ops(x):
    return f"{x:,.0f}"


def fmt_us(x):
    if x >= 1000:
        return f"{x / 1000:.2f} ms"
    return f"{x:.1f} µs"


def render_markdown(doc):
    env, meta = doc["environment"], doc["meta"]
    out = []
    out.append("# MiniFS benchmark results\n")
    out.append("*Generated by `scripts/run_benchmarks.py`; every figure below is aggregated from the raw JSON in the "
               "accompanying `.json` file. Do not edit by hand.*\n")
    out.append("## Environment\n")
    out.append("| | |\n|---|---|")
    rows = [("Date (UTC)", meta["date_utc"]), ("Git commit", meta["git"]["commit"][:12] +
            (" (+ uncommitted changes)" if meta["git"]["uncommitted_changes"] else "")),
            ("Machine", meta["hostname"]), ("OS", env["os"]), ("CPU", env["cpu"] or "unknown"),
            ("Cores / RAM", f'{env["cores"]} / {env["ram_bytes"] / 2**30:.0f} GiB'), ("Compiler", env["compiler"]),
            ("Build", env["build"]), ("Clock resolution / cost per read", f'{env["timer_resolution_ns"]:.0f} ns / {env["timer_cost_ns"]:.0f} ns'),
            ("Repeats per workload", str(meta["repeats"])),
            ("Load average (1 min) before / after", f'{meta["loadavg_before"]:.2f} / {meta["loadavg_after"]:.2f}')]
    for k, v in rows:
        out.append(f"| {k} | {v} |")
    out.append("")
    if meta["quick"]:
        out.append("> **QUICK MODE: tiny sizes for pipeline checks only. These are not benchmark results.**\n")
    if doc["failures"]:
        out.append("## INVALID RUNS\n")
        out.append("These runs failed validation and are **excluded** from all figures:\n")
        for f in doc["failures"]:
            out.append(f"- `{f['label']}`: {f['reason']}")
        out.append("")
    results = {a["label"]: a for a in doc["workloads"]}
    shown = set()
    for title, prefixes in GROUPS:
        labels = [l for l in results if l.startswith(prefixes) and l not in shown]
        if not labels:
            continue
        out.append(f"## {title}\n")
        out.append("| Workload | Ops measured | Throughput (ops/s) median [min – max] | p50 | p95 | p99 | Peak RSS | Valid runs |")
        out.append("|---|---:|---:|---:|---:|---:|---:|---:|")
        for l in labels:
            a = results[l]
            shown.add(l)
            if a["runs_valid"] == 0:
                out.append(f"| `{l}` | - | **no valid run** | | | | | 0/{a['runs_total']} |")
                continue
            o = a["ops_per_sec"]
            lat = a.get("latency_us")
            p50 = fmt_us(lat["p50"]["median"]) if lat else "-"
            p95 = fmt_us(lat["p95"]["median"]) if lat else "-"
            p99 = fmt_us(lat["p99"]["median"]) if lat else "-"
            thr = f'{fmt_ops(o["median"])} [{fmt_ops(o["min"])} – {fmt_ops(o["max"])}]' if a["params"]["ops"] or "recovery" not in l else "n/a"
            if l.startswith("recovery_"):
                thr = f'{a["metrics"]["open_ms"]["median"]:.1f} ms to open'
            out.append(f'| `{l}` | {a["ops_per_run"]:,} | {thr} | {p50} | {p95} | {p99} | '
                       f'{a["peak_rss_bytes_max"] / 2**20:.0f} MiB | {a["runs_valid"]}/{a["runs_total"]} |')
        out.append("")
        for l in labels:
            a = results[l]
            if a["runs_valid"]:
                out.append(f"- `{l}`: {a['description']}. Verified: {a['verification']}.")
        extra = [(l, results[l]) for l in labels if results[l]["runs_valid"] and results[l].get("metrics")]
        for l, a in extra:
            ms = ", ".join(f"{k}={v['median']:,.1f}" for k, v in a["metrics"].items())
            out.append(f"- `{l}` metrics (median): {ms}")
        out.append("")
    # Derived scaling figures, computed from the measurements above (never typed in).
    for family in ("srv_concurrent_read", "srv_concurrent_create"):
        pts = sorted((a["params"]["clients"], a["ops_per_sec"]["median"]) for l, a in results.items()
                     if l.startswith(family + "/") and a["runs_valid"])
        if len(pts) >= 2 and pts[0][0] == 1:
            base = pts[0][1]
            out.append(f"**{family} scaling** (throughput relative to 1 client): " +
                       ", ".join(f"{c} clients = {t / base:.2f}x" for c, t in pts) + "\n")
    out.append("## Notes on reading these numbers\n")
    for n in doc["caveats"]:
        out.append(f"- {n}")
    out.append("")
    return "\n".join(out)


CAVEATS = [
    "Each figure is the median of the repeats listed; the bracketed range is the spread between repeats on this machine at the time.",
    "Per-operation latencies below a few hundred nanoseconds (the `fs_*` workloads) are within a small multiple of the clock resolution and read cost listed above, so quantisation and measurement overhead are a large share of them; the throughput column (total time over all operations) is the more reliable figure there.",
    "Latencies for `srv_*` workloads are client-observed round trips over a Unix domain socket on one machine; there is no network.",
    "Durable-write figures depend on the storage device and OS: `full` uses F_FULLFSYNC on macOS and fdatasync on Linux, `fsync` uses fsync(2), `none` never flushes (not crash-safe against power loss).",
    "Recovery runs read data written moments earlier, so the OS page cache is warm; a cold start from a spinning disk or an uncached SSD would be slower.",
    "Peak RSS is the whole benchmark process (server, clients and harness data structures together).",
    "These are single-machine, single-run-session measurements, not guarantees; results on other hardware will differ.",
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default="build-release/bench")
    ap.add_argument("--repeats", type=int, default=3)
    ap.add_argument("--quick", action="store_true", help="tiny sizes; checks the pipeline, produces no publishable numbers")
    ap.add_argument("--only", default="", help="run only labels containing this substring")
    ap.add_argument("--out-dir", default="benchmarks/results")
    ap.add_argument("--no-write", action="store_true")
    ap.add_argument("--timeout", type=int, default=900)
    args = ap.parse_args()

    if not os.access(args.binary, os.X_OK):
        print(f"error: {args.binary} not found; run `make bench-build` first", file=sys.stderr)
        return 2

    matrix = [(l, a) for l, a in MATRIX if args.only in l]
    if not matrix:
        print("error: no workload matches --only", file=sys.stderr)
        return 2

    loadavg_before = os.getloadavg()[0]
    all_runs = {}
    env = None
    failures = []
    started = datetime.datetime.now(datetime.timezone.utc)
    for label, bargs in matrix:
        runs = []
        for rep in range(args.repeats):
            a = list(bargs)
            if args.quick:
                for k, v in QUICK_OVERRIDES.items():
                    if k in a:
                        a[a.index(k) + 1] = v
                    elif not (k == "--files" and a[1] in ("fs_create", "srv_create", "srv_create_durable", "srv_concurrent_create")):
                        if not (k == "--ops" and a[1].startswith("recovery_")) and not (k == "--warmup" and "concurrent" in a[1]):
                            a += [k, v]
            r = run_one(args.binary, a, args.timeout)
            runs.append(r)
            status = "ok " if "failed" not in r else "FAIL"
            detail = (f'{r["ops_per_sec"]:>12,.0f} ops/s  {r["seconds"]:.2f}s' if "failed" not in r else r["failed"])
            print(f"[{status}] {label:<30} run {rep + 1}/{args.repeats}  {detail}", flush=True)
            if env is None and "env" in r:
                env = r["env"]
            if "failed" in r:
                failures.append({"label": label, "reason": r["failed"]})
        all_runs[label] = runs

    workloads = [aggregate(l, all_runs[l]) for l, _ in matrix]
    doc = {
        "meta": {
            "date_utc": started.strftime("%Y-%m-%dT%H:%M:%SZ"),
            "hostname": socket.gethostname(),
            "repeats": args.repeats,
            "quick": args.quick,
            "git": git_info(),
            "python": platform.python_version(),
            "loadavg_before": loadavg_before,
            "loadavg_after": os.getloadavg()[0],
            "binary": args.binary,
        },
        "environment": env or {},
        "failures": failures,
        "workloads": workloads,
        "raw_runs": all_runs,
        "caveats": CAVEATS,
    }

    md = render_markdown(doc) if env else "(no run produced output)"
    print()
    print(md)
    if not args.no_write and not args.quick:
        os.makedirs(args.out_dir, exist_ok=True)
        stamp = started.strftime("%Y%m%dT%H%M%SZ")
        host = doc["meta"]["hostname"].split(".")[0]
        base = os.path.join(args.out_dir, f"{stamp}_{host}")
        with open(base + ".json", "w") as f:
            json.dump(doc, f, indent=1)
        with open(base + ".md", "w") as f:
            f.write(md + "\n")
        print(f"recorded: {base}.json  {base}.md")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
