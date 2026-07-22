#!/usr/bin/env python3
"""Explicit live-board verification for the configurable Modbus tester.

Normal unittest discovery does not select this file. Run it deliberately:

  python3 tests/live_modbus_tester.py --host 192.168.30.77 --allow-write

The suite changes persistent identity, tester configuration, values, and LED,
exercises reset, then restores the initial snapshot in a finally-style class cleanup. It never
uploads OTA firmware or reboots the board. A two-phase manual-reboot workflow is
available through --persistence-prepare/--persistence-verify; prepare leaves a
test profile active so the operator can reboot before running verify.
"""

from __future__ import annotations

import argparse
import copy
import importlib.util
import io
import ipaddress
import json
import socket
import sys
import time
import unittest
import urllib.error
import urllib.request
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CLI_PATH = ROOT / "scripts" / "modbus_tester_cli.py"
SPEC = importlib.util.spec_from_file_location("modbus_tester_cli_live", CLI_PATH)
assert SPEC is not None and SPEC.loader is not None
cli = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = cli
SPEC.loader.exec_module(cli)

OPTIONS = None


def raw_http(path, method="GET", body=None, content_type="application/json"):
    """Send arbitrary bytes and return status, parsed JSON if possible, and raw body."""

    url = f"http://{OPTIONS.host}:{OPTIONS.http_port}{path}"
    request = urllib.request.Request(url, data=body, method=method)
    request.add_header("Accept", "application/json")
    if body is not None:
        request.add_header("Content-Type", content_type)
    try:
        with urllib.request.urlopen(request, timeout=OPTIONS.timeout) as response:
            raw = response.read()
            status = response.status
    except urllib.error.HTTPError as error:
        status = error.code
        raw = error.read()
    try:
        parsed = json.loads(raw.decode("utf-8")) if raw else None
    except (UnicodeDecodeError, json.JSONDecodeError):
        parsed = None
    return status, parsed, raw


def json_http(path, method="GET", value=None):
    """Compactly encode a JSON value, then use the raw status-preserving helper."""

    body = None if value is None else json.dumps(value, separators=(",", ":")).encode()
    return raw_http(path, method, body)


def api(path, method="GET", value=None):
    """Use production CLI request/validation behavior for successful live calls."""

    return cli.api_request(
        OPTIONS.host, OPTIONS.http_port, path, OPTIONS.timeout, method=method, body=value
    )


def assert_error(test, status, response, expected_status):
    """Assert both HTTP status and the stable machine-readable error envelope."""

    test.assertEqual(status, expected_status, response)
    test.assertIsInstance(response, dict)
    test.assertIsInstance(response.get("error"), dict)
    test.assertIsInstance(response["error"].get("code"), str)
    test.assertIsInstance(response["error"].get("message"), str)


def wait_for_listener(port, timeout=8.0):
    """Wait through transitional listening=false until the requested rebind completes."""

    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        last = api("/api/v1/status")
        modbus = last.get("modbus", {})
        if modbus.get("listening") is True and modbus.get("port") == port:
            return last
        time.sleep(0.1)
    raise AssertionError(f"Modbus listener did not bind port {port}: {last!r}")


def modbus_read(config, transaction=0x4A31):
    """Perform one real TCP FC04 request and decode it with production CLI logic."""

    modbus = config["modbus"]
    with socket.create_connection(
        (OPTIONS.host, modbus["port"]), timeout=OPTIONS.timeout
    ) as connection:
        connection.settimeout(OPTIONS.timeout)
        connection.sendall(
            cli.build_fc04_request(
                transaction,
                modbus["unit_id"],
                modbus["register_address"],
                modbus["register_count"],
            )
        )
        registers = cli.receive_fc04_response(
            connection, transaction, modbus["unit_id"], modbus["register_count"]
        )
    raw, value = cli.decode_registers(registers, config)
    return registers, raw, value


def modbus_exchange(config, pdu, transaction):
    """Send one raw PDU and return its identity-checked response PDU."""

    modbus = config["modbus"]
    request = (
        transaction.to_bytes(2, "big")
        + b"\x00\x00"
        + (len(pdu) + 1).to_bytes(2, "big")
        + bytes((modbus["unit_id"],))
        + pdu
    )
    with socket.create_connection(
        (OPTIONS.host, modbus["port"]), timeout=OPTIONS.timeout
    ) as connection:
        connection.settimeout(OPTIONS.timeout)
        connection.sendall(request)
        mbap = cli.receive_exact(connection, 7)
        response_transaction = int.from_bytes(mbap[0:2], "big")
        protocol = int.from_bytes(mbap[2:4], "big")
        length = int.from_bytes(mbap[4:6], "big")
        unit = mbap[6]
        response_pdu = cli.receive_exact(connection, length - 1)
    if (response_transaction, protocol, unit) != (
        transaction,
        0,
        modbus["unit_id"],
    ):
        raise AssertionError(f"invalid response MBAP: {mbap!r}")
    return response_pdu


def modbus_led_read(config, transaction=0x5A01):
    """Read coil zero and validate production CLI FC01 response behavior."""

    modbus = config["modbus"]
    with socket.create_connection(
        (OPTIONS.host, modbus["port"]), timeout=OPTIONS.timeout
    ) as connection:
        connection.settimeout(OPTIONS.timeout)
        connection.sendall(cli.build_fc01_request(transaction, modbus["unit_id"]))
        return cli.receive_fc01_response(connection, transaction, modbus["unit_id"])


def modbus_led_write(config, on, transaction=0x5A02):
    """Write coil zero and validate that FC05 echoes the request exactly."""

    modbus = config["modbus"]
    with socket.create_connection(
        (OPTIONS.host, modbus["port"]), timeout=OPTIONS.timeout
    ) as connection:
        connection.settimeout(OPTIONS.timeout)
        connection.sendall(
            cli.build_fc05_request(transaction, modbus["unit_id"], on)
        )
        return cli.receive_fc05_response(
            connection, transaction, modbus["unit_id"], on
        )


def restore_snapshot(config, value, identity):
    """Restore exact config/value/identity without assuming value is currently settable."""

    # Make the held value settable first, restore it, then restore the exact mode.
    try:
        temporary = copy.deepcopy(config)
        temporary["generator"]["mode"] = "manual"
        api("/api/v1/config", "PUT", temporary)
        wait_for_listener(temporary["modbus"]["port"])
        try:
            api("/api/v1/value", "PUT", {"value": value})
        finally:
            api("/api/v1/config", "PUT", config)
            wait_for_listener(config["modbus"]["port"])
    finally:
        api("/api/v1/identity", "PUT", {"identity": identity})


class LiveBoardTests(unittest.TestCase):
    """Ordered hardware tests that mutate state and always restore the initial snapshot."""

    @classmethod
    def setUpClass(cls):
        """Capture original state and choose a non-conflicting rebind-test port."""

        if OPTIONS is None or not OPTIONS.allow_write:
            raise unittest.SkipTest("live tests require --host and --allow-write")
        cls.original_config = api("/api/v1/config")
        cls.original_value = api("/api/v1/value")["value"]
        cls.original_identity = api("/api/v1/identity")["identity"]
        cli.validate_config(cls.original_config)
        cls.original_led = modbus_led_read(cls.original_config)
        current_port = cls.original_config["modbus"]["port"]
        cls.test_port = OPTIONS.modbus_port or (1503 if current_port == 1502 else 1502)
        if cls.test_port == current_port:
            cls.test_port = 1504 if current_port != 1504 else 1505

    @classmethod
    def tearDownClass(cls):
        """Restore board state; cleanup failure must fail the overall run loudly."""

        if hasattr(cls, "original_config"):
            try:
                restore_snapshot(
                    cls.original_config, cls.original_value, cls.original_identity
                )
                modbus_led_write(cls.original_config, cls.original_led)
            except Exception as error:  # cleanup failure must remain prominent
                print(f"LIVE TEST CLEANUP FAILED: {error}", file=sys.stderr)
                raise

    def test_01_health_and_every_get_endpoint(self):
        """Confirm health plus every read-only management resource."""

        status, health, _raw = raw_http("/health")
        self.assertEqual(status, 200)
        self.assertEqual(health.get("status"), "ok")
        info = api("/api/v1/info")
        self.assertEqual(info.get("device_type"), cli.DEVICE_TYPE)
        self.assertEqual(info.get("api_version"), cli.API_VERSION)
        self.assertIn("firmware_version", info)
        self.assertEqual(info.get("identity"), self.original_identity)
        capabilities = info.get("capabilities", {})
        self.assertIs(capabilities.get("persistent_identity"), True)
        self.assertIs(capabilities.get("persistent_network_config"), True)
        self.assertIs(capabilities.get("fc01_read_coils"), True)
        self.assertIs(capabilities.get("fc05_write_single_coil"), True)
        self.assertEqual(capabilities.get("onboard_led", {}).get("coil_address"), 0)
        self.assertEqual(api("/api/v1/identity"), {"identity": self.original_identity})
        self.assertEqual(cli.validate_config(api("/api/v1/config"))["schema_version"], 1)
        self.assertIsInstance(api("/api/v1/value").get("value"), (int, float))
        network = cli.validate_network_state(api("/api/v1/network"))
        self.assertIn(network["mode"], ("dhcp", "static"))
        status_body = api("/api/v1/status")
        self.assertEqual(status_body.get("status"), "ok")
        self.assertIsInstance(status_body.get("modbus"), dict)

    def test_02_identity_contract_and_info_discovery_field(self):
        """Set a label and reject every invalid resource shape without mutation."""

        expected = {"identity": "live-test board_2"}
        self.assertEqual(api("/api/v1/identity", "PUT", expected), expected)
        self.assertEqual(api("/api/v1/identity"), expected)
        self.assertEqual(api("/api/v1/info")["identity"], expected["identity"])
        invalid = (
            {},
            {"identity": "valid", "unknown": True},
            {"identity": 7},
            {"identity": "bad/name"},
            {"identity": " leading"},
            {"identity": "A" * 64},
        )
        for candidate in invalid:
            with self.subTest(candidate=candidate):
                status, response, _raw = json_http(
                    "/api/v1/identity", "PUT", candidate
                )
                assert_error(self, status, response, 422)
                self.assertEqual(api("/api/v1/identity"), expected)
        status, response, _raw = raw_http(
            "/api/v1/identity",
            "PUT",
            b'{"identity":"first","identity":"second"}',
        )
        assert_error(self, status, response, 422)
        self.assertEqual(api("/api/v1/identity"), expected)

    def test_02_malformed_json_unknown_route_and_invalid_value(self):
        """Confirm malformed/unknown/semantic failures use stable status and JSON."""

        for method, path in (
            ("PUT", "/api/v1/config"),
            ("PUT", "/api/v1/identity"),
            ("PUT", "/api/v1/value"),
            ("PUT", "/api/v1/network"),
            ("POST", "/api/v1/reset"),
        ):
            with self.subTest(method=method, path=path):
                status, response, _raw = raw_http(path, method, b'{"broken":')
                assert_error(self, status, response, 400)
        status, response, _raw = raw_http("/api/v1/does-not-exist")
        assert_error(self, status, response, 404)
        for body in ({"value": "23.4"}, {"value": True}, {"value": 999999}, {}):
            with self.subTest(value_body=body):
                status, response, _raw = json_http("/api/v1/value", "PUT", body)
                assert_error(self, status, response, 422)

    def test_03_invalid_config_matrix_is_atomic(self):
        """Reject invalid types/ranges/widths and prove active config never changes."""

        baseline = api("/api/v1/config")
        cases = []

        def changed(path, value):
            """Clone baseline and replace one nested field for an atomicity case."""

            candidate = copy.deepcopy(baseline)
            cursor = candidate
            for key in path[:-1]:
                cursor = cursor[key]
            cursor[path[-1]] = value
            return candidate

        span = changed(("modbus", "register_address"), 65535)
        span["measurement"]["encoding"]["type"] = "float32"
        span["modbus"]["register_count"] = 2
        cases.extend(
            [
                ("range", changed(("measurement", "minimum"), baseline["measurement"]["maximum"]), 422),
                ("root type", [], 400),
                ("unit low", changed(("modbus", "unit_id"), 0), 422),
                ("unit high", changed(("modbus", "unit_id"), 248), 422),
                ("unit type", changed(("modbus", "unit_id"), "1"), 422),
                ("port low", changed(("modbus", "port"), 0), 422),
                ("port high", changed(("modbus", "port"), 65536), 422),
                ("port type", changed(("modbus", "port"), "502"), 422),
                ("encoding type", changed(("measurement", "encoding", "type"), "uint32"), 422),
                ("register width", changed(("modbus", "register_count"), 2 if baseline["modbus"]["register_count"] == 1 else 1), 422),
                ("register span", span, 422),
            ]
        )
        for name, candidate, expected_status in cases:
            with self.subTest(case=name):
                status, response, _raw = json_http("/api/v1/config", "PUT", candidate)
                assert_error(self, status, response, expected_status)
                self.assertEqual(api("/api/v1/config"), baseline)

    def test_03b_invalid_network_matrix_is_atomic(self):
        """Reject unsafe static resources without saving or triggering a restart."""

        baseline = api("/api/v1/network")
        cases = (
            {"mode": "dhcp", "dns": "192.168.30.1"},
            {"mode": "static"},
            {
                "mode": "static",
                "ipv4": {
                    "address": "192.168.30.0",
                    "gateway": "192.168.30.1",
                    "netmask": "255.255.255.0",
                },
                "dns": "192.168.30.1",
            },
            {
                "mode": "static",
                "ipv4": {
                    "address": "192.168.30.80",
                    "gateway": "192.168.31.1",
                    "netmask": "255.255.255.0",
                },
                "dns": "224.0.0.1",
            },
        )
        for candidate in cases:
            with self.subTest(candidate=candidate):
                status, response, _raw = json_http(
                    "/api/v1/network", "PUT", candidate
                )
                assert_error(self, status, response, 422)
                self.assertEqual(api("/api/v1/network"), baseline)

    def test_04_real_fc04_profiles_rebind_and_forced_reconnect(self):
        """Rebind and verify real uint16, int16, and float32 FC04 wire profiles."""

        base = copy.deepcopy(self.original_config)
        base["modbus"].update(
            {
                "port": self.test_port,
                "unit_id": 17,
                "register_address": 123,
            }
        )
        base["generator"].update({"mode": "manual", "period_ms": 1000})
        profiles = [
            ("uint16", 0.0, 120.0, 0.1, 0.0, "big", "high_first", 23.4),
            ("int16", -100.0, 100.0, 0.1, 0.0, "little", "high_first", -12.3),
            ("float32", -1000.0, 1000.0, 1.0, 0.0, "little", "low_first", 12.5),
        ]
        for encoding_type, minimum, maximum, scale, offset, byte_order, word_order, held in profiles:
            with self.subTest(encoding=encoding_type):
                config = copy.deepcopy(base)
                config["modbus"]["register_count"] = 2 if encoding_type == "float32" else 1
                config["measurement"].update({"minimum": minimum, "maximum": maximum})
                config["measurement"]["encoding"].update(
                    {
                        "type": encoding_type,
                        "scale": scale,
                        "offset": offset,
                        "byte_order": byte_order,
                        "word_order": word_order,
                    }
                )
                config["generator"]["step"] = scale
                returned = api("/api/v1/config", "PUT", config)
                self.assertEqual(returned, config)
                wait_for_listener(self.test_port)
                value_response = api("/api/v1/value", "PUT", {"value": held})
                self.assertAlmostEqual(value_response["value"], held, places=4)
                # Separate TCP sessions prove clients can reconnect after reconfiguration.
                first = modbus_read(config, 0x3210)
                second = modbus_read(config, 0x3211)
                self.assertAlmostEqual(first[2], held, places=3)
                self.assertAlmostEqual(second[2], held, places=3)
                self.assertEqual(len(first[0]), config["modbus"]["register_count"])

    def test_04_sinusoidal_full_cycle(self):
        """Verify minimum, midpoint maximum, and return over one timed cycle."""

        config = copy.deepcopy(self.original_config)
        config["modbus"]["port"] = self.test_port
        config["modbus"]["register_count"] = 1
        config["measurement"].update({"minimum": 0, "maximum": 100})
        config["measurement"]["encoding"].update(
            {
                "type": "uint16",
                "scale": 1,
                "offset": 0,
                "byte_order": "big",
                "word_order": "high_first",
            }
        )
        config["generator"].update(
            {"mode": "sinusoidal", "step": 1, "period_ms": 2000}
        )
        api("/api/v1/config", "PUT", config)
        # Sample immediately: waiting for the listener would consume a material
        # fraction of this deliberately short cycle and obscure its start phase.
        start = api("/api/v1/value")["value"]
        time.sleep(0.9)
        peak = api("/api/v1/value")["value"]
        time.sleep(1.0)
        returned = api("/api/v1/value")["value"]
        self.assertLessEqual(start, 10)
        self.assertGreaterEqual(peak, 90)
        self.assertLessEqual(returned, 10)
        wait_for_listener(self.test_port)

        status, response, _raw = json_http(
            "/api/v1/value", "PUT", {"value": 50}
        )
        assert_error(self, status, response, 422)

    def test_05_reset_status_and_restoreable_state(self):
        """Exercise scoped resets and committed factory defaults/status."""

        config = copy.deepcopy(self.original_config)
        config["generator"]["mode"] = "manual"
        api("/api/v1/config", "PUT", config)
        api("/api/v1/value", "PUT", {"value": config["measurement"]["maximum"]})
        identity = api("/api/v1/identity")
        reset = api("/api/v1/reset", "POST", {"scope": "value"})
        self.assertEqual(reset, {"status": "reset", "scope": "value"})
        self.assertAlmostEqual(api("/api/v1/value")["value"], config["measurement"]["minimum"])
        reset = api("/api/v1/reset", "POST", {"scope": "all"})
        self.assertEqual(reset, {"status": "reset", "scope": "all"})
        default = cli.validate_config(api("/api/v1/config"))
        wait_for_listener(default["modbus"]["port"])
        self.assertEqual(default["modbus"]["port"], 502)
        self.assertEqual(default["modbus"]["unit_id"], 1)
        self.assertEqual(default["measurement"]["encoding"]["type"], "uint16")
        self.assertEqual(default["modbus"]["register_count"], 1)
        self.assertEqual(api("/api/v1/status")["modbus"]["port"], default["modbus"]["port"])
        self.assertEqual(api("/api/v1/identity"), identity)

    def test_06_led_fc01_fc05_and_exception_contract(self):
        """Verify LED feedback/write echo plus address, value, and length errors."""

        config = api("/api/v1/config")
        self.assertFalse(modbus_led_write(config, False, 0x5100))
        self.assertFalse(modbus_led_read(config, 0x5101))
        self.assertTrue(modbus_led_write(config, True, 0x5102))
        self.assertTrue(modbus_led_read(config, 0x5103))

        cases = (
            (b"\x01\x00\x01\x00\x01", b"\x81\x02", "FC01 address"),
            (b"\x01\x00\x00\x00\x02", b"\x81\x03", "FC01 quantity"),
            (b"\x01\x00\x00", b"\x81\x03", "FC01 length"),
            (b"\x05\x00\x01\xff\x00", b"\x85\x02", "FC05 address"),
            (b"\x05\x00\x00\x12\x34", b"\x85\x03", "FC05 value"),
            (b"\x05\x00\x00\xff", b"\x85\x03", "FC05 length"),
            (b"\x03\x00\x00\x00\x01", b"\x83\x01", "unsupported function"),
        )
        for index, (request_pdu, expected, name) in enumerate(cases):
            with self.subTest(case=name):
                response = modbus_exchange(config, request_pdu, 0x5200 + index)
                self.assertEqual(response, expected)

    def test_07_cli_discovery_recognizes_board(self):
        """Run actual concurrent CIDR discovery when the caller supplies a network."""

        if not OPTIONS.cidr:
            self.skipTest("pass --cidr to exercise concurrent CIDR discovery on hardware")
        network = ipaddress.ip_network(OPTIONS.cidr, strict=False)
        self.assertIn(ipaddress.ip_address(OPTIONS.host), network)
        args = argparse.Namespace(
            cidr=OPTIONS.cidr,
            http_port=OPTIONS.http_port,
            timeout=OPTIONS.timeout,
            workers=OPTIONS.workers,
            max_hosts=OPTIONS.max_hosts,
        )
        found = cli.command_discover(args)
        match = [item for item in found if item["host"] == OPTIONS.host]
        self.assertEqual(len(match), 1)
        self.assertEqual(match[0]["info"]["device_type"], cli.DEVICE_TYPE)


def persistence_prepare(path):
    """Save original state and leave a distinctive persistent profile for reboot."""

    original = api("/api/v1/config")
    original_value = api("/api/v1/value")["value"]
    original_identity = api("/api/v1/identity")["identity"]
    expected = copy.deepcopy(original)
    expected["generator"].update({"mode": "manual", "period_ms": 2345})
    expected["modbus"]["unit_id"] = 23 if original["modbus"]["unit_id"] != 23 else 24
    expected = cli.validate_config(expected)
    api("/api/v1/config", "PUT", expected)
    wait_for_listener(expected["modbus"]["port"])
    held = expected["measurement"]["minimum"]
    api("/api/v1/value", "PUT", {"value": held})
    expected_identity = "persistence-identity-test"
    api("/api/v1/identity", "PUT", {"identity": expected_identity})
    state = {
        "host": OPTIONS.host,
        "http_port": OPTIONS.http_port,
        "original_config": original,
        "original_value": original_value,
        "original_identity": original_identity,
        "expected_config": expected,
        "expected_value": held,
        "expected_identity": expected_identity,
    }
    Path(path).write_text(json.dumps(state, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"prepared persistent profile; reboot the board, then run --persistence-verify {path}")


def persistence_verify(path):
    """Verify post-reboot config/value/FC04, then restore original state in finally."""

    state = json.loads(Path(path).read_text(encoding="utf-8"))
    if state["host"] != OPTIONS.host or state["http_port"] != OPTIONS.http_port:
        raise SystemExit("persistence state target does not match --host/--http-port")
    try:
        actual = api("/api/v1/config")
        if actual != state["expected_config"]:
            raise AssertionError(f"configuration did not persist: {actual!r}")
        actual_value = api("/api/v1/value")["value"]
        if abs(actual_value - state["expected_value"]) > 1e-5:
            raise AssertionError(f"value did not persist: {actual_value!r}")
        actual_identity = api("/api/v1/identity")["identity"]
        if actual_identity != state["expected_identity"]:
            raise AssertionError(f"identity did not persist: {actual_identity!r}")
        _registers, _raw, modbus_value = modbus_read(actual)
        if abs(modbus_value - state["expected_value"]) > 1e-3:
            raise AssertionError(f"FC04 value after reboot differs: {modbus_value!r}")
        print("persistent config/value/identity and FC04 verified after reboot")
    finally:
        restore_snapshot(
            state["original_config"],
            state["original_value"],
            state["original_identity"],
        )


def parse_args(argv):
    """Require explicit acknowledgement before any live persistent mutation."""

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True)
    parser.add_argument("--http-port", type=int, default=8080)
    parser.add_argument("--timeout", type=float, default=2.0)
    parser.add_argument("--modbus-port", type=int, help="unused alternate port for rebind test")
    parser.add_argument("--cidr", help="also run real concurrent discovery, e.g. 192.168.30.0/24")
    parser.add_argument("--workers", type=int, default=32)
    parser.add_argument("--max-hosts", type=int, default=4096)
    parser.add_argument(
        "--allow-write",
        action="store_true",
        help="required acknowledgement that the suite changes and resets persistent tester state",
    )
    phases = parser.add_mutually_exclusive_group()
    phases.add_argument("--persistence-prepare", metavar="STATE.json")
    phases.add_argument("--persistence-verify", metavar="STATE.json")
    options = parser.parse_args(argv)
    if not 1 <= options.http_port <= 65535 or options.timeout <= 0:
        parser.error("ports must be 1..65535 and timeout positive")
    if options.modbus_port is not None and not 1 <= options.modbus_port <= 65535:
        parser.error("--modbus-port must be 1..65535")
    if not options.allow_write:
        parser.error("--allow-write is required; live tests alter persistent tester state")
    return options


def main(argv=None):
    """Dispatch persistence phases or the ordered live unittest suite."""

    global OPTIONS
    OPTIONS = parse_args(sys.argv[1:] if argv is None else argv)
    if OPTIONS.persistence_prepare:
        persistence_prepare(OPTIONS.persistence_prepare)
        return 0
    if OPTIONS.persistence_verify:
        persistence_verify(OPTIONS.persistence_verify)
        return 0
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(LiveBoardTests)
    return 0 if unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
