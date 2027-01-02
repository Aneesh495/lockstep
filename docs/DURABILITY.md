# Durability

## Overview

Lockstep persists commands and recovers exchange state after process death.
Combined with **dual UDP market-data feeds**, the recovery story is validated
under fault injection with target gates of **100M** stressed logical events and
**10K** recovery trials at **zero** state digest mismatches.

## Write-ahead log (WAL)

Every command is recorded in order:

- **Magic**: 0x57414C4B (`WALK`)
- **Version**: 1
- **Record**: magic, version, kind, payload length, command sequence, timestamp,
  payload, CRC32C

### Write ordering (strict durable mode)

1. Drain at most 64 queued commands, preserving their arrival order.
2. Validate admission and assign contiguous command sequences to admitted commands.
3. Append the complete admitted group to the WAL, then fsync once.
4. Only after that sync succeeds, apply each command in sequence.
5. Publish market data and acknowledge clients in the original command order.

Acknowledged commands are recoverable from durable media (subject to the
hardware limitations listed below). An empty admitted group does not sync.
A partial append or failed sync terminates the exchange before applying or
acknowledging any commands from that group. An unacknowledged complete
prefix may nevertheless be durable and can be replayed; acknowledgment is
not a promise that the remainder of a failed group never reached disk.

The matching thread remains the sole sequence owner. Grouping only changes
the write barrier; it does not reorder commands or replace the order book.
The writer prevalidates all record shapes and intra-group sequence
continuity, so malformed batch shape cannot create a partial valid prefix.
The explicit successful-sync count excludes directory fsync and final
writer close. Native tests write 64 sequential records with exactly one
successful group sync, reject invalid shape/gaps before writing, and retain
an incomplete final tail under an injected interruption. Installed TCP
acceptance also sends an independently encoded 64-command burst, checks
every ordered reply plus the exact replayed WAL/digest, and requires fewer
successful group syncs than commands. The serial and pipelined timings
are distinct local workloads, not an apples-to-apples speedup.

### Recovery

1. Find newest valid snapshot
2. Load snapshot state
3. Replay WAL from the snapshot point
4. Ignore incomplete tail record
5. Fail closed on mid-file corruption

## Snapshots

Snapshots capture instrument config, live orders in priority order, risk state,
command/event sequences, and client sequence high-water marks.

Atomic write: temp file → fsync → rename → sync parent directory.

Snapshot v4 uses a separate canonical engine-image digest over ordered instrument records,
all serialized live-order fields (including client/engine sequences and timestamps),
engine sequences, virtual clock, match counter and halt state. Internal pool links are
rebuilt rather than hashed. The existing matching-state diagnostic remains unchanged;
v2 and v3 snapshots are checked using their original digest schemes before restoration.
Risk-state validation and the outer file CRC remain separate checks. These deterministic
checksums detect inconsistent records, not adversarial authentication or cryptographic integrity.

## Dual-feed UDP and WAL together

Production-shaped path:

```
UDP Feed A ─┐
            ├─► fault proxy (tests) ─► arbiter ─► digest / subscriber state
UDP Feed B ─┘
Commands ─► WAL ─► matching engine ─► snapshots
```

- Dual feeds heal single-channel loss and detect gaps via sequences
- WAL + snapshots rebuild engine state after kills and truncated writes
- Stress harness injects loss / duplicate / reorder / corruption / outages
- Crash matrix walks prefix truncations, mid-snapshot kills, and replay points

### Durability verification gates

| Metric | Gate |
| --- | --- |
| Logical events under faults | **100M** |
| Distinct recovery scenarios | **10K** |
| L2 / L3 digest mismatches | **0** |

See `docs/VERIFICATION.md` for counting rules and harness names.

## Tested scenarios

| Scenario | Result |
|----------|--------|
| Clean shutdown | Full recovery |
| Kill during WAL write | Last complete record recovered |
| Kill after fsync | Full recovery |
| Kill during snapshot | Previous snapshot used |
| WAL corruption at tail | Tail ignored |
| WAL corruption mid-file | Recovery fails closed |
| Single UDP channel outage | Heal via alternate feed |
| Fault-injected dual-feed stream | Zero digest mismatches at gate scale |

## Limitations

Not protected against: sudden power loss past controller cache, disk firmware
lies, filesystem corruption, kernel panics.

Assumptions: POSIX semantics, `fsync` reaches stable media, atomic rename works.

## Testing

```bash
make test      # includes recovery unit/integration
make stress    # 100M fault events + 10K recovery aggregate
```

Primary sources: `tests/recovery/`, `bench/lockstep_fault_stress.cpp`,
`bench/lockstep_crash_matrix.cpp`.
