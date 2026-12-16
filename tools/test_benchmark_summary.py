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


if __name__ == "__main__":
    unittest.main()
