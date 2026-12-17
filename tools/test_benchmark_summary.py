"""Test the benchmark-summary CLI used by make benchmark."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

REPORT = Path(__file__).with_name("make_report.py").resolve()


class BenchmarkSummaryTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.directory = Path(temp.name)
        self.output = self.directory / "summary.json"

    def run_report(self):
        return subprocess.run(
            [sys.executable, str(REPORT), "--benchmark", str(self.directory)],
            capture_output=True, text=True,
        )

    def test_missing_bench_file_fails_even_with_an_older_summary(self):
        old = '{"previous_run":true}'
        self.output.write_text(old)
        result = self.run_report()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("benchmark.json", result.stderr)
        self.assertEqual(self.output.read_text(), old)

    def test_valid_benchmark_replaces_the_summary(self):
        data = {"scenarios": [{"operations": 15, "p99_ns": 33}]}
        (self.directory / "benchmark.json").write_text(json.dumps(data))
        self.output.write_text("{}")
        result = self.run_report()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(json.loads(self.output.read_text()), data)


class AcceptanceLatencyTest(unittest.TestCase):
    def verify_latency(self, metrics):
        report = json.loads((REPORT.parents[1] / "results/verified/ACCEPTANCE.json").read_text())
        report["performance"].pop("median_p99_latency_ns")
        report["performance"].pop("p99_latency_gate_ns")
        report["performance"].update(metrics)
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            target = root / "results/verified/ACCEPTANCE.json"
            target.parent.mkdir(parents=True)
            target.write_text(json.dumps(report))
            return subprocess.run([sys.executable, str(REPORT), "--verify", "--root", str(root)],
                                  capture_output=True, text=True)

    def test_over_gate_latency_fails_even_in_accepted_report(self):
        result = self.verify_latency({"median_p99_latency_ns": 1001, "p99_latency_gate_ns": 1000})
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("p99 latency gate not met", result.stderr)

    def test_missing_or_unusable_latency_evidence_fails(self):
        for metrics in ({},
                        {"median_p99_latency_ns": float("nan"), "p99_latency_gate_ns": 1000},
                        {"median_p99_latency_ns": 84, "p99_latency_gate_ns": False}):
            with self.subTest(metrics=metrics):
                result = self.verify_latency(metrics)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("p99 latency evidence", result.stderr)

    def test_latency_at_gate_passes(self):
        result = self.verify_latency({"median_p99_latency_ns": 1000, "p99_latency_gate_ns": 1000})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
