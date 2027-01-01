#!/usr/bin/env python3
"""Measure a bounded, local, installed-process TCP + synchronous WAL round trip."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import socket
import statistics
import struct
import subprocess
import tempfile
import time


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def crc32c(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
    return crc ^ 0xFFFFFFFF


def verify_wal(raw, pairs):
    offset = 0
    for seq in range(1, 2 * pairs + 1):
        require(len(raw) >= offset + 28, "WAL record header missing")
        magic, version, kind, length, number, stamp = struct.unpack_from(">IBBHQQ", raw, offset)
        expected_kind, expected_length = (1, 56) if seq % 2 else (2, 32)
        require((magic, version, kind, length, number, stamp) ==
                (0x57414C4B, 1, expected_kind, expected_length, seq, seq),
                f"Unexpected WAL record {seq}")
        end = offset + 24 + length
        require(end + 4 <= len(raw), "Truncated WAL payload")
        payload = raw[offset + 24:end]
        client, order = struct.unpack_from(">IQ", payload)
        client_seq = struct.unpack_from(">Q", payload, 32 if kind == 1 else 12)[0]
        require((client, order, client_seq) == (1, (seq + 1) // 2, seq),
                f"Incorrect WAL payload at {seq}")
        recorded_crc = struct.unpack_from(">I", raw, end)[0]
        require(crc32c(raw[offset:end]) == recorded_crc, f"CRC mismatch at {seq}")
        offset = end + 4
    require(offset == len(raw), "Unexpected trailing WAL data")


def encode_frame(kind, sequence, payload):
    frame = bytearray(struct.pack(">IBBHIIQQII", 0x4C4B5354, 1, kind, 0,
                                  len(payload), 1, sequence, 0, 0, 0) + payload)
    struct.pack_into(">I", frame, 32, crc32c(frame))
    return frame


def receive_exact(connection, size):
    data = bytearray()
    while len(data) < size:
        chunk = connection.recv(size - len(data))
        require(chunk, "Exchange closed before complete response")
        data.extend(chunk)
    return data


def pipeline_round_trip(port, pairs):
    # Independently encode the public wire layout. One bounded burst of
    # alternating new/cancel commands must retain the serial WAL order.
    frames = bytearray()
    for seq in range(1, 2 * pairs + 1):
        order = (seq + 1) // 2
        if seq % 2:
            payload = struct.pack(">IQIBB2xqIQQ8x", 1, order, 1, 0, 0,
                                  150, 100, seq, 0)
            kind = 1
        else:
            payload = struct.pack(">IQQQ4x", 1, order, seq, 0)
            kind = 2
        frames.extend(encode_frame(kind, seq, payload))
    with socket.create_connection(("127.0.0.1", port), timeout=10) as connection:
        connection.sendall(frames)
        for expected in range(1, 2 * pairs + 1):
            header = receive_exact(connection, 40)
            magic, version, kind, _, length, _, seq, _, received_crc, reserved = struct.unpack(
                ">IBBHIIQQII", header)
            require((magic, version, kind, length, seq, reserved) ==
                    (0x4C4B5354, 1, 101, 56, expected, 0),
                    f"Unexpected pipelined response {expected}")
            payload = receive_exact(connection, length)
            checksum_header = bytearray(header)
            struct.pack_into(">I", checksum_header, 32, 0)
            require(crc32c(checksum_header + payload) == received_crc,
                    f"Response checksum mismatch at {expected}")
            require(struct.unpack_from(">I", payload)[0] == 1 and
                    struct.unpack_from(">Q", payload, 32)[0] == expected,
                    f"Wrong receipt identity at {expected}")


def trial(bin_dir, pairs, pipeline=False):
    with tempfile.TemporaryDirectory(prefix="lockstep-loopback-") as root:
        root = Path(root)
        # Keep the two local UDP destinations reserved for this trial.
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp_a, \
                socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp_b:
            for receiver in (udp_a, udp_b):
                receiver.bind(("127.0.0.1", 0))
            log = root / "exchange.log"
            with log.open("w") as output:
                process = subprocess.Popen(
                    [str(bin_dir / "lockstep_exchange"), "--state-dir", str(root / "state"),
                     "--tcp-port", "0", "--udp-a", str(udp_a.getsockname()[1]),
                     "--udp-b", str(udp_b.getsockname()[1])],
                    stdout=output, stderr=subprocess.STDOUT)
                try:
                    deadline = time.monotonic() + 10
                    while time.monotonic() < deadline and process.poll() is None:
                        match = re.search(r"Exchange port (\d+);", log.read_text())
                        if match:
                            break
                        time.sleep(0.01)
                    else:
                        raise RuntimeError("Exchange startup failed: " + log.read_text())
                    commands = "new\ncancel\n" * pairs + "quit\n"
                    start = time.perf_counter_ns()
                    if pipeline:
                        pipeline_round_trip(int(match.group(1)), pairs)
                    else:
                        result = subprocess.run(
                            [str(bin_dir / "lockstep_client"), match.group(1)],
                            input=commands, text=True, capture_output=True, timeout=60, check=True)
                        accepted = [int(n) for n in re.findall(r"^Accepted command (\d+)$",
                                                              result.stdout, re.MULTILINE)]
                        require(accepted == list(range(1, 2 * pairs + 1)),
                                "Unexpected client acknowledgments: " + result.stdout + result.stderr)
                        require("Rejected command" not in result.stdout, "Unexpected rejection")
                    elapsed = time.perf_counter_ns() - start
                finally:
                    if process.poll() is None:
                        process.terminate()
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()
                require(process.returncode == 0, "Exchange shutdown failed: " + log.read_text())
                stats = re.search(r"Durable commands: (\d+); successful group syncs: (\d+)",
                                  log.read_text())
                require(stats is not None, "Exchange did not report actual group syncs")
                count, syncs = map(int, stats.groups())
                require(count == 2 * pairs and 0 < syncs <= count, "Invalid durable group accounting")
                if pipeline and pairs >= 32:
                    require(syncs < count, "Bounded burst did not coalesce any durable group")
        file = root / "state" / "commands.wal"
        raw = file.read_bytes()
        verify_wal(raw, pairs)
        replay = subprocess.run([str(bin_dir / "lockstep_replay"), str(file)],
                                text=True, capture_output=True, timeout=30, check=True)
        fields = dict(line.split(": ", 1) for line in replay.stdout.splitlines() if ": " in line)
        expected = {"Applied WAL commands": str(2 * pairs),
                    "Recovered command sequence": str(2 * pairs),
                    "Valid WAL bytes": str(len(raw)),
                    "Resting orders": "0", "Matches": "0",
                    "Recoverable incomplete final tail": "no"}
        require(all(fields.get(key) == value for key, value in expected.items()),
                "Incorrect replay: " + replay.stdout)
        require(fields.get("Engine digest") and fields.get("Risk digest"), "Missing replay digests")
        # A damaged copy must not be mistaken for the successful replay.
        damaged = root / "damaged.wal"
        mutated = bytearray(raw)
        mutated[24] ^= 1
        damaged.write_bytes(mutated)
        negative = subprocess.run([str(bin_dir / "lockstep_replay"), str(damaged)],
                                  capture_output=True, timeout=30)
        require(negative.returncode != 0, "Replay accepted a corrupted record")
        return {"commands": 2 * pairs, "successful_group_syncs": syncs, "duration_ns": elapsed,
                "commands_per_second": (2 * pairs) * 1e9 / elapsed,
                "wal_bytes": len(raw), "wal_sha256": hashlib.sha256(raw).hexdigest(),
                "engine_digest": fields["Engine digest"], "risk_digest": fields["Risk digest"],
                "corrupt_replay_rejected": True}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--bin-dir", type=Path, required=True)
    parser.add_argument("--pairs", type=int, default=32)
    parser.add_argument("--repetitions", type=int, default=3)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--pipeline", action="store_true",
                        help="send one bounded burst over the public TCP wire protocol")
    args = parser.parse_args()
    if not (1 <= args.pairs <= 512 and 1 <= args.repetitions <= 10):
        parser.error("pairs must be 1..512 and repetitions 1..10")
    runs = [trial(args.bin_dir.resolve(), args.pairs, args.pipeline) for _ in range(args.repetitions)]
    require(len({(r["wal_sha256"], r["engine_digest"], r["risk_digest"]) for r in runs}) == 1,
            "Fresh-process replays disagree")
    report = {"scope": ("local pipelined TCP wire fixture + installed exchange + synchronous WAL"
                        if args.pipeline else
                        "installed serial TCP client + exchange + synchronous WAL, fresh process"),
              "includes_client_startup": not args.pipeline,
              "sync_policy": "bounded groups synced before apply and acknowledgment",
              "runs": runs, "median_commands_per_second":
              statistics.median(r["commands_per_second"] for r in runs)}
    encoded = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(encoded)
    print(encoded, end="")


if __name__ == "__main__":
    main()
