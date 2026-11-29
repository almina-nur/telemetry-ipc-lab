"""Run the C++ telemetry processes and produce a reproducible benchmark report."""

import argparse
import json
import math
import os
import platform
import statistics
import subprocess
import sys
import time
from dataclasses import asdict, dataclass
from pathlib import Path


@dataclass(frozen=True)
class Workload:
    records: int
    capacity: int
    interval_us: int
    service_us: int


PROFILES = {
    "baseline": Workload(600, 32, 2000, 200),
    "overload": Workload(2400, 32, 150, 700),
}
POLICIES = ("block", "drop-oldest")


def require_success(process, message):
    if process.returncode != 0:
        detail = message.decode(errors="replace").strip()
        raise RuntimeError(f"{Path(process.args[0]).name} {process.args[1]} exited "
                           f"with code {process.returncode}: {detail}")


def run_once(binary, workload, policy, timeout=45):
    """Connect separate native processes with an anonymous OS pipe."""
    binary = str(Path(binary).resolve())
    deadline = time.monotonic() + timeout
    producer = subprocess.Popen(
        [binary, "produce", policy, str(workload.records), str(workload.capacity),
         str(workload.interval_us)],
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    consumer = None
    read_end = producer.stdout
    try:
        consumer = subprocess.Popen(
            [binary, "consume", str(workload.records), str(workload.service_us)],
            stdin=read_end, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        # The consumer owns its copy of the read end. The controller never reads data.
        read_end.close()
        producer.stdout = None
        output, consumer_error = consumer.communicate(timeout=max(0, deadline - time.monotonic()))
        require_success(consumer, consumer_error)
        _, producer_output = producer.communicate(timeout=max(0, deadline - time.monotonic()))
        require_success(producer, producer_output)
    finally:
        read_end.close()
        for child in (producer, consumer):
            if child is None:
                continue
            if child.poll() is None:
                child.kill()
            child.wait()
            for stream in (child.stdout, child.stderr):
                if stream is not None:
                    stream.close()

    source = json.loads(producer_output)
    sink = json.loads(output)
    generated, sent, dropped = (source[name] for name in ("generated", "sent", "dropped"))
    received = sink["received"]
    if not (generated == workload.records == sent + dropped == received + sink["missing"]
            and sent == received and dropped == sink["missing"]
            and 0 < source["buffer_high_water"] <= workload.capacity
            and (policy != "block" or dropped == 0)
            and (policy != "drop-oldest" or source["blocked_pushes"] == 0)):
        raise RuntimeError("telemetry accounting disagrees between producer and consumer")
    elapsed_ns = sink["finished_ns"] - source["start_ns"]
    if elapsed_ns <= 0:
        raise RuntimeError("monotonic timestamps are incompatible")
    return {
        "generated": generated,
        "received": received,
        "dropped": dropped,
        "drop_rate": dropped / generated,
        "elapsed_ms": elapsed_ns / 1_000_000,
        "throughput_records_s": received * 1_000_000_000 / elapsed_ns,
        "buffer_high_water": source["buffer_high_water"],
        "blocked_pushes": source["blocked_pushes"],
        "blocked_ms": source["blocked_ns"] / 1_000_000,
        "latency_p50_ms": sink["latency_p50_ns"] / 1_000_000,
        "latency_p95_ms": sink["latency_p95_ns"] / 1_000_000,
        "latency_p99_ms": sink["latency_p99_ns"] / 1_000_000,
        "schedule_to_completion_p95_ms": sink["schedule_to_completion_p95_ns"] / 1_000_000,
    }


def benchmark(binary, profile_names, repeats, timeout):
    report = {
        "schema_version": 1,
        "environment": {
            "system": platform.system(), "release": platform.release(),
            "machine": platform.machine(), "logical_cpus": os.cpu_count(),
        },
        "repeats": repeats,
        "scenarios": {},
    }
    for name in profile_names:
        workload = PROFILES[name]
        runs = {policy: [] for policy in POLICIES}
        for trial in range(repeats):
            order = POLICIES if trial % 2 == 0 else tuple(reversed(POLICIES))
            for policy in order:
                runs[policy].append(run_once(binary, workload, policy, timeout))
        report["scenarios"][name] = {
            "workload": asdict(workload),
            "policies": {
                policy: {
                    "runs": trials,
                    "median": {key: statistics.median(run[key] for run in trials) for key in trials[0]},
                }
                for policy, trials in runs.items()
            },
        }
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path, help="compiled telemetry_ipc executable")
    parser.add_argument("--profile", choices=(*PROFILES, "all"), default="all")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--timeout", type=float, default=45, help="per-run deadline in seconds")
    parser.add_argument("--output", type=Path, help="JSON report path, defaults to standard output")
    args = parser.parse_args()
    if not 1 <= args.repeats <= 30 or not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("repeats must be 1–30 and timeout must be finite and positive")
    profiles = tuple(PROFILES) if args.profile == "all" else (args.profile,)
    try:
        report = json.dumps(benchmark(args.binary, profiles, args.repeats, args.timeout),
                            indent=2, allow_nan=False) + "\n"
        if args.output is None:
            sys.stdout.write(report)
        else:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(report, encoding="utf-8")
    except (OSError, subprocess.SubprocessError, RuntimeError, ValueError) as error:
        parser.exit(1, f"benchmark: {error}\n")


if __name__ == "__main__":
    main()
