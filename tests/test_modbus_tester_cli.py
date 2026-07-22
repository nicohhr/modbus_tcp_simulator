#!/usr/bin/env python3
"""Host-only tests for scripts/modbus_tester_cli.py.

No board, third-party package, or Internet access is required.
The suite substitutes in-memory HTTP and socket objects to test both happy paths
and precise protocol failures deterministically.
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
    """Return a new mutable valid profile for each test case."""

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
    """Minimal recv-only socket that deliberately fragments a response."""

    def __init__(self, payload: bytes, chunk_size: int = 2):
        """Store unread payload and maximum bytes returned by each recv."""

        self.payload = payload
        self.chunk_size = chunk_size

    def recv(self, length: int) -> bytes:
        """Return the next bounded fragment, or EOF after payload exhaustion."""

        if not self.payload:
            return b""
        size = min(length, self.chunk_size, len(self.payload))
        chunk, self.payload = self.payload[:size], self.payload[size:]
        return chunk


def fc04_response(transaction: int, unit: int, registers: list[int]) -> bytes:
    """Construct a valid MBAP+FC04 response for parser tests."""

    pdu = struct.pack(">BB", 4, len(registers) * 2) + struct.pack(
        f">{len(registers)}H", *registers
    )
    return struct.pack(">HHHB", transaction, 0, len(pdu) + 1, unit) + pdu


def fc01_response(transaction: int, unit: int, on: bool) -> bytes:
    """Construct the exact one-coil FC01 response used by the onboard LED."""

    pdu = bytes((1, 1, 1 if on else 0))
    return struct.pack(">HHHB", transaction, 0, len(pdu) + 1, unit) + pdu


def wire_registers(raw_value, encoding_type: str, byte_order: str, word_order: str):
    """Encode test data exactly as a board with the requested orders would."""

    packed = struct.pack({"uint16": ">H", "int16": ">h", "float32": ">f"}[encoding_type], raw_value)
    words = [packed[index : index + 2] for index in range(0, len(packed), 2)]
    if byte_order == "little":
        words = [word[::-1] for word in words]
    if encoding_type == "float32" and word_order == "low_first":
        words.reverse()
    return list(struct.unpack(f">{len(words)}H", b"".join(words)))


class ConfigValidationTests(unittest.TestCase):
    """Check CLI validation parity before any network mutation is attempted."""

    def test_default_profile_is_valid(self):
        """Accept the reusable known-good baseline unchanged."""

        self.assertEqual(cli.validate_config(default_config()), default_config())

    def test_sinusoidal_mode_is_valid(self):
        """Accept a cycle-period waveform while retaining the v1 step field."""

        config = default_config()
        config["generator"].update(
            {"mode": "sinusoidal", "step": 0.1, "period_ms": 20000}
        )
        self.assertEqual(cli.validate_config(config), config)

    def test_rejects_invalid_types_ranges_unit_ports_and_widths(self):
        """Reject representative invalid values from every config area."""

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
        """Enforce width/order constraints derived from encoding type."""

        config = default_config()
        config["measurement"]["encoding"]["type"] = "float32"
        with self.assertRaisesRegex(cli.ValidationError, "register_count"):
            cli.validate_config(config)
        config = default_config()
        config["measurement"]["encoding"]["word_order"] = "low_first"
        with self.assertRaisesRegex(cli.ValidationError, "word_order"):
            cli.validate_config(config)

    def test_value_validation_checks_range_and_integer_representability(self):
        """Reject out-of-range, fractional-raw, and boolean held values."""

        config = default_config()
        self.assertEqual(cli.validate_value(12.3, config), 12.3)
        for value in (-0.1, 120.1, 12.34, True):
            with self.subTest(value=value), self.assertRaises(cli.ValidationError):
                cli.validate_value(value, config)

    def test_identity_validation_matches_the_bounded_ascii_contract(self):
        """Accept practical labels/empty clearing and reject ambiguous or unsafe text."""

        for identity in ("", "rack 2-board_03.test", "A" * 63):
            with self.subTest(identity=identity):
                self.assertEqual(cli.validate_identity(identity), identity)
        for identity in (" leading", "trailing ", "slash/name", "unicode-\u00e9", "A" * 64, 7):
            with self.subTest(identity=identity), self.assertRaises(cli.ValidationError):
                cli.validate_identity(identity)


class NetworkValidationTests(unittest.TestCase):
    """Mirror firmware address-safety and strict mode-specific request rules."""

    def test_accepts_strict_dhcp_and_static_resources(self):
        """Accept the minimal DHCP body and one complete usable static subnet."""

        self.assertEqual(cli.validate_network_update({"mode": "dhcp"}), {"mode": "dhcp"})
        static = {
            "mode": "static",
            "ipv4": {
                "address": "192.168.30.80",
                "gateway": "192.168.30.1",
                "netmask": "255.255.255.0",
            },
            "dns": "192.168.30.1",
        }
        self.assertEqual(cli.validate_network_update(static), static)

    def test_rejects_unsafe_addresses_masks_and_gateway_relationships(self):
        """Reject every safety class enforced independently by firmware."""

        baseline = {
            "mode": "static",
            "ipv4": {
                "address": "192.168.30.80",
                "gateway": "192.168.30.1",
                "netmask": "255.255.255.0",
            },
            "dns": "192.168.30.1",
        }
        cases = (
            (("ipv4", "address"), "0.1.2.3"),
            (("ipv4", "address"), "127.0.0.1"),
            (("ipv4", "address"), "224.0.0.1"),
            (("ipv4", "address"), "192.168.30.0"),
            (("ipv4", "address"), "192.168.30.255"),
            (("ipv4", "gateway"), "192.168.31.1"),
            (("ipv4", "gateway"), "192.168.30.80"),
            (("ipv4", "netmask"), "255.0.255.0"),
            (("ipv4", "netmask"), "255.255.255.255"),
            (("dns",), "255.255.255.255"),
        )
        for path, value in cases:
            with self.subTest(path=path, value=value):
                candidate = copy.deepcopy(baseline)
                cursor = candidate
                for key in path[:-1]:
                    cursor = cursor[key]
                cursor[path[-1]] = value
                with self.assertRaises(cli.ValidationError):
                    cli.validate_network_update(candidate)

    def test_dhcp_rejects_extra_fields_and_static_requires_every_field(self):
        """Keep DHCP simple and prevent partial static replacements."""

        with self.assertRaises(cli.ValidationError):
            cli.validate_network_update({"mode": "dhcp", "dns": "192.0.2.1"})
        with self.assertRaises(cli.ValidationError):
            cli.validate_network_update({"mode": "static"})


class ModbusProtocolTests(unittest.TestCase):
    """Exercise FC01/FC04/FC05 MBAP framing, exceptions, and decoding."""

    def test_build_led_requests_have_exact_mbap_and_pdu(self):
        """Require coil zero, quantity one, and canonical FC05 raw values."""

        self.assertEqual(
            struct.unpack(">HHHBBHH", cli.build_fc01_request(0x1234, 7)),
            (0x1234, 0, 6, 7, 1, 0, 1),
        )
        self.assertEqual(
            struct.unpack(">HHHBBHH", cli.build_fc05_request(0x1235, 7, True)),
            (0x1235, 0, 6, 7, 5, 0, 0xFF00),
        )
        self.assertEqual(
            struct.unpack(">HHHBBHH", cli.build_fc05_request(0x1236, 7, False)),
            (0x1236, 0, 6, 7, 5, 0, 0x0000),
        )

    def test_receive_fc01_handles_fragments_and_rejects_mbap_or_padding(self):
        """Validate one-coil feedback plus transaction/protocol/unit identity."""

        self.assertTrue(cli.receive_fc01_response(ChunkSocket(fc01_response(8, 4, True), 1), 8, 4))
        self.assertFalse(cli.receive_fc01_response(ChunkSocket(fc01_response(9, 4, False)), 9, 4))
        good = fc01_response(8, 4, True)
        mutations = (
            (struct.pack(">H", 7) + good[2:], "transaction"),
            (good[:2] + struct.pack(">H", 1) + good[4:], "protocol id"),
            (good[:6] + bytes((5,)) + good[7:], "unit id"),
            (good[:-1] + bytes((0x81,)), "padding bits"),
        )
        for payload, message in mutations:
            with self.subTest(message=message), self.assertRaisesRegex(cli.ProtocolError, message):
                cli.receive_fc01_response(ChunkSocket(payload, 99), 8, 4)

    def test_receive_fc01_and_fc05_surface_exceptions_and_require_echo(self):
        """Reject exception PDUs and any FC05 response that is not an exact echo."""

        fc01_exception = struct.pack(">HHHB", 1, 0, 3, 4) + bytes((0x81, 2))
        with self.assertRaisesRegex(cli.ProtocolError, "exception 0x02"):
            cli.receive_fc01_response(ChunkSocket(fc01_exception), 1, 4)

        echo = cli.build_fc05_request(2, 4, True)
        self.assertTrue(cli.receive_fc05_response(ChunkSocket(echo, 1), 2, 4, True))
        bad_echo = echo[:-2] + b"\x00\x00"
        with self.assertRaisesRegex(cli.ProtocolError, "did not echo"):
            cli.receive_fc05_response(ChunkSocket(bad_echo), 2, 4, True)
        fc05_exception = struct.pack(">HHHB", 3, 0, 3, 4) + bytes((0x85, 3))
        with self.assertRaisesRegex(cli.ProtocolError, "exception 0x03"):
            cli.receive_fc05_response(ChunkSocket(fc05_exception), 3, 4, True)

    def test_build_fc04_request_has_expected_mbap_and_pdu(self):
        """Compare every packed request field against expected wire values."""

        request = cli.build_fc04_request(0x1234, 7, 99, 2)
        self.assertEqual(
            struct.unpack(">HHHBBHH", request),
            (0x1234, 0, 6, 7, 4, 99, 2),
        )

    def test_receive_fc04_handles_fragmented_response(self):
        """Prove receive_exact reconstructs a response arriving byte by byte."""

        result = cli.receive_fc04_response(
            ChunkSocket(fc04_response(42, 3, [0x1234, 0x5678]), 1), 42, 3, 2
        )
        self.assertEqual(result, [0x1234, 0x5678])

    def test_receive_fc04_rejects_each_identity_and_shape_mismatch(self):
        """Reject wrong transaction/protocol/unit/function/byte-count fields."""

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
        """Surface a Modbus exception response as a protocol failure."""

        payload = struct.pack(">HHHB", 1, 0, 3, 1) + bytes([0x84, 2])
        with self.assertRaisesRegex(cli.ProtocolError, "exception 0x02"):
            cli.receive_fc04_response(ChunkSocket(payload), 1, 1, 1)

    def test_decodes_uint16_and_int16_byte_orders(self):
        """Decode signed/unsigned one-register values in both byte orders."""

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
        """Decode every supported float32 byte-order/word-order combination."""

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
        """Reject malformed width, NaN float, and unsafe engineering output."""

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
    """Context-manager response implementing the urllib subset used by the CLI."""

    def __init__(self, body, status=200):
        """Serialize one response object and expose an HTTP status."""

        self.status = status
        self.raw = json.dumps(body, separators=(",", ":")).encode()

    def __enter__(self):
        """Match urllib response context-manager behavior."""

        return self

    def __exit__(self, *_args):
        """Do not suppress exceptions from code under test."""

        return False

    def read(self, length=-1):
        """Return all or a caller-bounded prefix like an HTTP response."""

        return self.raw if length < 0 else self.raw[:length]


class MockApi:
    """Stateful in-memory implementation of every CLI management interaction."""

    def __init__(self):
        """Initialize mutable config/value state and a request audit trail."""

        self.config = default_config()
        self.value = 25.0
        self.identity = "lab-board"
        self.network = {
            "mode": "dhcp",
            "ipv4": {
                "address": "192.168.30.77",
                "gateway": "192.168.30.1",
                "netmask": "255.255.255.0",
            },
            "dns": "192.168.30.1",
        }
        self.requests: list[tuple[str, str, object]] = []

    def urlopen(self, request, timeout):
        """urllib-compatible dispatcher that records method/path/body triples."""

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
                "identity": self.identity,
            },
            ("GET", "/api/v1/identity"): {"identity": self.identity},
            ("GET", "/api/v1/config"): self.config,
            ("GET", "/api/v1/value"): {
                "value": self.value,
                "engineering_unit": "degC",
                "mode": "manual",
            },
            ("GET", "/api/v1/network"): self.network,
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
        if (method, path) == ("PUT", "/api/v1/identity"):
            self.identity = body["identity"]
            return FakeHttpResponse({"identity": self.identity})
        if (method, path) == ("PUT", "/api/v1/value"):
            self.value = body["value"]
            return FakeHttpResponse(
                {"value": self.value, "engineering_unit": "degC", "mode": "manual"}
            )
        if (method, path) == ("PUT", "/api/v1/network"):
            if body["mode"] == "static":
                self.network = copy.deepcopy(body)
                response = copy.deepcopy(body)
                reconnect = f"http://{body['ipv4']['address']}:8080"
            else:
                self.network["mode"] = "dhcp"
                response = {"mode": "dhcp"}
                reconnect = "Discover the DHCP-assigned address, then reconnect on port 8080."
            response["restart"] = {
                "scheduled": True,
                "delay_ms": 1500,
                "reconnect": reconnect,
            }
            return FakeHttpResponse(response)
        if (method, path) == ("POST", "/api/v1/reset"):
            return FakeHttpResponse({"status": "reset", "scope": body["scope"]})
        error_body = json.dumps(
            {"error": {"code": "not_found", "message": "unknown management route"}}
        ).encode()
        raise urllib_error.HTTPError(
            request.full_url, 404, "Not Found", {}, io.BytesIO(error_body)
        )


class HttpAndCliTests(unittest.TestCase):
    """Run real CLI dispatch/output code against MockApi."""

    def setUp(self):
        """Give every test an isolated mock state and default management port."""

        self.api = MockApi()
        self.port = 8080

    def invoke(self, argv):
        """Capture one CLI run's stable exit code, stdout, and stderr."""

        stdout, stderr = io.StringIO(), io.StringIO()
        with mock.patch.object(cli.urllib.request, "urlopen", side_effect=self.api.urlopen), contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = cli.main(argv)
        return code, stdout.getvalue(), stderr.getvalue()

    def common(self, command, *tail):
        """Build common compact-JSON command arguments."""

        return ["--json", "--http-port", str(self.port), command, *tail]

    def test_info_config_value_status_and_reset_route_interactions(self):
        """Verify read commands and reset use their documented HTTP routes."""

        for command in ("info", "get-identity", "get-config", "get-value", "get-network", "status"):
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

    def test_set_identity_validates_locally_and_uses_the_identity_route(self):
        """Set and clear labels while rejecting invalid text before network mutation."""

        code, stdout, stderr = self.invoke(
            self.common("set-identity", "127.0.0.1", "rack 3-board_2")
        )
        self.assertEqual(code, 0, stderr)
        self.assertEqual(json.loads(stdout), {"identity": "rack 3-board_2"})
        self.assertIn(
            ("PUT", "/api/v1/identity", {"identity": "rack 3-board_2"}),
            self.api.requests,
        )
        code, stdout, stderr = self.invoke(
            self.common("set-identity", "127.0.0.1", "")
        )
        self.assertEqual(code, 0, stderr)
        self.assertEqual(json.loads(stdout), {"identity": ""})
        request_count = len(self.api.requests)
        code, _stdout, _stderr = self.invoke(
            self.common("set-identity", "127.0.0.1", "bad/name")
        )
        self.assertEqual(code, cli.EXIT_VALIDATION)
        self.assertEqual(len(self.api.requests), request_count)

    def test_configure_and_set_value_send_valid_puts(self):
        """Verify convenience configuration and held-value PUT bodies."""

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

    def test_get_and_set_network_use_strict_resources_and_restart_response(self):
        """Exercise DHCP/static CLI routes without hiding the reconnect contract."""

        code, stdout, stderr = self.invoke(
            self.common("get-network", "127.0.0.1")
        )
        self.assertEqual(code, 0, stderr)
        self.assertEqual(json.loads(stdout)["mode"], "dhcp")
        code, stdout, stderr = self.invoke(
            self.common(
                "set-network",
                "127.0.0.1",
                "static",
                "--address",
                "192.168.30.80",
                "--gateway",
                "192.168.30.1",
                "--netmask",
                "255.255.255.0",
                "--dns",
                "192.168.30.1",
            )
        )
        self.assertEqual(code, 0, stderr)
        response = json.loads(stdout)
        self.assertTrue(response["restart"]["scheduled"])
        self.assertEqual(response["restart"]["reconnect"], "http://192.168.30.80:8080")
        self.assertIn(
            (
                "PUT",
                "/api/v1/network",
                {
                    "mode": "static",
                    "ipv4": {
                        "address": "192.168.30.80",
                        "gateway": "192.168.30.1",
                        "netmask": "255.255.255.0",
                    },
                    "dns": "192.168.30.1",
                },
            ),
            self.api.requests,
        )

    def test_set_network_rejects_partial_static_or_verbose_dhcp_locally(self):
        """Do not send ambiguous mode changes to the board."""

        code, _stdout, _stderr = self.invoke(
            self.common("set-network", "127.0.0.1", "static", "--address", "192.0.2.2")
        )
        self.assertEqual(code, cli.EXIT_VALIDATION)
        code, _stdout, _stderr = self.invoke(
            self.common("set-network", "127.0.0.1", "dhcp", "--dns", "192.0.2.1")
        )
        self.assertEqual(code, cli.EXIT_VALIDATION)

    def test_stable_json_error_and_exit_codes(self):
        """Keep validation/usage failures machine-readable and exit-stable."""

        code, stdout, stderr = self.invoke(["--json", "--timeout", "0", "info", "127.0.0.1"])
        self.assertEqual((code, stdout), (cli.EXIT_VALIDATION, ""))
        error = json.loads(stderr)["error"]
        self.assertEqual(error["code"], "validation_error")
        code, _stdout, stderr = self.invoke(["--json", "info"])
        self.assertEqual(code, cli.EXIT_USAGE)
        self.assertEqual(json.loads(stderr)["error"]["code"], "usage_error")

    def test_api_error_preserves_http_status_and_machine_response(self):
        """Expose HTTP status and server error JSON to calling automation."""

        with mock.patch.object(cli.urllib.request, "urlopen", side_effect=self.api.urlopen), self.assertRaises(cli.ApiError) as raised:
            cli.api_request("127.0.0.1", self.port, "/api/v1/missing", 1)
        self.assertEqual(raised.exception.status, 404)
        self.assertEqual(raised.exception.response["error"]["code"], "not_found")

    def test_discovery_is_concurrent_and_results_are_sorted(self):
        """Measure overlapping probes while requiring deterministic IP order."""

        lock = threading.Lock()
        active = 0
        peak = 0

        def probe(host, *_args, **_kwargs):
            """Track simultaneous fake probes and return a valid tester identity."""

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
        self.assertTrue(all(item["info"]["identity"] == "" for item in found))

    def test_info_accepts_legacy_v1_without_identity_but_rejects_invalid_identity(self):
        """Keep rolling-fleet discovery compatible while validating new labels."""

        legacy = {"device_type": cli.DEVICE_TYPE, "api_version": cli.API_VERSION}
        self.assertEqual(cli.validate_info(legacy)["identity"], "")
        with self.assertRaisesRegex(cli.ProtocolError, "identity"):
            cli.validate_info({**legacy, "identity": "bad/name"})

    def test_discovery_rejects_oversized_or_ipv6_network(self):
        """Bound accidental scans and document the IPv4-only discovery contract."""

        args = argparse.Namespace(cidr="10.0.0.0/8", max_hosts=16, workers=2, http_port=8080, timeout=1)
        with self.assertRaisesRegex(cli.ValidationError, "increase --max-hosts"):
            cli.command_discover(args)
        args.cidr = "2001:db8::/126"
        with self.assertRaisesRegex(cli.ValidationError, "IPv4"):
            cli.command_discover(args)


class PollConnection:
    """In-memory duplex socket that answers each valid poll with raw value 253."""

    def __init__(self):
        """Start with no response bytes and an open synthetic connection."""

        self.payload = b""
        self.closed = False

    def settimeout(self, _timeout):
        """Accept the socket API call; in-memory operations cannot block."""

        pass

    def sendall(self, request):
        """Validate the request and stage its matching FC04 response."""

        transaction, protocol, length, unit, function, address, count = struct.unpack(">HHHBBHH", request)
        if (protocol, length, function, address, count) != (0, 6, 4, 0, 1):
            raise AssertionError("poll sent an invalid FC04 request")
        self.payload = fc04_response(transaction, unit, [253])

    def recv(self, length):
        """Consume up to length response bytes."""

        chunk, self.payload = self.payload[:length], self.payload[length:]
        return chunk

    def close(self):
        """Record that reconnect polling closed this session."""

        self.closed = True


class LedConnection(PollConnection):
    """Synthetic duplex session for one CLI FC01 or FC05 LED operation."""

    def __init__(self, initial=False):
        super().__init__()
        self.state = initial

    def sendall(self, request):
        """Stage FC01 feedback or the mandatory byte-for-byte FC05 echo."""

        transaction, protocol, length, unit, function, address, value = struct.unpack(
            ">HHHBBHH", request
        )
        if (protocol, length, address) != (0, 6, 0):
            raise AssertionError("LED command sent invalid MBAP or address")
        if function == 1:
            if value != 1:
                raise AssertionError("FC01 quantity was not one")
            self.payload = fc01_response(transaction, unit, self.state)
        elif function == 5:
            if value not in (0x0000, 0xFF00):
                raise AssertionError("FC05 value was not canonical")
            self.state = value == 0xFF00
            self.payload = request
        else:
            raise AssertionError("unexpected LED function")


class PollEndToEndTests(unittest.TestCase):
    """Verify poll uses fetched config and deliberately reconnects when asked."""

    def test_poll_uses_http_config_and_reconnects(self):
        """Run two complete polls and require a fresh connection for each."""

        config = default_config()
        connections = []

        def connect(*_args, **_kwargs):
            """Factory that records every synthetic polling session."""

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

    def test_read_led_and_write_led_use_fetched_port_unit_and_validate_wire(self):
        """Run both LED commands through their complete CLI and protocol paths."""

        config = default_config()
        config["modbus"].update({"port": 2502, "unit_id": 4})
        connections = [LedConnection(True), LedConnection(False)]
        with mock.patch.object(cli, "get_config", return_value=config), mock.patch.object(
            cli.socket, "create_connection", side_effect=connections
        ):
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                self.assertEqual(cli.main(["--json", "read-led", "192.0.2.1"]), 0)
                self.assertEqual(cli.main(["--json", "write-led", "192.0.2.1", "on"]), 0)
        rows = [json.loads(line) for line in output.getvalue().splitlines()]
        self.assertEqual(rows[0]["function_code"], 1)
        self.assertTrue(rows[0]["led"])
        self.assertEqual(rows[1]["function_code"], 5)
        self.assertTrue(rows[1]["led"])
        self.assertTrue(all(connection.closed for connection in connections))


if __name__ == "__main__":
    unittest.main()
