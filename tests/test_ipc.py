import json
import struct
import subprocess
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from benchmark import Workload, run_once


class IntegrationTest(unittest.TestCase):
    def run_consumer(self, data):
        return subprocess.run([str(BINARY), "consume", "2", "0"], input=data,
                              capture_output=True, timeout=5)

    def test_block_preserves_every_record(self):
        result = run_once(BINARY, Workload(3200, 2, 0, 250), "block", timeout=20)
        self.assertEqual(result["received"], 3200)
        self.assertEqual(result["dropped"], 0)
        self.assertEqual(result["buffer_high_water"], 2)
        self.assertGreater(result["blocked_pushes"], 0)
        self.assertLessEqual(result["latency_p50_ms"], result["latency_p95_ms"])
        self.assertLessEqual(result["latency_p95_ms"], result["latency_p99_ms"])

    def test_drop_oldest_accounts_for_missing_frames(self):
        result = run_once(BINARY, Workload(12000, 4, 0, 250), "drop-oldest", timeout=20)
        self.assertGreater(result["received"], 0)
        self.assertGreater(result["dropped"], 0)
        self.assertEqual(result["received"] + result["dropped"], 12000)
        self.assertEqual(result["blocked_pushes"], 0)
        self.assertLessEqual(result["buffer_high_water"], 4)

    def test_truncated_frame_fails(self):
        result = self.run_consumer(b"partial")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"truncated telemetry frame", result.stderr)

    def test_duplicate_sequence_fails(self):
        frame = struct.pack("<QQQ", 0, 0, 0) + bytes(range(24, 64))
        result = self.run_consumer(frame + frame)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"out-of-order telemetry frame", result.stderr)

    def test_corrupted_payload_fails(self):
        result = self.run_consumer(bytes(64))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"invalid or out-of-order telemetry frame", result.stderr)

    def test_single_record_has_finite_metrics(self):
        result = run_once(BINARY, Workload(1, 1, 0, 0), "drop-oldest")
        self.assertEqual(result["received"], 1)
        self.assertEqual(result["latency_p50_ms"], result["latency_p99_ms"])
        self.assertLessEqual(result["latency_p95_ms"], result["schedule_to_completion_p95_ms"])
        json.dumps(result, allow_nan=False)

    def test_closed_pipe_reports_failure(self):
        with subprocess.Popen([str(BINARY), "produce", "block", "2000", "4", "0"],
                              stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE) as producer:
            producer.stdout.close()
            producer.stdout = None
            try:
                _, error = producer.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                producer.kill()
                raise
        self.assertNotEqual(producer.returncode, 0)
        self.assertIn(b"write telemetry pipe", error)

    def test_runner_enforces_a_deadline(self):
        with self.assertRaises(subprocess.TimeoutExpired):
            run_once(BINARY, Workload(100, 2, 1_000_000, 0), "block", timeout=0.2)


if __name__ == "__main__":
    BINARY = Path(sys.argv.pop(1)).resolve()
    unittest.main(verbosity=2)
