# Telemetry IPC Lab

[Türkçe README](README.md)

When a consumer falls behind a stream of sensor readings, how does slowing the producer compare with evicting old readings? This lab connects two C++17 processes with an anonymous operating-system pipe and compares both policies under the same intended workload.

## Quick start

Use a C++17 compiler, CMake 3.20+, and Python 3.9+. The benchmark and integration tests use the Python standard library.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
python3 benchmark.py --binary build/telemetry_ipc --output reports/local/benchmark.json
```

On Windows with the Visual Studio CMake generator, use `python benchmark.py --binary build/Release/telemetry_ipc.exe`. Use `--profile baseline` or `--profile overload` to select one scenario. `--repeats` sets the number of trials per policy, and `--timeout` sets the per-trial limit in seconds.

## Architecture

```mermaid
flowchart LR
    subgraph P[Producer process]
        G[Sample generator] --> Q[Bounded ring buffer]
        Q --> W[Pipe writer]
    end
    W --> OS[Operating-system pipe buffer]
    OS --> C[Consumer process]
    P -. Producer counters .-> R[Python benchmark runner]
    C -. Consumer metrics .-> R
```

Python launches the processes, connects the file descriptors, and aggregates the report. Telemetry flows directly between the processes through the pipe. One producer thread generates samples and another writes to the pipe. When the pipe fills, the writer blocks and the producer’s ring buffer can fill. The Linux pipe is a byte stream. The application reassembles partial reads and rejects truncated records. [Linux pipe manual](https://man7.org/linux/man-pages/man7/pipe.7.html)

| Policy | Behavior when the producer buffer is full |
| --- | --- |
| `block` | Waits for a free slot before accepting the new record. |
| `drop-oldest` | Evicts the oldest record in the buffer and accepts the new one. Records already handed to the pipe continue in order. |

Each record is 64 bytes. The first 24 hold the little-endian sequence number, sample timestamp, and scheduled timestamp. The remaining 40 hold a deterministic synthetic payload. The consumer validates sequence, bounds, and payload. The runner checks that sequence gaps detected by the consumer match the producer’s drop count.

## Experiment design

| Profile | Records | Ring slots | Intended sample interval | Simulated service wait |
| --- | ---: | ---: | ---: | ---: |
| `baseline` | 600 | 32 | 2,000 µs | 200 µs |
| `overload` | 2,400 | 32 | 150 µs | 700 µs |

- **Completion latency.** Time from actual sampling to the end of simulated processing. p50, p95, and p99 use delivered records.
- **Schedule-to-completion p95.** Includes the time a producer under backpressure falls behind its intended schedule. Dropped records have no completion time.
- **Throughput and loss.** Throughput is deliveries per second from the producer’s start to the last completion. Loss is the fraction of generated records dropped.
- **Buffer behavior.** The report includes the high-water mark, blocked pushes, and total time spent waiting to enqueue.

The default experiment takes three trials and alternates policy order across trials. The JSON contains raw trial measurements and medians across trials. Percentiles use the nearest-rank method.

## Reference results

The table shows medians from three trials on Windows 11 x64 using Zig 0.15.2. [Raw trials and environment details](reports/windows-reference.json)

| Profile | Policy | Delivered | Loss | Records/s | Completion p95 | Schedule-to-completion p95 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| `baseline` | `block` | 600 | 0.00% | 500.4 | 0.92 ms | 1.55 ms |
| `baseline` | `drop-oldest` | 600 | 0.00% | 500.4 | 0.99 ms | 1.69 ms |
| `overload` | `block` | 2,400 | 0.00% | 813.3 | 135.58 ms | 2,454.46 ms |
| `overload` | `drop-oldest` | 386 | 83.92% | 802.8 | 100.01 ms | 100.26 ms |

Under overload, `block` delivered every record. The producer fell behind schedule, accounting for the gap between its two p95 measurements. Delivered records finished earlier with `drop-oldest`, which dropped 83.92% of records. Read latency alongside the loss rate because p95 only covers delivered records.

## Tests and repository layout

| File | Contents |
| --- | --- |
| [src/telemetry.cpp](src/telemetry.cpp) | Encoding, bounded buffer, producer, and consumer |
| [benchmark.py](benchmark.py) | Process orchestration, counter reconciliation, and JSON reporting |
| [tests/test_ipc.py](tests/test_ipc.py) | Loss, ordering, malformed frames, single-record, and closed-pipe cases |
| [CI workflow](.github/workflows/ci.yml) | Build and integration tests for Ubuntu and Windows |

## Limitations

Sleep durations are targets. Actual timing depends on OS timers, machine load, thread scheduling, and pipe capacity. The kernel pipe buffer sits downstream of the 32-slot application buffer. `drop-oldest` acts only on the latter. The experiment runs two processes on one machine with a shared monotonic clock. Results characterize the synthetic workload.

The Windows build uses a high-resolution waitable timer when supported. The Linux build uses the standard C++ sleep. [Windows timer documentation](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-createwaitabletimerexw)

## License

[MIT License](LICENSE)
