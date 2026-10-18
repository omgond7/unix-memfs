#!/usr/bin/env python3
"""Tests for scripts/run_benchmarks.py: aggregation, refusal to publish invalid runs, rendering.
The inputs here are synthetic on purpose - these tests check the aggregator's logic, not performance."""
import importlib.util
import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("run_benchmarks", os.path.join(HERE, "run_benchmarks.py"))
rb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rb)


def good_run(ops_per_sec, p50=10.0, rss=1 << 20, **extra):
    r = {"workload": "fs_create", "description": "d", "valid": True, "verified": True, "verification": "checked",
         "ops": 1000, "errors": 0, "seconds": 1000.0 / ops_per_sec, "ops_per_sec": ops_per_sec,
         "latency_us": {"samples": 1000, "min": 1.0, "p50": p50, "p95": p50 * 2, "p99": p50 * 3, "max": p50 * 9, "mean": p50},
         "peak_rss_bytes": rss, "params": {"ops": 1000, "clients": 1}, "metrics": {}, "notes": {},
         "env": {"os": "T", "arch": "a", "cpu": "c", "cores": 4, "ram_bytes": 8 << 30, "compiler": "cc",
                 "build": "optimised (-O2)", "timer_resolution_ns": 41, "timer_cost_ns": 20}}
    r.update(extra)
    return r


class Aggregate(unittest.TestCase):
    def test_medians_and_ranges(self):
        a = rb.aggregate("x", [good_run(100), good_run(300), good_run(200)])
        self.assertEqual(a["runs_valid"], 3)
        self.assertEqual(a["ops_per_sec"]["median"], 200)
        self.assertEqual(a["ops_per_sec"]["min"], 100)
        self.assertEqual(a["ops_per_sec"]["max"], 300)
        self.assertEqual(a["latency_us"]["p50"]["median"], 10.0)

    def test_invalid_runs_are_excluded_and_reported(self):
        bad = {"failed": "run is INVALID (exit 3): read mismatch"}
        a = rb.aggregate("x", [good_run(100), bad, good_run(300)])
        self.assertEqual(a["runs_total"], 3)
        self.assertEqual(a["runs_valid"], 2)
        self.assertEqual(a["ops_per_sec"]["median"], 200)     # computed from the two valid runs only
        self.assertEqual(a["failures"], ["run is INVALID (exit 3): read mismatch"])

    def test_no_valid_run_yields_no_figures(self):
        a = rb.aggregate("x", [{"failed": "boom"}, {"failed": "boom"}])
        self.assertEqual(a["runs_valid"], 0)
        self.assertNotIn("ops_per_sec", a)
        self.assertNotIn("latency_us", a)

    def test_metrics_are_aggregated(self):
        a = rb.aggregate("x", [good_run(1, metrics={"open_ms": 10.0}), good_run(1, metrics={"open_ms": 30.0}),
                               good_run(1, metrics={"open_ms": 20.0})])
        self.assertEqual(a["metrics"]["open_ms"]["median"], 20.0)


class Render(unittest.TestCase):
    def doc(self, workloads, failures=(), quick=False):
        return {"meta": {"date_utc": "2026-01-01T00:00:00Z", "hostname": "h", "repeats": 3, "quick": quick,
                         "git": {"commit": "a" * 40, "uncommitted_changes": False}, "loadavg_before": 1.0,
                         "loadavg_after": 1.5},
                "environment": good_run(1)["env"], "failures": list(failures), "workloads": workloads,
                "caveats": rb.CAVEATS}

    def test_table_contains_the_measured_values_only(self):
        md = rb.render_markdown(self.doc([rb.aggregate("fs_create", [good_run(123456), good_run(123456), good_run(123456)])]))
        self.assertIn("123,456", md)
        self.assertIn("`fs_create`", md)
        self.assertIn("3/3", md)
        self.assertNotIn("INVALID RUNS", md)

    def test_failures_are_shown_prominently(self):
        agg = rb.aggregate("fs_create", [{"failed": "x"}, good_run(100)])
        md = rb.render_markdown(self.doc([agg], failures=[{"label": "fs_create", "reason": "x"}]))
        self.assertIn("INVALID RUNS", md)
        self.assertIn("excluded", md)
        self.assertIn("1/2", md)

    def test_workload_with_no_valid_run_says_so(self):
        md = rb.render_markdown(self.doc([rb.aggregate("fs_create", [{"failed": "x"}])],
                                         failures=[{"label": "fs_create", "reason": "x"}]))
        self.assertIn("no valid run", md)

    def test_quick_mode_is_labelled(self):
        md = rb.render_markdown(self.doc([rb.aggregate("fs_create", [good_run(1)])], quick=True))
        self.assertIn("not benchmark results", md)

    def test_scaling_is_computed_from_the_data(self):
        ws = []
        for c, t in ((1, 100.0), (2, 150.0), (4, 300.0)):
            r = good_run(t)
            r["workload"] = "srv_concurrent_read"
            r["params"] = {"ops": 1000, "clients": c}
            ws.append(rb.aggregate(f"srv_concurrent_read/{c}", [r]))
        md = rb.render_markdown(self.doc(ws))
        self.assertIn("1 clients = 1.00x", md)
        self.assertIn("2 clients = 1.50x", md)
        self.assertIn("4 clients = 3.00x", md)


class RunOne(unittest.TestCase):
    def script(self, body):
        d = tempfile.mkdtemp()
        p = os.path.join(d, "fake_bench")
        with open(p, "w") as f:
            f.write("#!/bin/sh\n" + body + "\n")
        os.chmod(p, os.stat(p).st_mode | stat.S_IEXEC)
        return p

    def test_valid_run_is_parsed(self):
        out = json.dumps(good_run(500))
        r = rb.run_one(self.script(f"echo '{out}'"), [], 30)
        self.assertNotIn("failed", r)
        self.assertEqual(r["ops_per_sec"], 500)

    def test_nonzero_exit_marks_the_run_invalid_even_if_json_says_valid(self):
        out = json.dumps(good_run(500))
        r = rb.run_one(self.script(f"echo '{out}'; exit 3"), [], 30)
        self.assertIn("failed", r)

    def test_valid_false_in_json_marks_the_run_invalid(self):
        out = json.dumps(good_run(500, valid=False))
        r = rb.run_one(self.script(f"echo '{out}'"), [], 30)
        self.assertIn("failed", r)

    def test_missing_output_is_a_failure(self):
        r = rb.run_one(self.script("echo nothing useful; exit 0"), [], 30)
        self.assertIn("no JSON", r["failed"])

    def test_timeout_is_a_failure(self):
        r = rb.run_one(self.script("sleep 5"), [], 1)
        self.assertIn("timed out", r["failed"])


class EndToEnd(unittest.TestCase):
    def test_script_exits_nonzero_and_records_nothing_when_a_run_is_invalid(self):
        d = tempfile.mkdtemp()
        bad = json.dumps(good_run(500, valid=False))
        p = os.path.join(d, "fake_bench")
        with open(p, "w") as f:
            f.write(f"#!/bin/sh\necho '{bad}'\nexit 3\n")
        os.chmod(p, 0o755)
        out_dir = os.path.join(d, "results")
        proc = subprocess.run([sys.executable, os.path.join(HERE, "run_benchmarks.py"), "--binary", p, "--repeats", "1",
                               "--only", "fs_create", "--out-dir", out_dir], capture_output=True, text=True)
        self.assertEqual(proc.returncode, 1)
        self.assertIn("INVALID RUNS", proc.stdout)
        self.assertIn("no valid run", proc.stdout)

    def test_missing_binary_is_an_error(self):
        proc = subprocess.run([sys.executable, os.path.join(HERE, "run_benchmarks.py"), "--binary", "/nonexistent/bench"],
                              capture_output=True, text=True)
        self.assertEqual(proc.returncode, 2)


if __name__ == "__main__":
    unittest.main()
