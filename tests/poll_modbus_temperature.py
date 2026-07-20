#!/usr/bin/env python3
"""Poll the ESP32 Modbus TCP temperature input register."""

from __future__ import annotations

import argparse
import datetime as dt
import socket
import struct
import sys
import time


def timestamp() -> str:
    return dt.datetime.now(dt.timezone.utc).isoformat(timespec="milliseconds")


def receive_exact(connection: socket.socket, length: int) -> bytes:
    data = bytearray()
    while len(data) < length:
        chunk = connection.recv(length - len(data))
        if not chunk:
            raise ConnectionError("connection closed during response")
        data.extend(chunk)
    return bytes(data)


def build_request(transaction_id: int, unit_id: int, register: int) -> bytes:
    return struct.pack(">HHHBBHH", transaction_id, 0, 6, unit_id, 0x04, register, 1)


def receive_and_validate(
    connection: socket.socket,
    expected_transaction_id: int,
    expected_unit_id: int,
) -> int:
    mbap = receive_exact(connection, 7)
    transaction_id, protocol_id, length, unit_id = struct.unpack(">HHHB", mbap)
    if length < 2 or length > 254:
        raise ValueError(f"invalid MBAP length {length}")

    pdu = receive_exact(connection, length - 1)
    if transaction_id != expected_transaction_id:
        raise ValueError(
            f"transaction {transaction_id}, expected {expected_transaction_id}"
        )
    if protocol_id != 0:
        raise ValueError(f"protocol id {protocol_id}, expected 0")
    if unit_id != expected_unit_id:
        raise ValueError(f"unit id {unit_id}, expected {expected_unit_id}")

    if len(pdu) == 2 and pdu[0] == 0x84:
        raise ValueError(f"Modbus exception 0x{pdu[1]:02x}")
    if length != 5 or len(pdu) != 4:
        raise ValueError(f"FC04 response length {length}, expected 5")

    function, byte_count, raw_value = struct.unpack(">BBH", pdu)
    if function != 0x04:
        raise ValueError(f"function 0x{function:02x}, expected 0x04")
    if byte_count != 2:
        raise ValueError(f"byte count {byte_count}, expected 2")
    if not 0 <= raw_value <= 1200:
        raise ValueError(f"raw value {raw_value} outside 0..1200")
    return raw_value


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", help="board DHCP IPv4 address")
    parser.add_argument("--port", type=int, default=502)
    parser.add_argument("--unit-id", type=int, default=1)
    parser.add_argument("--register", type=int, default=0)
    parser.add_argument("--interval", type=float, default=1.0)
    parser.add_argument("--timeout", type=float, default=2.0)
    parser.add_argument("--retry-delay", type=float, default=1.0)
    parser.add_argument(
        "--count", type=int, default=0, help="valid reads before exit; 0 runs forever"
    )
    parser.add_argument(
        "--reconnect-every",
        type=int,
        default=0,
        metavar="READS",
        help="close each test session after this many valid reads",
    )
    parser.add_argument(
        "--max-errors",
        type=int,
        default=0,
        help="exit unsuccessfully after this many errors; 0 retries forever",
    )
    args = parser.parse_args()

    if not 1 <= args.port <= 65535:
        parser.error("--port must be between 1 and 65535")
    if not 1 <= args.unit_id <= 247:
        parser.error("--unit-id must be between 1 and 247")
    if not 0 <= args.register <= 65535:
        parser.error("--register must be between 0 and 65535")
    if args.interval <= 0 or args.timeout <= 0 or args.retry_delay <= 0:
        parser.error("timing values must be positive")
    if args.count < 0 or args.reconnect_every < 0 or args.max_errors < 0:
        parser.error("count values cannot be negative")
    return args


def main() -> int:
    args = parse_args()
    transaction_id = 0
    valid_reads = 0
    errors = 0
    session_reads = 0
    connection: socket.socket | None = None
    next_poll = time.monotonic()

    print(
        f"{timestamp()} target={args.host}:{args.port} unit={args.unit_id} "
        f"register={args.register} contract=FC04-uint16-tenths-C range=0..1200",
        flush=True,
    )

    try:
        while args.count == 0 or valid_reads < args.count:
            try:
                if connection is None:
                    connection = socket.create_connection(
                        (args.host, args.port), timeout=args.timeout
                    )
                    connection.settimeout(args.timeout)
                    session_reads = 0
                    print(
                        f"{timestamp()} connected local={connection.getsockname()} "
                        f"peer={connection.getpeername()}",
                        flush=True,
                    )
                    next_poll = max(next_poll, time.monotonic())

                delay = next_poll - time.monotonic()
                if delay > 0:
                    time.sleep(delay)

                transaction_id = (transaction_id + 1) & 0xFFFF
                request = build_request(
                    transaction_id, args.unit_id, args.register
                )
                connection.sendall(request)
                raw_value = receive_and_validate(
                    connection, transaction_id, args.unit_id
                )

                valid_reads += 1
                session_reads += 1
                print(
                    f"{timestamp()} accepted transaction={transaction_id} "
                    f"unit={args.unit_id} register={args.register} raw={raw_value} "
                    f"temperature={raw_value / 10:.1f} C",
                    flush=True,
                )

                next_poll += args.interval
                if next_poll < time.monotonic():
                    next_poll = time.monotonic() + args.interval

                if (
                    args.reconnect_every > 0
                    and session_reads >= args.reconnect_every
                    and (args.count == 0 or valid_reads < args.count)
                ):
                    print(
                        f"{timestamp()} test-disconnect after={session_reads}",
                        flush=True,
                    )
                    connection.close()
                    connection = None
            except (ConnectionError, OSError, ValueError) as error:
                errors += 1
                print(f"{timestamp()} error={error}; reconnecting", flush=True)
                if connection is not None:
                    connection.close()
                    connection = None
                if args.max_errors > 0 and errors >= args.max_errors:
                    print(
                        f"{timestamp()} failed valid_reads={valid_reads} errors={errors}",
                        flush=True,
                    )
                    return 1
                time.sleep(args.retry_delay)
                next_poll = time.monotonic()
    except KeyboardInterrupt:
        print(f"{timestamp()} interrupted", flush=True)
        return 130
    finally:
        if connection is not None:
            connection.close()

    print(
        f"{timestamp()} complete valid_reads={valid_reads} errors={errors}",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
