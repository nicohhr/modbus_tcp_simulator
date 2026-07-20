#!/usr/bin/env python3
"""Host-only tests for scripts/modbus_tester_cli.py.

No board, third-party package, or Internet access is required.
"""

from __future__ import annotations

import argparse
import contextlib
import copy
import importlib.util
import io
import json
import struct
import sys
import threading
import time
import unittest
from pathlib import Path
from unittest import mock
from urllib import error as urllib_error
from urllib import parse as urllib_parse


ROOT = Path(__file__).resolve().parents[1]
CLI_PATH = ROOT / "scripts" / "modbus_tester_cli.py"
SPEC = importlib.util.spec_from_file_location("modbus_tester_cli", CLI_PATH)
assert SPEC is not None and SPEC.loader is not None
cli = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = cli
SPEC.loader.exec_module(cli)


def default_config() -> dict:
    return {
        "schema_version": 1,
        "modbus": {
            "port": 1502,
            "unit_id": 1,
            "table": "input_registers",
            "function_code": 4,
            "register_address": 0,
            "register_count": 1,
        },
        "measurement": {
            "engineering_unit": "degC",
            "custom_unit_label": "",
            "minimum": 0.0,
            "maximum": 120.0,
            "encoding": {
                "type": "uint16",
                "scale": 0.1,
                "offset": 0.0,
                "byte_order": "big",
                "word_order": "high_first",
            },
        },
        "generator": {"mode": "manual", "step": 0.1, "period_ms": 1000},
    }


class ChunkSocket:
    def __init__(self, payload: bytes, chunk_size: int = 2):
        self.payload = payload
        self.chunk_size = chunk_size

    def recv(self, length: int) -> bytes:
        if not self.payload:
            return b""
        size = min(length, self.chunk_size, len(self.payload))
        chunk, self.payload = self.payload[:size], self.payload[size:]
        return chunk


def fc04_response(transaction: int, unit: int, registers: list[int]) -> bytes:
    pdu = struct.pack(">BB", 4, len(registers) * 2) + struct.pack(
        f">{len(registers)}H", *registers
    )
    return struct.pack(">HHHB", transaction, 0, len(pdu) + 1, unit) + pdu


def wire_registers(raw_value, encoding_type: str, byte_order: str, word_order: str):
    packed = struct.pack({"uint16": ">H", "int16": ">h", "float32": ">f"}[encoding_type], raw_value)
    words = [packed[index : index + 2] for index in range(0, len(packed), 2)]
    if byte_order == "little":
        words = [word[::-1] for word in words]
    if encoding_type == "float32" and word_order == "low_first":
        words.reverse()
    return list(struct.unpack(f">{len(words)}H", b"".join(words)))


class ConfigValidationTests(unittest.TestCase):
    def test_default_profile_is_valid(self):
        self.assertEqual(cli.validate_config(default_config()), default_config())

    def test_rejects_invalid_types_ranges_unit_ports_and_widths(self):
        cases = (
            (("schema_version",), True),
            (("modbus", "port"), 0),
            (("modbus", "port"), "502"),
            (("modbus", "unit_id"), 0),
            (("modbus", "unit_id"), 248),
            (("modbus", "table"), "holding_registers"),
            (("measurement", "minimum"), 121),
            (("measurement", "encoding", "type"), "uint32"),
            (("measurement", "encoding", "scale"), 0),
            (("modbus", "register_count"), 2),
            (("generator", "period_ms"), 99),
        )
        for path, value in cases:
            with self.subTest(path=path, value=value):
                config = default_config()
                cursor = config
                for key in path[:-1]:
                    cursor = cursor[key]
                cursor[path[-1]] = value
                with self.assertRaises(cli.ValidationError):
                    cli.validate_config(config)

    def test_float32_requires_two_registers_and_int_word_order_is_fixed(self):
        config = default_config()
        config["measurement"]["encoding"]["type"] = "float32"
        with self.assertRaisesRegex(cli.ValidationError, "register_count"):
            cli.validate_config(config)
        config = default_config()
        config["measurement"]["encoding"]["word_order"] = "low_first"
        with self.assertRaisesRegex(cli.ValidationError, "word_order"):
            cli.validate_config(config)

    def test_value_validation_checks_range_and_integer_representability(self):
        config = default_config()
        self.assertEqual(cli.validate_value(12.3, config), 12.3)
        for value in (-0.1, 120.1, 12.34, True):
            with self.subTest(value=value), self.assertRaises(cli.ValidationError):
                cli.validate_value(value, config)


class ModbusProtocolTests(unittest.TestCase):
    def test_build_fc04_request_has_expected_mbap_and_pdu(self):
        request = cli.build_fc04_request(0x1234, 7, 99, 2)
        self.assertEqual(
            struct.unpack(">HHHBBHH", request),
            (0x1234, 0, 6, 7, 4, 99, 2),
        )

    def test_receive_fc04_handles_fragmented_response(self):
        result = cli.receive_fc04_response(
            ChunkSocket(fc04_response(42, 3, [0x1234, 0x5678]), 1), 42, 3, 2
        )
        self.assertEqual(result, [0x1234, 0x5678])

    def test_receive_fc04_rejects_each_identity_and_shape_mismatch(self):
        good = fc04_response(9, 2, [123])
        mutations = [
            (struct.pack(">H", 8) + good[2:], 9, 2, 1, "transaction"),
            (good[:2] + struct.pack(">H", 1) + good[4:], 9, 2, 1, "protocol id"),
            (good[:6] + bytes([3]) + good[7:], 9, 2, 1, "unit id"),
            (good[:7] + bytes([3]) + good[8:], 9, 2, 1, "function"),
            (good[:8] + bytes([4]) + good[9:], 9, 2, 1, "byte count"),
        ]
        for payload, transaction, unit, count, message in mutations:
            with self.subTest(message=message), self.assertRaisesRegex(
                cli.ProtocolError, message
            ):
                cli.receive_fc04_response(ChunkSocket(payload, 99), transaction, unit, count)

    def test_receive_fc04_rejects_exception(self):
        payload = struct.pack(">HHHB", 1, 0, 3, 1) + bytes([0x84, 2])
        with self.assertRaisesRegex(cli.ProtocolError, "exception 0x02"):
            cli.receive_fc04_response(ChunkSocket(payload), 1, 1, 1)

    def test_decodes_uint16_and_int16_byte_orders(self):
        for encoding_type, raw, scale, offset, expected in (
            ("uint16", 1234, 0.1, 0.0, 123.4),
            ("int16", -123, 0.1, 0.0, -12.3),
        ):
            for byte_order in ("big", "little"):
                with self.subTest(type=encoding_type, byte_order=byte_order):
                    config = default_config()
                    config["measurement"].update({"minimum": -1000, "maximum": 1000})
                    encoding = config["measurement"]["encoding"]
                    encoding.update(
                        {"type": encoding_type, "scale": scale, "offset": offset, "byte_order": byte_order}
                    )
                    registers = wire_registers(raw, encoding_type, byte_order, "high_first")
                    decoded_raw, decoded = cli.decode_registers(registers, config)
                    self.assertEqual(decoded_raw, raw)
                    self.assertAlmostEqual(decoded, expected)

    def test_decodes_float32_all_byte_and_word_orders(self):
        for byte_order in ("big", "little"):
            for word_order in ("high_first", "low_first"):
                with self.subTest(byte_order=byte_order, word_order=word_order):
                    config = default_config()
                    config["modbus"]["register_count"] = 2
                    config["measurement"].update({"minimum": -1000, "maximum": 1000})
                    config["measurement"]["encoding"].update(
                        {
                            "type": "float32",
                            "scale": 2.0,
                            "offset": 1.0,
                            "byte_order": byte_order,
                            "word_order": word_order,
                        }
                    )
                    registers = wire_registers(12.5, "float32", byte_order, word_order)
                    raw, value = cli.decode_registers(registers, config)
                    self.assertAlmostEqual(raw, 12.5)
                    self.assertAlmostEqual(value, 26.0)

    def test_decode_rejects_wrong_width_nonfinite_and_out_of_range(self):
        with self.assertRaisesRegex(cli.ProtocolError, "expected 1"):
            cli.decode_registers([1, 2], default_config())
        config = default_config()
        config["modbus"]["register_count"] = 2
        config["measurement"]["encoding"].update({"type": "float32"})
        with self.assertRaisesRegex(cli.ProtocolError, "not finite"):
            cli.decode_registers([0x7FC0, 0], config)
        with self.assertRaisesRegex(cli.ProtocolError, "outside configured range"):
            cli.decode_registers([2000], default_config())


class FakeHttpResponse:
    def __init__(self, body, status=200):
        self.status = status
        self.raw = json.dumps(body, separators=(",", ":")).encode()

    def __enter__(self):
        return self

    def __exit__(self, *_args):
        return False

    def read(self, length=-1):
        return self.raw if length < 0 else self.raw[:length]


class MockApi:
    def __init__(self):
        self.config = default_config()
        self.value = 25.0
        self.requests: list[tuple[str, str, object]] = []

    def urlopen(self, request, timeout):
        del timeout
        method = request.get_method()
        path = urllib_parse.urlsplit(request.full_url).path
        body = json.loads(request.data) if request.data is not None else None
        self.requests.append((method, path, body))
        routes = {
            ("GET", "/api/v1/info"): {
                "device_type": "modbus-tcp-tester",
                "api_version": "v1",
                "board_id": "test-board",
            },
            ("GET", "/api/v1/config"): self.config,
            ("GET", "/api/v1/value"): {
                "value": self.value,
                "engineering_unit": "degC",
                "mode": "manual",
            },
            ("GET", "/api/v1/status"): {
                "status": "ok",
                "modbus": {"listening": True, "port": self.config["modbus"]["port"]},
            },
        }
        if (method, path) in routes:
            return FakeHttpResponse(routes[(method, path)])
        if (method, path) == ("PUT", "/api/v1/config"):
            self.config = copy.deepcopy(body)
            return FakeHttpResponse(self.config)
        if (method, path) == ("PUT", "/api/v1/value"):
            self.value = body["value"]
            return FakeHttpResponse(
                {"value": self.value, "engineering_unit": "degC", "mode": "manual"}
            )
        if (method, path) == ("POST", "/api/v1/reset"):
            return FakeHttpResponse({"status": "reset", "scope": body["scope"]})
        error_body = json.dumps(
            {"error": {"code": "not_found", "message": "unknown management route"}}
        ).encode()
        raise urllib_error.HTTPError(
            request.full_url, 404, "Not Found", {}, io.BytesIO(error_body)
        )


class HttpAndCliTests(unittest.TestCase):
    def setUp(self):
        self.api = MockApi()
        self.port = 8080

    def invoke(self, argv):
        stdout, stderr = io.StringIO(), io.StringIO()
        with mock.patch.object(cli.urllib.request, "urlopen", side_effect=self.api.urlopen), contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = cli.main(argv)
        return code, stdout.getvalue(), stderr.getvalue()

    def common(self, command, *tail):
        return ["--json", "--http-port", str(self.port), command, *tail]

    def test_info_config_value_status_and_reset_route_interactions(self):
        for command in ("info", "get-config", "get-value", "status"):
            with self.subTest(command=command):
                code, stdout, stderr = self.invoke(self.common(command, "127.0.0.1"))
                self.assertEqual(code, 0, stderr)
                self.assertIsInstance(json.loads(stdout), dict)
        code, stdout, stderr = self.invoke(
            self.common("reset", "127.0.0.1", "--scope", "value")
        )
        self.assertEqual(code, 0, stderr)
        self.assertEqual(json.loads(stdout), {"scope": "value", "status": "reset"})
        self.assertIn(("POST", "/api/v1/reset", {"scope": "value"}), self.api.requests)

    def test_configure_and_set_value_send_valid_puts(self):
        code, stdout, stderr = self.invoke(
            self.common("configure", "127.0.0.1", "--unit-id", "17", "--mode", "manual")
        )
        self.assertEqual(code, 0, stderr)
        self.assertEqual(json.loads(stdout)["modbus"]["unit_id"], 17)
        self.assertTrue(any(method == "PUT" and path == "/api/v1/config" for method, path, _ in self.api.requests))
        code, stdout, stderr = self.invoke(
            self.common("set-value", "127.0.0.1", "12.3")
        )
        self.assertEqual(code, 0, stderr)
        self.assertAlmostEqual(json.loads(stdout)["value"], 12.3)
        self.assertIn(("PUT", "/api/v1/value", {"value": 12.3}), self.api.requests)

    def test_stable_json_error_and_exit_codes(self):
        code, stdout, stderr = self.invoke(["--json", "--timeout", "0", "info", "127.0.0.1"])
        self.assertEqual((code, stdout), (cli.EXIT_VALIDATION, ""))
        error = json.loads(stderr)["error"]
        self.assertEqual(error["code"], "validation_error")
        code, _stdout, stderr = self.invoke(["--json", "info"])
        self.assertEqual(code, cli.EXIT_USAGE)
        self.assertEqual(json.loads(stderr)["error"]["code"], "usage_error")

    def test_api_error_preserves_http_status_and_machine_response(self):
        with mock.patch.object(cli.urllib.request, "urlopen", side_effect=self.api.urlopen), self.assertRaises(cli.ApiError) as raised:
            cli.api_request("127.0.0.1", self.port, "/api/v1/missing", 1)
        self.assertEqual(raised.exception.status, 404)
        self.assertEqual(raised.exception.response["error"]["code"], "not_found")

    def test_discovery_is_concurrent_and_results_are_sorted(self):
        lock = threading.Lock()
        active = 0
        peak = 0

        def probe(host, *_args, **_kwargs):
            nonlocal active, peak
            with lock:
                active += 1
                peak = max(peak, active)
            time.sleep(0.04)
            with lock:
                active -= 1
            return {"device_type": cli.DEVICE_TYPE, "api_version": cli.API_VERSION, "host_seen": host}

        args = argparse.Namespace(cidr="192.0.2.0/30", max_hosts=4, workers=2, http_port=8080, timeout=1)
        with mock.patch.object(cli, "api_request", side_effect=probe):
            found = cli.command_discover(args)
        self.assertGreaterEqual(peak, 2)
        self.assertEqual([item["host"] for item in found], ["192.0.2.1", "192.0.2.2"])

    def test_discovery_rejects_oversized_or_ipv6_network(self):
        args = argparse.Namespace(cidr="10.0.0.0/8", max_hosts=16, workers=2, http_port=8080, timeout=1)
        with self.assertRaisesRegex(cli.ValidationError, "increase --max-hosts"):
            cli.command_discover(args)
        args.cidr = "2001:db8::/126"
        with self.assertRaisesRegex(cli.ValidationError, "IPv4"):
            cli.command_discover(args)


class PollConnection:
    def __init__(self):
        self.payload = b""
        self.closed = False

    def settimeout(self, _timeout):
        pass

    def sendall(self, request):
        transaction, protocol, length, unit, function, address, count = struct.unpack(">HHHBBHH", request)
        if (protocol, length, function, address, count) != (0, 6, 4, 0, 1):
            raise AssertionError("poll sent an invalid FC04 request")
        self.payload = fc04_response(transaction, unit, [253])

    def recv(self, length):
        chunk, self.payload = self.payload[:length], self.payload[length:]
        return chunk

    def close(self):
        self.closed = True


class PollEndToEndTests(unittest.TestCase):
    def test_poll_uses_http_config_and_reconnects(self):
        config = default_config()
        connections = []

        def connect(*_args, **_kwargs):
            connection = PollConnection()
            connections.append(connection)
            return connection

        with mock.patch.object(cli, "get_config", return_value=config), mock.patch.object(cli.socket, "create_connection", side_effect=connect):
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                code = cli.main(
                    [
                        "--json", "poll", "127.0.0.1",
                        "--count", "2", "--interval", "0.001", "--reconnect-every", "1",
                    ]
                )
            self.assertEqual(code, 0)
            rows = [json.loads(line) for line in output.getvalue().splitlines()]
            self.assertEqual(len(rows), 2)
            self.assertTrue(all(row["function_code"] == 4 and row["value"] == 25.3 for row in rows))
            self.assertEqual(len(connections), 2)
            self.assertTrue(all(connection.closed for connection in connections))


if __name__ == "__main__":
    unittest.main()
