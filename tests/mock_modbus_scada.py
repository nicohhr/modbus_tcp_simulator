#!/usr/bin/env python3
"""Minimal Modbus TCP function-0x06 receiver for hardware validation."""

from __future__ import annotations

import argparse
import datetime as dt
import socket
import socketserver
import struct


def receive_exact(connection: socket.socket, length: int) -> bytes | None:
    data = bytearray()
    while len(data) < length:
        chunk = connection.recv(length - len(data))
        if not chunk:
            return None
        data.extend(chunk)
    return bytes(data)


class ModbusHandler(socketserver.BaseRequestHandler):
    def handle(self) -> None:
        receiver: ModbusServer = self.server  # type: ignore[assignment]
        peer = f"{self.client_address[0]}:{self.client_address[1]}"
        self.request.settimeout(5.0)
        print(f"{timestamp()} connected peer={peer}", flush=True)
        accepted = 0

        try:
            while True:
                mbap = receive_exact(self.request, 7)
                if mbap is None:
                    return

                transaction_id, protocol_id, length, unit_id = struct.unpack(
                    ">HHHB", mbap
                )
                if length < 2 or length > 254:
                    raise ValueError(f"invalid MBAP length {length}")

                pdu = receive_exact(self.request, length - 1)
                if pdu is None:
                    raise ValueError("connection closed inside PDU")
                if protocol_id != 0:
                    raise ValueError(f"protocol id {protocol_id}, expected 0")
                if length != 6:
                    raise ValueError(f"MBAP length {length}, expected 6")
                if unit_id != receiver.unit_id:
                    raise ValueError(
                        f"unit id {unit_id}, expected {receiver.unit_id}"
                    )
                if len(pdu) != 5:
                    raise ValueError(f"PDU length {len(pdu)}, expected 5")

                function, register, raw_value = struct.unpack(">BHH", pdu)
                if function != 0x06:
                    raise ValueError(f"function 0x{function:02x}, expected 0x06")
                if register != receiver.register:
                    raise ValueError(
                        f"register {register}, expected {receiver.register}"
                    )
                if not 0 <= raw_value <= 1200:
                    raise ValueError(f"raw value {raw_value} outside 0..1200")

                accepted += 1
                print(
                    f"{timestamp()} accepted peer={peer} transaction={transaction_id} "
                    f"unit={unit_id} register={register} raw={raw_value} "
                    f"temperature={raw_value / 10:.1f} C",
                    flush=True,
                )
                self.request.sendall(mbap + pdu)

                if (
                    receiver.disconnect_after > 0
                    and accepted >= receiver.disconnect_after
                ):
                    print(
                        f"{timestamp()} test-disconnect peer={peer} "
                        f"after={accepted}",
                        flush=True,
                    )
                    return
        except (ConnectionError, OSError, ValueError) as error:
            print(f"{timestamp()} rejected peer={peer} reason={error}", flush=True)
        finally:
            print(f"{timestamp()} disconnected peer={peer}", flush=True)


class ModbusServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(
        self,
        server_address: tuple[str, int],
        unit_id: int,
        register: int,
        disconnect_after: int,
    ) -> None:
        self.unit_id = unit_id
        self.register = register
        self.disconnect_after = disconnect_after
        super().__init__(server_address, ModbusHandler)


def timestamp() -> str:
    return dt.datetime.now(dt.timezone.utc).isoformat(timespec="milliseconds")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bind", default="0.0.0.0", help="IPv4 bind address")
    parser.add_argument("--port", type=int, default=1502, help="TCP listen port")
    parser.add_argument("--unit-id", type=int, default=1)
    parser.add_argument("--register", type=int, default=0)
    parser.add_argument(
        "--disconnect-after",
        type=int,
        default=0,
        metavar="REQUESTS",
        help="close each session after this many valid requests (0 disables)",
    )
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("--port must be between 1 and 65535")
    if not 1 <= args.unit_id <= 247:
        parser.error("--unit-id must be between 1 and 247")
    if not 0 <= args.register <= 65535:
        parser.error("--register must be between 0 and 65535")
    if args.disconnect_after < 0:
        parser.error("--disconnect-after cannot be negative")
    return args


def main() -> None:
    args = parse_args()
    with ModbusServer(
        (args.bind, args.port),
        args.unit_id,
        args.register,
        args.disconnect_after,
    ) as server:
        print(
            f"{timestamp()} listening bind={args.bind}:{args.port} "
            f"unit={args.unit_id} register={args.register} "
            "contract=function-0x06 unsigned-tenths-C range=0..1200",
            flush=True,
        )
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            print(f"{timestamp()} stopped", flush=True)


if __name__ == "__main__":
    main()
