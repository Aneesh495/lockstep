# Verification

## Test categories

### Unit tests

| File | Coverage |
|------|----------|
| test_endian.cpp | Byte order conversion |
| test_crc32c.cpp | CRC32C correctness |
| test_checked_math.cpp | Overflow detection |
| test_object_pool.cpp | Pool allocation |
| test_robin_hood_map.cpp | Hash table operations |
| test_spsc_ring.cpp | Ring buffer transfer |
| test_order_book.cpp | Book operations |
| test_matching_engine.cpp | Engine behavior |
| test_risk_engine.cpp | Risk limits |
| test_codec.cpp | Protocol encoding |
| test_wal.cpp | WAL read/write |
| test_snapshot.cpp | Snapshot format |

### Property tests

| File | Properties |
|------|------------|
| test_differential.cpp | Optimized vs reference book; digest equality |

### Integration tests

| File | Coverage |
|------|----------|
| test_network.cpp | TCP/UDP, dual-feed gaps |
| test_recovery.cpp | Crash recovery paths |

### Golden tests

| File | Coverage |
|------|----------|
| test_golden.cpp | CRC32C / SHA256 check vectors |

## Resilience and durability gates

These sit beside unit tests and are required for the dual-feed / WAL story:

| Gate | Requirement |
| --- | --- |
| Fault stress | **≥100,000,000** logical events processed under fault injection |
| Fault actions | Concrete drops / dupes / reorders / corruptions / outage suppressions across required profiles |
| Recovery matrix | **≥10,000** distinct recovery scenarios (snapshot + WAL prefix / kill / truncate) |
| Mismatches | **0** public L2 digest mismatches; **0** recovered L3 state digest mismatches |

Harnesses: `bench/lockstep_fault_stress.cpp`, `bench/lockstep_crash_matrix.cpp`.
Logical events count unique intended positions on the dual-feed → arbiter →
digest path (not duplicate packets or redundant-channel copies). Profiles
include loss, duplicate, reorder, corruption, and single/both-channel gap or
outage schedules (seeded, deterministic).

Performance gates (isolated core **≥5M commands/s**, **p99 &lt;1 µs**, zero
allocs) are documented in `docs/BENCHMARKS.md` and are measured separately from
this stress path.

## Invariant checking

The diagnostic `OrderBook::checkInvariants` traverses the two price-level
arrays independently of the market-data iterator. A healthy resting book
satisfies the following structural statements:

- Every occupied level has a nonempty queue; trailing occupancy bits are zero.
- A queue visits only allocated slots, at most once across the entire book.
  Each node's previous link, side, price and price offset agree with the level.
  Every order is active, GTC and has strictly positive remaining quantity.
- The final visited node, number of nodes and wide sum of remaining quantities
  equal the stored tail, order count and level quantity.
- Lookup by the full (client, order) identity returns the same slot. An
  independent traversal of the index confirms each indexed slot was visited
  and that its stored key agrees. The queue, index and pool counts coincide.
- The highest occupied bid and lowest occupied ask are the cached extrema, and
  the book is not crossed.

The visited bitmap ensures that a repeated node, cycle or invalid slot fails
rather than creating an unbounded traversal. With L legal price levels and C
pool slots, the diagnostic uses O(C) bits of scratch storage and visits O(L+C)
level/slot/index entries, plus hash lookups (expected constant time each at the
configured load factor; worst case depends on clustering). Quantity sums use
64-bit arithmetic to avoid masking a corrupt 32-bit level total. This is an
explicit diagnostic, not part of the allocation-free matching hot path.
Free-list mechanics and sequence progression are separate test obligations.

The reference book models accepted matching operations independently using
ordered maps and FIFO queues. It is not a second implementation of the
optimized book's price grid, capacity and quantity admission checks. As with
new orders, a rejected replacement must not be applied to the reference book;
accepted replacements still execute against its own matching state. Digest
equality is a useful regression check, not a proof of collision-free equality
or of independently validated admission.

## Sanitizers

- **ASan** - overflows, UAF, leaks (`make sanitize`)
- **TSan** - data races (`make tsan`)
- **UBSan** - overflow / null / alignment (with sanitize)

## Fuzzing

| Target | Coverage |
|--------|----------|
| fuzz_frame_decoder.cpp | Frame parsing |
| fuzz_wal_decoder.cpp | WAL record parsing |
| fuzz_snapshot_decoder.cpp | Snapshot parsing |

`make fuzz-smoke`

## Commands

```bash
make test
make sanitize
make tsan
make fuzz-smoke
make benchmark
make stress          # aggregate 100M fault events + 10K recoveries
make verify
```
