# Benchmarks

## Isolation rules (read first)

Performance benchmark claims are for the **matching core only**:

- **Included:** order book + matching engine (+ risk when the workload enables it)
- **Excluded:** TCP/UDP syscalls, kernel networking, WAL append/fsync, snapshots

Throughput and latency are **separate tests**. Never quote a latency percentile
from a bulk throughput loop, or a commands/s number from the latency harness.

## Performance gates

| Gate | Threshold | Harness notes |
| --- | --- | --- |
| Throughput | **≥5,000,000 commands/s** | Pre-generated commands; warm-up; median over repetitions |
| Latency | **p99 &lt;1,000 ns (1 µs)** | One command at a time; raw (unadjusted) p99; nearest-rank |
| Allocations | **0** heap allocs after init | `AllocationCounter` over the measured window |

Passing above the gate (e.g. ~29M ops/s median on Apple Silicon) is expected and
may be reported as an observed median, but documentation and release specifications use
the **5M+ / &lt;1 µs** thresholds.

## Throughput method

1. Pre-generate all commands
2. Warm up (≥2M operations)
3. Measure a large batch per repetition (≥10M ops when runtime allows)
4. Run ≥10 repetitions; report median commands/s

## Latency method

1. Pre-generate commands
2. Timestamp before / after each operation (steady / cycle clock)
3. Store raw samples (preallocated); ≥1M samples per repetition when gated
4. Percentiles via nearest-rank over the full sample set: p50, p95, p99, p99.9
5. Run multiple repetitions; specifications use **raw p99** (timer overhead disclosed,
   not subtracted for the gate)

## Workload mix

| Command | Percentage |
|---------|------------|
| New resting GTC | 40% |
| Cancel | 20% |
| Replace | 15% |
| Marketable limit | 15% |
| IOC | 5% |
| FOK | 5% |

Price range: 100-200 ticks. Quantity range: 10-109 lots.

## Evidence

Raw runs land under `artifacts/benchmarks/`. Verified summaries under
`results/verified/`.

```bash
make benchmark
```

## Notes

- Zero-allocation verification is part of the bench / acceptance path
- Reference-book differential checks are correctness, not throughput
- Networked or durable end-to-end paths are profiled separately and are **not**
  the 5M+/s or &lt;1 µs claims

## Installed local transport and persistence profile

This separate bounded profile invokes the installed exchange and client on a private runner, using an ephemeral TCP port and two local UDP destinations. It sends alternating synthetic add/cancel commands with one persistent client connection; each acknowledged persisted command is appended and synchronized by the real exchange. The measured interval includes client process startup, socket I/O, application work, synchronous WAL writes, and client shutdown. It excludes exchange startup, later replay, and UDP delivery confirmation. It is not a matching-core latency gate or production performance estimate.

```sh
cmake --install build --prefix /tmp/lockstep-profile
python3 tools/benchmark_loopback.py --bin-dir /tmp/lockstep-profile/bin --pairs 32 --repetitions 3
```

The harness verifies exact acknowledgment sequence, independently parses every WAL header, payload identity and CRC32C, then invokes the actual replay binary and checks record count, final empty order book, byte count and digests. A corrupted copy must fail replay. Fresh repetitions must produce the same WAL and recovered digests. CI runs a smaller two-repetition workload without any wall-clock performance threshold. Reports keep this measured scope separate from the in-process matching microbenchmark.

### Warmed pre-trade risk allocations

The assertion-enabled native `risk_allocations` test uses the same global
allocation hook as the WAL and benchmark executables. It warms four
client/instrument buckets, then executes 4,096 matched reserve/check/
release-or-mass-cancel cycles with fixed quantities and exact position-limit
controls. The preceding implementation allocated 4,096 times because it
erased every zero-exposure bucket. The candidate retains at most 64 empty
warmed buckets per client (live exposure is never capped or evicted), avoids
a second client hash lookup inside the same check, and requires zero
allocations in this particular warmed workload. Higher cardinality remains
valid; a mass cancel above the bound releases the larger map. Snapshot
recovery reconstructs live exposure, not optional warm entries. The hook
probe verifies the counter is connected; the measured scope excludes setup
and printing. Allocation counts are not elapsed latency or exchange-level
throughput, and a new or unwarmed instrument may still allocate.
