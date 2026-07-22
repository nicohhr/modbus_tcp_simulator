#!/usr/bin/env python3
"""Manage and poll an ESP32 Modbus TCP tester using only the Python standard library.

Management commands use the versioned JSON API on port 8080. Protocol commands
download that board's configuration, then validate complete Modbus TCP MBAP and
PDU responses for the FC01/FC04/FC05 operations they issue.
The board always remains a server; this CLI chooses the board to control.

Exit codes: 0 success, 2 command-line usage, 3 network failure, 4 HTTP API
failure, 5 protocol/response failure, 6 local validation failure, 130 interrupt.
"""

from __future__ import annotations

import argparse
import copy
import datetime as dt
import ipaddress
import json
import math
import socket
import struct
import sys
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
from typing import Any, NoReturn, Sequence


EXIT_OK = 0
EXIT_USAGE = 2
EXIT_NETWORK = 3
EXIT_API = 4
EXIT_PROTOCOL = 5
EXIT_VALIDATION = 6
EXIT_INTERRUPT = 130

DEVICE_TYPE = "modbus-tcp-tester"
API_VERSION = "v1"
MAX_HTTP_BODY = 1024 * 1024
IDENTITY_MAX_BYTES = 63
IDENTITY_ALLOWED_PUNCTUATION = " ._-"
LED_COIL_ADDRESS = 0


class CliError(Exception):
    """A predictable command failure with a stable process exit code."""

    def __init__(self, message: str, exit_code: int, code: str) -> None:
        """Store both human message and stable machine/exit classifications."""

        super().__init__(message)
        self.exit_code = exit_code
        self.code = code


class UsageError(CliError):
    """Invalid command syntax or mutually incompatible arguments."""

    def __init__(self, message: str) -> None:
        """Create a command-usage failure with exit code 2."""

        super().__init__(message, EXIT_USAGE, "usage_error")


class ValidationError(CliError):
    """Locally rejected value/configuration; no unsafe request was sent."""

    def __init__(self, message: str) -> None:
        """Create a local-validation failure with exit code 6."""

        super().__init__(message, EXIT_VALIDATION, "validation_error")


class NetworkError(CliError):
    """DNS, connection, timeout, or socket failure."""

    def __init__(self, message: str) -> None:
        """Create a connectivity failure with exit code 3."""

        super().__init__(message, EXIT_NETWORK, "network_error")


class ProtocolError(CliError):
    """Peer responded, but its JSON or Modbus response violated the contract."""

    def __init__(self, message: str) -> None:
        """Create a peer-protocol failure with exit code 5."""

        super().__init__(message, EXIT_PROTOCOL, "protocol_error")


class ApiError(CliError):
    """The management server returned a non-success HTTP status."""

    def __init__(self, message: str, status: int, response: Any = None) -> None:
        """Preserve HTTP status/body while assigning API exit code 4."""

        super().__init__(message, EXIT_API, "api_error")
        self.status = status
        self.response = response


class ArgumentParser(argparse.ArgumentParser):
    """argparse variant that routes usage failures through stable CLI errors."""

    def error(self, message: str) -> NoReturn:
        """Raise instead of calling argparse's immediate SystemExit."""

        raise UsageError(message)


def timestamp() -> str:
    """Return an unambiguous UTC timestamp used in streaming poll records."""

    return dt.datetime.now(dt.timezone.utc).isoformat(timespec="milliseconds").replace(
        "+00:00", "Z"
    )


def _is_number(value: Any) -> bool:
    """Accept JSON/Python int or float but reject bool (a subclass of int)."""

    return isinstance(value, (int, float)) and not isinstance(value, bool)


def _finite_number(value: Any, name: str) -> float:
    """Validate a numeric API field and normalize it to Python float."""

    if not _is_number(value) or not math.isfinite(float(value)):
        raise ValidationError(f"{name} must be a finite number")
    return float(value)


def _integer(value: Any, name: str, minimum: int, maximum: int) -> int:
    """Validate a true integer in an inclusive range without coercing strings."""

    if not isinstance(value, int) or isinstance(value, bool):
        raise ValidationError(f"{name} must be an integer")
    if not minimum <= value <= maximum:
        raise ValidationError(f"{name} must be between {minimum} and {maximum}")
    return value


def _nearly_integral(value: float) -> bool:
    """Ignore binary floating noise while rejecting a genuinely fractional raw value."""

    return abs(value - round(value)) <= 1e-7 * max(1.0, abs(value))


def _object_member(parent: dict[str, Any], key: str, path: str) -> dict[str, Any]:
    """Fetch a required nested object and produce a path-aware validation error."""

    value = parent.get(key)
    if not isinstance(value, dict):
        raise ValidationError(f"{path}.{key} must be an object")
    return value


def _require_exact_fields(
    value: dict[str, Any], expected: set[str], path: str
) -> None:
    """Enforce strict full-resource shape: every field required, none unknown."""

    actual = set(value)
    missing = sorted(expected - actual)
    extra = sorted(actual - expected)
    if missing or extra:
        parts = []
        if missing:
            parts.append(f"missing {', '.join(missing)}")
        if extra:
            parts.append(f"unknown {', '.join(extra)}")
        raise ValidationError(f"{path} fields are invalid: {'; '.join(parts)}")


def _identity_validation_error(identity: Any) -> str | None:
    """Return the shared firmware/CLI identity validation reason, if any."""

    if not isinstance(identity, str):
        return "identity must be a string"
    if len(identity.encode("utf-8")) > IDENTITY_MAX_BYTES:
        return "identity must be at most 63 bytes"
    if identity and (identity.startswith(" ") or identity.endswith(" ")):
        return "identity must not begin or end with a space"
    if any(
        not (
            character.isascii()
            and (character.isalnum() or character in IDENTITY_ALLOWED_PUNCTUATION)
        )
        for character in identity
    ):
        return "identity may contain only ASCII letters, digits, spaces, '.', '_', and '-'"
    return None


def validate_identity(identity: Any) -> str:
    """Validate a user-settable board label before sending a mutating request."""

    error = _identity_validation_error(identity)
    if error is not None:
        raise ValidationError(error)
    return identity


def validate_config(config: Any) -> dict[str, Any]:
    """Validate v1 exactly and return a copy with register width normalized.

    This intentionally mirrors firmware validation so agents receive useful
    local errors before a mutating PUT. The firmware remains authoritative and
    repeats all checks independently.
    """
    if not isinstance(config, dict):
        raise ValidationError("configuration must be a JSON object")

    _require_exact_fields(
        config, {"schema_version", "modbus", "measurement", "generator"}, "config"
    )

    version = config.get("schema_version")
    if version != 1 or isinstance(version, bool):
        raise ValidationError("schema_version must be 1")

    # Resolve the four nested contract areas before checking their exact keys.
    modbus = _object_member(config, "modbus", "config")
    measurement = _object_member(config, "measurement", "config")
    encoding = _object_member(measurement, "encoding", "config.measurement")
    generator = _object_member(config, "generator", "config")
    _require_exact_fields(
        modbus,
        {
            "port",
            "unit_id",
            "table",
            "function_code",
            "register_address",
            "register_count",
        },
        "config.modbus",
    )
    _require_exact_fields(
        measurement,
        {"engineering_unit", "custom_unit_label", "minimum", "maximum", "encoding"},
        "config.measurement",
    )
    _require_exact_fields(
        encoding, {"type", "scale", "offset", "byte_order", "word_order"},
        "config.measurement.encoding",
    )
    _require_exact_fields(generator, {"mode", "step", "period_ms"}, "config.generator")

    # The v1 Modbus contract is FC04 over one configurable input-register span.
    port = _integer(modbus.get("port"), "modbus.port", 1, 65535)
    if port == 8080:
        raise ValidationError("modbus.port 8080 conflicts with HTTP management and OTA")
    _integer(modbus.get("unit_id"), "modbus.unit_id", 1, 247)
    address = _integer(
        modbus.get("register_address"), "modbus.register_address", 0, 65535
    )
    if modbus.get("table") != "input_registers":
        raise ValidationError("modbus.table must be 'input_registers'")
    if modbus.get("function_code") != 4 or isinstance(
        modbus.get("function_code"), bool
    ):
        raise ValidationError("modbus.function_code must be 4")

    # Width is a consequence of raw type: 16-bit=1 register, float32=2.
    encoding_type = encoding.get("type")
    if encoding_type not in ("uint16", "int16", "float32"):
        raise ValidationError("measurement.encoding.type must be uint16, int16, or float32")
    expected_count = 2 if encoding_type == "float32" else 1
    register_count = _integer(
        modbus.get("register_count"), "modbus.register_count", 1, 2
    )
    if register_count != expected_count:
        raise ValidationError(
            f"modbus.register_count must be {expected_count} for {encoding_type}"
        )
    if address + register_count > 65536:
        raise ValidationError("configured register span exceeds address 65535")

    # Units use stable identifiers; arbitrary text is confined to custom label.
    unit = measurement.get("engineering_unit")
    allowed_units = ("degC", "degF", "percent", "bar", "psi", "volt", "ampere", "custom")
    if unit not in allowed_units:
        raise ValidationError(
            "measurement.engineering_unit must be degC, degF, percent, bar, psi, "
            "volt, ampere, or custom"
        )
    label = measurement.get("custom_unit_label")
    if not isinstance(label, str) or len(label.encode("utf-8")) > 31:
        raise ValidationError("measurement.custom_unit_label must be 0..31 UTF-8 bytes")
    if unit == "custom" and not label:
        raise ValidationError(
            "measurement.custom_unit_label is required when engineering_unit is custom"
        )
    if unit != "custom" and label:
        raise ValidationError(
            "measurement.custom_unit_label must be empty for a standard engineering unit"
        )
    if label and any(
        not (character.isascii() and (character.isalnum() or character in " _%./-"))
        for character in label
    ):
        raise ValidationError(
            "measurement.custom_unit_label contains an unsupported character"
        )

    minimum = _finite_number(measurement.get("minimum"), "measurement.minimum")
    maximum = _finite_number(measurement.get("maximum"), "measurement.maximum")
    if minimum >= maximum:
        raise ValidationError("measurement.minimum must be less than measurement.maximum")

    scale = _finite_number(encoding.get("scale"), "measurement.encoding.scale")
    offset = _finite_number(encoding.get("offset"), "measurement.encoding.offset")
    if scale <= 0:
        raise ValidationError("measurement.encoding.scale must be greater than zero")
    if encoding.get("byte_order") not in ("big", "little"):
        raise ValidationError("measurement.encoding.byte_order must be big or little")
    if encoding.get("word_order") not in ("high_first", "low_first"):
        raise ValidationError(
            "measurement.encoding.word_order must be high_first or low_first"
        )
    if encoding_type != "float32" and encoding.get("word_order") != "high_first":
        raise ValidationError("16-bit encodings require word_order high_first")

    # Convert engineering endpoints back through raw=(value-offset)/scale.
    raw_limits = {
        "uint16": (0.0, 65535.0),
        "int16": (-32768.0, 32767.0),
    }
    if encoding_type in raw_limits:
        raw_values = ((minimum - offset) / scale, (maximum - offset) / scale)
        raw_min, raw_max = raw_limits[encoding_type]
        if min(raw_values) < raw_min or max(raw_values) > raw_max:
            raise ValidationError(
                "measurement range is not representable by the configured encoding, "
                "scale, and offset"
            )
        if any(not _nearly_integral(raw) for raw in raw_values):
            raise ValidationError(
                "measurement range endpoints must be exactly representable by the "
                "configured integer scale and offset"
            )
    else:
        for endpoint in (minimum, maximum):
            raw = (endpoint - offset) / scale
            try:
                struct.pack(">f", raw)
            except (OverflowError, struct.error) as error:
                raise ValidationError(
                    "measurement range is not representable as float32"
                ) from error

    mode = generator.get("mode")
    if mode not in ("ramp", "constant", "manual", "sinusoidal"):
        raise ValidationError(
            "generator.mode must be ramp, constant, manual, or sinusoidal"
        )
    step = _finite_number(generator.get("step"), "generator.step")
    if step <= 0 or step > maximum - minimum:
        raise ValidationError(
            "generator.step must be positive and no larger than the measurement range"
        )
    if encoding_type in ("uint16", "int16") and not _nearly_integral(step / scale):
        raise ValidationError(
            "generator.step must be exactly representable by the integer encoding scale"
        )
    _integer(generator.get("period_ms"), "generator.period_ms", 100, 3_600_000)

    # Keep this assignment explicit: configure is a full replacement, and width is
    # a property of the selected encoding rather than free user input.
    normalized = copy.deepcopy(config)
    normalized["modbus"]["port"] = port
    normalized["modbus"]["register_count"] = expected_count
    return normalized


def validate_value(value: Any, config: dict[str, Any] | None = None) -> float | int:
    """Validate a requested engineering value, optionally against board config."""

    numeric = _finite_number(value, "value")
    if config is not None:
        minimum = float(config["measurement"]["minimum"])
        maximum = float(config["measurement"]["maximum"])
        if not minimum <= numeric <= maximum:
            raise ValidationError(f"value must be between {minimum:g} and {maximum:g}")
        encoding = config["measurement"]["encoding"]
        if encoding["type"] in ("uint16", "int16"):
            raw = (numeric - float(encoding["offset"])) / float(encoding["scale"])
            quantized = (
                round(raw) * float(encoding["scale"]) + float(encoding["offset"])
            )
            tolerance = max(1e-9, float(encoding["scale"]) * 1e-6)
            if abs(quantized - numeric) > tolerance:
                raise ValidationError(
                    "value is not representable with the configured integer scale and offset"
                )
    if isinstance(value, int) and not isinstance(value, bool):
        return value
    return numeric


def _ipv4(value: Any, name: str) -> ipaddress.IPv4Address:
    """Parse one strict dotted-decimal IPv4 string without coercion."""

    if not isinstance(value, str):
        raise ValidationError(f"{name} must be a dotted-decimal IPv4 string")
    try:
        address = ipaddress.ip_address(value)
    except ValueError as error:
        raise ValidationError(f"{name} must be a dotted-decimal IPv4 string") from error
    if not isinstance(address, ipaddress.IPv4Address) or str(address) != value:
        raise ValidationError(f"{name} must be a canonical dotted-decimal IPv4 string")
    return address


def _safe_unicast(address: ipaddress.IPv4Address, name: str) -> None:
    """Reject zero-net, loopback, multicast, and reserved high addresses."""

    first_octet = int(address) >> 24
    if first_octet in (0, 127) or first_octet >= 224:
        raise ValidationError(f"{name} must be a usable unicast IPv4 address")


def validate_network_update(value: Any) -> dict[str, Any]:
    """Validate the strict mode-specific PUT /network resource."""

    if not isinstance(value, dict):
        raise ValidationError("network configuration must be a JSON object")
    mode = value.get("mode")
    if mode == "dhcp":
        _require_exact_fields(value, {"mode"}, "network")
        return {"mode": "dhcp"}
    if mode != "static":
        raise ValidationError("network.mode must be dhcp or static")

    _require_exact_fields(value, {"mode", "ipv4", "dns"}, "network")
    ipv4 = _object_member(value, "ipv4", "network")
    _require_exact_fields(ipv4, {"address", "gateway", "netmask"}, "network.ipv4")
    address = _ipv4(ipv4.get("address"), "network.ipv4.address")
    gateway = _ipv4(ipv4.get("gateway"), "network.ipv4.gateway")
    netmask = _ipv4(ipv4.get("netmask"), "network.ipv4.netmask")
    dns = _ipv4(value.get("dns"), "network.dns")
    _safe_unicast(address, "network.ipv4.address")
    _safe_unicast(gateway, "network.ipv4.gateway")
    _safe_unicast(dns, "network.dns")
    try:
        network = ipaddress.IPv4Network(f"{address}/{netmask}", strict=False)
    except ValueError as error:
        raise ValidationError(
            "network.ipv4.netmask must be a contiguous IPv4 netmask"
        ) from error
    if not 1 <= network.prefixlen <= 30:
        raise ValidationError("network.ipv4.netmask prefix length must be from 1 to 30")
    if address in (network.network_address, network.broadcast_address):
        raise ValidationError("network.ipv4.address cannot be the network or broadcast address")
    if gateway not in network:
        raise ValidationError("network.ipv4.gateway must be in the address subnet")
    if gateway in (network.network_address, network.broadcast_address) or gateway == address:
        raise ValidationError("network.ipv4.gateway must be a distinct usable subnet host")
    return copy.deepcopy(value)


def validate_network_state(value: Any) -> dict[str, Any]:
    """Validate GET /network's active mode and runtime IPv4/DNS snapshot."""

    if not isinstance(value, dict):
        raise ProtocolError("network response must be a JSON object")
    try:
        _require_exact_fields(value, {"mode", "ipv4", "dns"}, "network")
        if value.get("mode") not in ("dhcp", "static"):
            raise ValidationError("network.mode must be dhcp or static")
        ipv4 = _object_member(value, "ipv4", "network")
        _require_exact_fields(ipv4, {"address", "gateway", "netmask"}, "network.ipv4")
        _ipv4(ipv4.get("address"), "network.ipv4.address")
        _ipv4(ipv4.get("gateway"), "network.ipv4.gateway")
        _ipv4(ipv4.get("netmask"), "network.ipv4.netmask")
        _ipv4(value.get("dns"), "network.dns")
    except ValidationError as error:
        raise ProtocolError(f"invalid network response: {error}") from error
    return copy.deepcopy(value)


def _host_for_url(host: str) -> str:
    """Validate a bare host and add URL brackets only for a valid IPv6 address."""

    candidate = host.strip()
    if not candidate or "/" in candidate or candidate.startswith(("http://", "https://")):
        raise ValidationError("host must be a hostname or IP address without a URL scheme")
    if any(character.isspace() or character in "?#@" for character in candidate):
        raise ValidationError("host contains an invalid character")
    if candidate.startswith("["):
        if not candidate.endswith("]"):
            raise ValidationError("bracketed IPv6 host is missing a closing bracket")
        address = candidate[1:-1]
        try:
            if ipaddress.ip_address(address).version != 6:
                raise ValueError
        except ValueError as error:
            raise ValidationError("brackets are only valid around an IPv6 address") from error
        return candidate
    if ":" in candidate:
        try:
            if ipaddress.ip_address(candidate).version != 6:
                raise ValueError
        except ValueError as error:
            raise ValidationError("host contains an invalid IPv6 address or embedded port") from error
        return f"[{candidate}]"
    if "[" in candidate or "]" in candidate:
        raise ValidationError("host contains an invalid bracket")
    return candidate


def api_request(
    host: str,
    http_port: int,
    path: str,
    timeout: float,
    method: str = "GET",
    body: Any = None,
) -> Any:
    """Perform one bounded JSON management request and classify failures.

    HTTP status failures become ApiError, inability to reach the peer becomes
    NetworkError, and a successful but malformed response becomes ProtocolError.
    """

    if not path.startswith("/api/v1/"):
        raise ValidationError("management API path must start with /api/v1/")
    host_part = _host_for_url(host)
    url = f"http://{host_part}:{http_port}{path}"
    data = None
    headers = {"Accept": "application/json", "User-Agent": "modbus-tester-cli/1"}
    # Compact JSON is deterministic and allow_nan=False keeps it standards-compliant.
    if body is not None:
        data = json.dumps(body, allow_nan=False, separators=(",", ":")).encode("utf-8")
        headers["Content-Type"] = "application/json"
    request = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            raw = response.read(MAX_HTTP_BODY + 1)
            if len(raw) > MAX_HTTP_BODY:
                raise ProtocolError("HTTP response exceeds 1 MiB")
            status = response.status
    except urllib.error.HTTPError as error:
        # Preserve both stable server JSON and HTTP status for automation.
        raw = error.read(MAX_HTTP_BODY + 1)
        parsed: Any = None
        try:
            parsed = json.loads(raw.decode("utf-8")) if raw else None
        except (UnicodeDecodeError, json.JSONDecodeError):
            parsed = None
        message = f"HTTP {error.code} from {path}"
        if isinstance(parsed, dict) and isinstance(parsed.get("error"), dict):
            api_message = parsed["error"].get("message")
            if isinstance(api_message, str) and api_message:
                message = f"{message}: {api_message}"
        raise ApiError(message, error.code, parsed) from error
    except (urllib.error.URLError, TimeoutError, socket.timeout, OSError) as error:
        reason = getattr(error, "reason", error)
        raise NetworkError(f"cannot reach {host}:{http_port}: {reason}") from error

    if not 200 <= status < 300:
        raise ApiError(f"unexpected HTTP status {status} from {path}", status)
    if not raw:
        return None
    try:
        result = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise ProtocolError(f"{path} returned malformed JSON") from error
    if not isinstance(result, dict):
        raise ProtocolError(f"{path} must return a JSON object")
    return result


def validate_info(info: Any) -> dict[str, Any]:
    """Recognize this API and normalize pre-identity v1 firmware to an empty label."""

    if not isinstance(info, dict):
        raise ProtocolError("info response must be a JSON object")
    if info.get("device_type") != DEVICE_TYPE or info.get("api_version") != API_VERSION:
        raise ProtocolError(
            f"endpoint is not a {DEVICE_TYPE} implementing API {API_VERSION}"
        )
    normalized = copy.deepcopy(info)
    identity = normalized.get("identity", "")
    error = _identity_validation_error(identity)
    if error is not None:
        raise ProtocolError(f"info response {error}")
    normalized["identity"] = identity
    return normalized


def receive_exact(connection: socket.socket, length: int) -> bytes:
    """Read exactly ``length`` stream bytes or fail if the peer closes early."""

    data = bytearray()
    while len(data) < length:
        chunk = connection.recv(length - len(data))
        if not chunk:
            raise ProtocolError("Modbus connection closed during response")
        data.extend(chunk)
    return bytes(data)


def build_fc04_request(
    transaction_id: int, unit_id: int, register_address: int, register_count: int
) -> bytes:
    """Build MBAP + FC04 request using big-endian Modbus TCP wire fields.

    ``>HHHBBHH`` is transaction, protocol=0, MBAP length=6, unit, function=4,
    starting register, and register quantity.
    """

    return struct.pack(
        ">HHHBBHH",
        transaction_id,
        0,
        6,
        unit_id,
        0x04,
        register_address,
        register_count,
    )


def build_fc01_request(transaction_id: int, unit_id: int) -> bytes:
    """Build a Read Coils request for the fixed onboard-LED coil zero."""

    return struct.pack(
        ">HHHBBHH", transaction_id, 0, 6, unit_id, 0x01, LED_COIL_ADDRESS, 1
    )


def build_fc05_request(transaction_id: int, unit_id: int, on: bool) -> bytes:
    """Build a Write Single Coil request using the only two legal FC05 values."""

    return struct.pack(
        ">HHHBBHH",
        transaction_id,
        0,
        6,
        unit_id,
        0x05,
        LED_COIL_ADDRESS,
        0xFF00 if on else 0x0000,
    )


def receive_modbus_pdu(
    connection: socket.socket,
    expected_transaction_id: int,
    expected_unit_id: int,
    expected_function: int,
) -> bytes:
    """Receive one response and validate common MBAP identity and exceptions."""

    mbap = receive_exact(connection, 7)
    transaction_id, protocol_id, length, unit_id = struct.unpack(">HHHB", mbap)
    if not 2 <= length <= 254:
        raise ProtocolError(f"invalid MBAP length {length}")
    pdu = receive_exact(connection, length - 1)
    if transaction_id != expected_transaction_id:
        raise ProtocolError(
            f"transaction {transaction_id}, expected {expected_transaction_id}"
        )
    if protocol_id != 0:
        raise ProtocolError(f"protocol id {protocol_id}, expected 0")
    if unit_id != expected_unit_id:
        raise ProtocolError(f"unit id {unit_id}, expected {expected_unit_id}")
    if len(pdu) == 2 and pdu[0] == (expected_function | 0x80):
        raise ProtocolError(f"Modbus exception 0x{pdu[1]:02x}")
    if not pdu or pdu[0] != expected_function:
        actual = "empty" if not pdu else f"0x{pdu[0]:02x}"
        raise ProtocolError(
            f"function {actual}, expected 0x{expected_function:02x}"
        )
    return pdu


def receive_fc04_response(
    connection: socket.socket,
    expected_transaction_id: int,
    expected_unit_id: int,
    expected_register_count: int,
) -> list[int]:
    """Receive and validate MBAP identity plus exact FC04 response shape."""

    pdu = receive_modbus_pdu(
        connection, expected_transaction_id, expected_unit_id, 0x04
    )
    expected_byte_count = expected_register_count * 2
    expected_length = expected_byte_count + 3
    length = len(pdu) + 1
    if length != expected_length:
        raise ProtocolError(
            f"FC04 response length {length}, expected {expected_length}"
        )
    if pdu[1] != expected_byte_count:
        raise ProtocolError(
            f"byte count {pdu[1]}, expected {expected_byte_count}"
        )
    # Return transport-level 16-bit words; decode_registers applies contract order.
    return list(struct.unpack(f">{expected_register_count}H", pdu[2:]))


def receive_fc01_response(
    connection: socket.socket, expected_transaction_id: int, expected_unit_id: int
) -> bool:
    """Validate the exact one-byte FC01 feedback response for coil zero."""

    pdu = receive_modbus_pdu(
        connection, expected_transaction_id, expected_unit_id, 0x01
    )
    if len(pdu) != 3:
        raise ProtocolError(f"FC01 response length {len(pdu) + 1}, expected 4")
    if pdu[1] != 1:
        raise ProtocolError(f"byte count {pdu[1]}, expected 1")
    if pdu[2] not in (0x00, 0x01):
        raise ProtocolError("FC01 response contains nonzero padding bits")
    return pdu[2] == 0x01


def receive_fc05_response(
    connection: socket.socket,
    expected_transaction_id: int,
    expected_unit_id: int,
    expected_on: bool,
) -> bool:
    """Require FC05 success to echo the requested coil address and raw value."""

    pdu = receive_modbus_pdu(
        connection, expected_transaction_id, expected_unit_id, 0x05
    )
    expected = struct.pack(
        ">BHH", 0x05, LED_COIL_ADDRESS, 0xFF00 if expected_on else 0x0000
    )
    if pdu != expected:
        raise ProtocolError("FC05 response did not echo the request")
    return expected_on


def decode_registers(registers: Sequence[int], config: dict[str, Any]) -> tuple[Any, float]:
    """Decode raw Modbus words using configured type/order/scale and range.

    Modbus transports each register as a big-endian word. ``byte_order`` may
    reverse bytes within each word, then ``word_order`` may reverse float32's
    two words. Finally engineering = raw * scale + offset.
    """

    encoding = config["measurement"]["encoding"]
    encoding_type = encoding["type"]
    expected_count = 2 if encoding_type == "float32" else 1
    if len(registers) != expected_count:
        raise ProtocolError(
            f"received {len(registers)} registers, expected {expected_count}"
        )

    # Start from the actual two network bytes carried by each register.
    words = [struct.pack(">H", word) for word in registers]
    if encoding_type == "float32" and encoding["word_order"] == "low_first":
        words.reverse()
    if encoding["byte_order"] == "little":
        words = [word[::-1] for word in words]
    raw_bytes = b"".join(words)

    format_by_type = {"uint16": ">H", "int16": ">h", "float32": ">f"}
    raw_value = struct.unpack(format_by_type[encoding_type], raw_bytes)[0]
    if isinstance(raw_value, float) and not math.isfinite(raw_value):
        raise ProtocolError("Modbus float32 value is not finite")
    value = float(raw_value) * float(encoding["scale"]) + float(encoding["offset"])
    # Integer registers and float32 carry less precision than a Python double;
    # normalize harmless binary artifacts such as 10.600000000000001 in JSON.
    value = float(format(value, ".12g"))
    if not math.isfinite(value):
        raise ProtocolError("decoded engineering value is not finite")

    minimum = float(config["measurement"]["minimum"])
    maximum = float(config["measurement"]["maximum"])
    tolerance = max(abs(minimum), abs(maximum), 1.0) * 1e-6
    if value < minimum - tolerance or value > maximum + tolerance:
        raise ProtocolError(
            f"decoded value {value:g} is outside configured range {minimum:g}..{maximum:g}"
        )
    return raw_value, value


def _json_from_file(path: str) -> Any:
    """Load a full config from UTF-8 file, or stdin when path is ``-``."""

    try:
        if path == "-":
            return json.load(sys.stdin)
        with Path(path).open("r", encoding="utf-8") as handle:
            return json.load(handle)
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise ValidationError(f"cannot read configuration JSON: {error}") from error


def _config_updates(args: argparse.Namespace) -> list[tuple[tuple[str, ...], Any]]:
    """Map provided convenience flags to paths in the full JSON resource."""

    mapping = {
        "modbus_port": (("modbus", "port"), args.modbus_port),
        "unit_id": (("modbus", "unit_id"), args.unit_id),
        "register_address": (("modbus", "register_address"), args.register_address),
        "engineering_unit": (
            ("measurement", "engineering_unit"),
            args.engineering_unit,
        ),
        "custom_unit_label": (
            ("measurement", "custom_unit_label"),
            args.custom_unit_label,
        ),
        "minimum": (("measurement", "minimum"), args.minimum),
        "maximum": (("measurement", "maximum"), args.maximum),
        "encoding_type": (
            ("measurement", "encoding", "type"),
            args.encoding_type,
        ),
        "scale": (("measurement", "encoding", "scale"), args.scale),
        "offset": (("measurement", "encoding", "offset"), args.offset),
        "byte_order": (
            ("measurement", "encoding", "byte_order"),
            args.byte_order,
        ),
        "word_order": (
            ("measurement", "encoding", "word_order"),
            args.word_order,
        ),
        "mode": (("generator", "mode"), args.mode),
        "step": (("generator", "step"), args.step),
        "period_ms": (("generator", "period_ms"), args.period_ms),
    }
    return [item for item in mapping.values() if item[1] is not None]


def _set_nested(config: dict[str, Any], path: tuple[str, ...], value: Any) -> None:
    """Apply one convenience-flag update without silently creating bad objects."""

    cursor = config
    for key in path[:-1]:
        child = cursor.get(key)
        if not isinstance(child, dict):
            raise ValidationError(f"configuration is missing object {'.'.join(path[:-1])}")
        cursor = child
    cursor[path[-1]] = value


def command_discover(args: argparse.Namespace) -> list[dict[str, Any]]:
    """Concurrently probe a bounded IPv4 CIDR and return recognized boards sorted."""

    try:
        network = ipaddress.ip_network(args.cidr, strict=False)
    except ValueError as error:
        raise ValidationError(f"invalid CIDR: {error}") from error
    if network.version != 4:
        raise ValidationError("discover currently requires an IPv4 CIDR")
    if network.prefixlen < 31:
        host_count = network.num_addresses - 2
    else:
        host_count = network.num_addresses
    if host_count > args.max_hosts:
        raise ValidationError(
            f"CIDR contains {host_count} hosts; increase --max-hosts explicitly"
        )
    addresses = list(network.hosts())

    def probe(address: ipaddress.IPv4Address) -> dict[str, Any] | None:
        """Probe one address; unreachable/non-tester hosts are normal misses."""

        try:
            info = api_request(
                str(address), args.http_port, "/api/v1/info", args.timeout
            )
            info = validate_info(info)
            return {"host": str(address), "http_port": args.http_port, "info": info}
        except CliError:
            return None

    found: list[dict[str, Any]] = []
    # Completion order is nondeterministic, so sort accepted results afterward.
    with ThreadPoolExecutor(max_workers=min(args.workers, max(len(addresses), 1))) as pool:
        futures = {pool.submit(probe, address): address for address in addresses}
        for future in as_completed(futures):
            result = future.result()
            if result is not None:
                found.append(result)
    found.sort(key=lambda item: ipaddress.ip_address(item["host"]))
    return found


def command_info(args: argparse.Namespace) -> dict[str, Any]:
    """Fetch and validate board identity/capabilities."""

    return validate_info(
        api_request(args.host, args.http_port, "/api/v1/info", args.timeout)
    )


def _identity_response(result: Any) -> dict[str, str]:
    """Validate the exact identity resource shape returned by the board."""

    if not isinstance(result, dict) or set(result) != {"identity"}:
        raise ProtocolError("identity response must contain only the identity field")
    error = _identity_validation_error(result.get("identity"))
    if error is not None:
        raise ProtocolError(f"identity response {error}")
    return result


def command_get_identity(args: argparse.Namespace) -> dict[str, str]:
    """Fetch the persistent user-settable board label."""

    return _identity_response(
        api_request(args.host, args.http_port, "/api/v1/identity", args.timeout)
    )


def command_set_identity(args: argparse.Namespace) -> dict[str, str]:
    """Validate and replace the persistent user-settable board label."""

    identity = validate_identity(args.identity)
    return _identity_response(
        api_request(
            args.host,
            args.http_port,
            "/api/v1/identity",
            args.timeout,
            method="PUT",
            body={"identity": identity},
        )
    )


def get_config(args: argparse.Namespace) -> dict[str, Any]:
    """Fetch and locally validate the complete active configuration."""

    config = api_request(args.host, args.http_port, "/api/v1/config", args.timeout)
    return validate_config(config)


def command_configure(args: argparse.Namespace) -> dict[str, Any]:
    """Build a complete replacement from file/JSON/current+flags, then PUT it."""

    updates = _config_updates(args)
    if args.file is not None and args.config_json is not None:
        raise ValidationError("use only one of --file and --config-json")
    if args.file is not None:
        config = _json_from_file(args.file)
    elif args.config_json is not None:
        try:
            config = json.loads(args.config_json)
        except json.JSONDecodeError as error:
            raise ValidationError(f"--config-json is malformed: {error}") from error
    else:
        # Convenience flags patch a fresh board snapshot, never a stale local default.
        if not updates:
            raise ValidationError("configure requires a configuration source or an update option")
        config = get_config(args)
    if not isinstance(config, dict):
        raise ValidationError("configuration must be a JSON object")
    config = copy.deepcopy(config)
    for path, value in updates:
        _set_nested(config, path, value)
    measurement = config.get("measurement")
    encoding = measurement.get("encoding") if isinstance(measurement, dict) else None
    encoding_type = encoding.get("type") if isinstance(encoding, dict) else None
    # Keep derived register_count and irrelevant 16-bit word order consistent.
    if encoding_type in ("uint16", "int16", "float32"):
        modbus = config.get("modbus")
        if isinstance(modbus, dict):
            modbus["register_count"] = 2 if encoding_type == "float32" else 1
        if encoding_type != "float32" and args.word_order is None:
            encoding["word_order"] = "high_first"
    config = validate_config(config)
    result = api_request(
        args.host,
        args.http_port,
        "/api/v1/config",
        args.timeout,
        method="PUT",
        body=config,
    )
    return validate_config(result)


def command_get_value(args: argparse.Namespace) -> dict[str, Any]:
    """Fetch the current engineering value and verify the required numeric field."""

    result = api_request(args.host, args.http_port, "/api/v1/value", args.timeout)
    if not isinstance(result, dict) or not _is_number(result.get("value")):
        raise ProtocolError("value response must contain a numeric value")
    return result


def command_set_value(args: argparse.Namespace) -> dict[str, Any]:
    """Set a locally validated manual/constant engineering value."""

    config = get_config(args)
    if config["generator"]["mode"] == "ramp":
        raise ValidationError("set-value requires generator mode constant or manual")
    value = validate_value(args.value, config)
    result = api_request(
        args.host,
        args.http_port,
        "/api/v1/value",
        args.timeout,
        method="PUT",
        body={"value": value},
    )
    if not isinstance(result, dict) or not _is_number(result.get("value")):
        raise ProtocolError("value response must contain a numeric value")
    return result


def command_reset(args: argparse.Namespace) -> dict[str, Any]:
    """Request a scoped tester-state reset (not an MCU reboot)."""

    result = api_request(
        args.host,
        args.http_port,
        "/api/v1/reset",
        args.timeout,
        method="POST",
        body={"scope": args.scope},
    )
    if not isinstance(result, dict):
        raise ProtocolError("reset response must be a JSON object")
    return result


def command_status(args: argparse.Namespace) -> dict[str, Any]:
    """Fetch runtime network/listener/heap/config-revision status."""

    result = api_request(args.host, args.http_port, "/api/v1/status", args.timeout)
    if not isinstance(result, dict):
        raise ProtocolError("status response must be a JSON object")
    return result


def command_get_network(args: argparse.Namespace) -> dict[str, Any]:
    """Fetch the selected mode and currently active Ethernet IPv4 state."""

    result = api_request(args.host, args.http_port, "/api/v1/network", args.timeout)
    return validate_network_state(result)


def command_set_network(args: argparse.Namespace) -> dict[str, Any]:
    """Persist a strict DHCP/static replacement that causes a delayed restart."""

    static_values = (args.address, args.gateway, args.netmask, args.dns)
    if args.mode == "dhcp":
        if any(value is not None for value in static_values):
            raise ValidationError("DHCP mode does not accept static address options")
        update = {"mode": "dhcp"}
    else:
        if any(value is None for value in static_values):
            raise ValidationError(
                "static mode requires --address, --gateway, --netmask, and --dns"
            )
        update = {
            "mode": "static",
            "ipv4": {
                "address": args.address,
                "gateway": args.gateway,
                "netmask": args.netmask,
            },
            "dns": args.dns,
        }
    update = validate_network_update(update)
    result = api_request(
        args.host,
        args.http_port,
        "/api/v1/network",
        args.timeout,
        method="PUT",
        body=update,
    )
    if not isinstance(result, dict) or result.get("mode") != args.mode:
        raise ProtocolError("network update response has the wrong mode")
    restart = result.get("restart")
    if (
        not isinstance(restart, dict)
        or set(restart) != {"scheduled", "delay_ms", "reconnect"}
        or restart.get("scheduled") is not True
        or not isinstance(restart.get("delay_ms"), int)
        or isinstance(restart.get("delay_ms"), bool)
        or restart["delay_ms"] <= 0
        or not isinstance(restart.get("reconnect"), str)
        or not restart["reconnect"]
    ):
        raise ProtocolError("network update response has invalid restart instructions")
    expected = {"mode", "restart"} if args.mode == "dhcp" else {
        "mode", "ipv4", "dns", "restart"
    }
    if set(result) != expected:
        raise ProtocolError("network update response fields do not match its mode")
    if args.mode == "static":
        try:
            validate_network_update(
                {key: result[key] for key in ("mode", "ipv4", "dns")}
            )
        except ValidationError as error:
            raise ProtocolError(f"invalid network update response: {error}") from error
    return result


def _led_exchange(args: argparse.Namespace, on: bool | None) -> dict[str, Any]:
    """Read or write the fixed LED coil using the board's current port/unit."""

    config = get_config(args)
    modbus = config["modbus"]
    transaction_id = 1
    connection: socket.socket | None = None
    try:
        connection = socket.create_connection(
            (args.host, modbus["port"]), timeout=args.timeout
        )
        connection.settimeout(args.timeout)
        if on is None:
            connection.sendall(build_fc01_request(transaction_id, modbus["unit_id"]))
            state = receive_fc01_response(
                connection, transaction_id, modbus["unit_id"]
            )
            function_code = 1
        else:
            connection.sendall(
                build_fc05_request(transaction_id, modbus["unit_id"], on)
            )
            state = receive_fc05_response(
                connection, transaction_id, modbus["unit_id"], on
            )
            function_code = 5
    except CliError:
        raise
    except (ConnectionError, TimeoutError, socket.timeout, OSError) as error:
        raise NetworkError(f"Modbus LED operation failed: {error}") from error
    finally:
        if connection is not None:
            connection.close()
    return {
        "host": args.host,
        "modbus_port": modbus["port"],
        "transaction_id": transaction_id,
        "unit_id": modbus["unit_id"],
        "function_code": function_code,
        "coil_address": LED_COIL_ADDRESS,
        "led": state,
    }


def command_read_led(args: argparse.Namespace) -> dict[str, Any]:
    """Read onboard LED feedback through FC01."""

    return _led_exchange(args, None)


def command_write_led(args: argparse.Namespace) -> dict[str, Any]:
    """Set the onboard LED through FC05 and validate the mandatory echo."""

    return _led_exchange(args, args.state == "on")


def poll(args: argparse.Namespace) -> int:
    """Poll FC04 using the board's own contract and emit one record per read."""

    # Snapshot config once for this deterministic polling run.
    config = get_config(args)
    modbus = config["modbus"]
    connection: socket.socket | None = None
    transaction_id = 0
    reads = 0
    errors = 0
    session_reads = 0
    next_poll = time.monotonic()
    try:
        while args.count == 0 or reads < args.count:
            try:
                if connection is None:
                    # Connections are lazy so retries/reconnect tests share one path.
                    connection = socket.create_connection(
                        (args.host, modbus["port"]), timeout=args.timeout
                    )
                    connection.settimeout(args.timeout)
                    session_reads = 0
                delay = next_poll - time.monotonic()
                if delay > 0:
                    time.sleep(delay)
                # Transaction ID wraps exactly like the 16-bit MBAP field.
                transaction_id = (transaction_id + 1) & 0xFFFF
                connection.sendall(
                    build_fc04_request(
                        transaction_id,
                        modbus["unit_id"],
                        modbus["register_address"],
                        modbus["register_count"],
                    )
                )
                registers = receive_fc04_response(
                    connection,
                    transaction_id,
                    modbus["unit_id"],
                    modbus["register_count"],
                )
                raw_value, value = decode_registers(registers, config)
                reads += 1
                session_reads += 1
                result = {
                    "timestamp": timestamp(),
                    "host": args.host,
                    "modbus_port": modbus["port"],
                    "transaction_id": transaction_id,
                    "unit_id": modbus["unit_id"],
                    "function_code": 4,
                    "register_address": modbus["register_address"],
                    "register_count": modbus["register_count"],
                    "registers": registers,
                    "encoding": config["measurement"]["encoding"]["type"],
                    "raw_value": raw_value,
                    "value": value,
                    "engineering_unit": config["measurement"]["engineering_unit"],
                }
                emit_success(result, args.json, stream=True)
                next_poll += args.interval
                if next_poll < time.monotonic():
                    next_poll = time.monotonic() + args.interval
                # Deliberately close healthy sessions to test client reconnection.
                if (
                    args.reconnect_every > 0
                    and session_reads >= args.reconnect_every
                    and (args.count == 0 or reads < args.count)
                ):
                    connection.close()
                    connection = None
            except CliError:
                # Contract failures are deterministic and should not be retried as I/O.
                raise
            except (ConnectionError, TimeoutError, socket.timeout, OSError) as error:
                errors += 1
                if connection is not None:
                    connection.close()
                    connection = None
                if errors >= args.max_errors:
                    raise NetworkError(
                        f"Modbus poll failed after {errors} error(s): {error}"
                    ) from error
                time.sleep(args.retry_delay)
                next_poll = time.monotonic()
    finally:
        if connection is not None:
            connection.close()
    return EXIT_OK


def _add_common_options(parser: ArgumentParser, suppress_defaults: bool = False) -> None:
    """Add shared flags; subcommands suppress defaults so global values survive."""

    default: Any = argparse.SUPPRESS if suppress_defaults else False
    parser.add_argument(
        "--json", action="store_true", default=default, help="emit stable JSON"
    )
    parser.add_argument(
        "--http-port",
        type=int,
        default=argparse.SUPPRESS if suppress_defaults else 8080,
        help="management HTTP port (default: 8080)",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=argparse.SUPPRESS if suppress_defaults else 2.0,
        help="per-operation timeout in seconds (default: 2)",
    )


def build_parser() -> ArgumentParser:
    """Construct the complete noninteractive command grammar."""

    parser = ArgumentParser(description=__doc__)
    _add_common_options(parser)
    subparsers = parser.add_subparsers(dest="command", required=True)

    discover = subparsers.add_parser("discover", help="find tester boards in an IPv4 CIDR")
    _add_common_options(discover, True)
    discover.add_argument("cidr", help="IPv4 network, for example 192.168.30.0/24")
    discover.add_argument("--workers", type=int, default=32)
    discover.add_argument("--max-hosts", type=int, default=4096)

    for name, help_text in (
        ("info", "show board identity and API information"),
        ("get-identity", "show the persistent user-settable board label"),
        ("get-config", "show the complete persistent configuration"),
        ("get-value", "show the current engineering value"),
        ("get-network", "show Ethernet mode and current IPv4 state"),
        ("status", "show runtime status"),
        ("read-led", "read onboard LED coil zero with FC01"),
    ):
        command = subparsers.add_parser(name, help=help_text)
        _add_common_options(command, True)
        command.add_argument("host")

    set_identity = subparsers.add_parser(
        "set-identity", help="replace the persistent user-settable board label"
    )
    _add_common_options(set_identity, True)
    set_identity.add_argument("host")
    set_identity.add_argument("identity", help="empty or a valid label of at most 63 bytes")

    configure = subparsers.add_parser("configure", help="replace or update configuration")
    _add_common_options(configure, True)
    configure.add_argument("host")
    configure.add_argument("--file", metavar="PATH", help="full JSON config; '-' reads stdin")
    configure.add_argument("--config-json", help="full configuration as inline JSON")
    configure.add_argument("--modbus-port", type=int)
    configure.add_argument("--unit-id", type=int)
    configure.add_argument("--register-address", type=int)
    configure.add_argument("--engineering-unit")
    configure.add_argument("--custom-unit-label")
    configure.add_argument("--minimum", type=float)
    configure.add_argument("--maximum", type=float)
    configure.add_argument("--encoding-type", choices=("uint16", "int16", "float32"))
    configure.add_argument("--scale", type=float)
    configure.add_argument("--offset", type=float)
    configure.add_argument("--byte-order", choices=("big", "little"))
    configure.add_argument("--word-order", choices=("high_first", "low_first"))
    configure.add_argument(
        "--mode", choices=("ramp", "constant", "manual", "sinusoidal")
    )
    configure.add_argument("--step", type=float)
    configure.add_argument("--period-ms", type=int)

    set_value = subparsers.add_parser("set-value", help="set manual/constant value")
    _add_common_options(set_value, True)
    set_value.add_argument("host")
    set_value.add_argument("value", type=float)

    set_network = subparsers.add_parser(
        "set-network", help="select persistent DHCP or static IPv4 mode and restart"
    )
    _add_common_options(set_network, True)
    set_network.add_argument("host", help="currently reachable board address")
    set_network.add_argument("mode", choices=("dhcp", "static"))
    set_network.add_argument("--address")
    set_network.add_argument("--gateway")
    set_network.add_argument("--netmask")
    set_network.add_argument("--dns")

    write_led = subparsers.add_parser(
        "write-led", help="write onboard LED coil zero with FC05"
    )
    _add_common_options(write_led, True)
    write_led.add_argument("host")
    write_led.add_argument("state", choices=("on", "off"))

    reset = subparsers.add_parser("reset", help="reset config, value, or both")
    _add_common_options(reset, True)
    reset.add_argument("host")
    reset.add_argument("--scope", choices=("config", "value", "all"), default="all")

    poll_parser = subparsers.add_parser("poll", help="read and validate FC04 using board config")
    _add_common_options(poll_parser, True)
    poll_parser.add_argument("host")
    poll_parser.add_argument("--count", type=int, default=1, help="reads; 0 runs forever")
    poll_parser.add_argument("--interval", type=float, default=1.0)
    poll_parser.add_argument("--reconnect-every", type=int, default=0, metavar="READS")
    poll_parser.add_argument("--max-errors", type=int, default=1)
    poll_parser.add_argument("--retry-delay", type=float, default=0.5)
    return parser


def validate_args(args: argparse.Namespace) -> None:
    """Validate cross-option numeric constraints after argparse type conversion."""

    if not 1 <= args.http_port <= 65535:
        raise ValidationError("--http-port must be between 1 and 65535")
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        raise ValidationError("--timeout must be a positive finite number")
    if args.command == "discover":
        if args.workers < 1 or args.workers > 256:
            raise ValidationError("--workers must be between 1 and 256")
        if args.max_hosts < 1:
            raise ValidationError("--max-hosts must be positive")
    if args.command == "poll":
        if args.count < 0 or args.reconnect_every < 0 or args.max_errors < 1:
            raise ValidationError("poll counts must be nonnegative and --max-errors positive")
        if (
            not math.isfinite(args.interval)
            or not math.isfinite(args.retry_delay)
            or args.interval <= 0
            or args.retry_delay <= 0
        ):
            raise ValidationError("poll timing values must be positive and finite")


def emit_success(result: Any, json_output: bool, stream: bool = False) -> None:
    """Emit deterministic sorted JSON, compact for agents and indented for humans."""

    if json_output:
        print(json.dumps(result, allow_nan=False, sort_keys=True, separators=(",", ":")), flush=stream)
    else:
        print(json.dumps(result, allow_nan=False, indent=2, sort_keys=True), flush=stream)


def emit_error(error: CliError, json_output: bool) -> None:
    """Write stable machine-readable or concise human errors to stderr."""

    if json_output:
        detail: dict[str, Any] = {"code": error.code, "message": str(error)}
        if isinstance(error, ApiError):
            detail["http_status"] = error.status
            if error.response is not None:
                detail["response"] = error.response
        print(
            json.dumps({"error": detail}, allow_nan=False, sort_keys=True, separators=(",", ":")),
            file=sys.stderr,
        )
    else:
        print(f"error: {error}", file=sys.stderr)


def main(argv: Sequence[str] | None = None) -> int:
    """Parse, validate, dispatch, and convert predictable failures to exit codes."""

    raw_argv = list(argv) if argv is not None else sys.argv[1:]
    json_requested = "--json" in raw_argv
    try:
        args = build_parser().parse_args(raw_argv)
        validate_args(args)
        # poll streams internally; all other commands return one result object.
        handlers = {
            "discover": command_discover,
            "info": command_info,
            "get-identity": command_get_identity,
            "set-identity": command_set_identity,
            "get-config": get_config,
            "configure": command_configure,
            "get-value": command_get_value,
            "get-network": command_get_network,
            "set-network": command_set_network,
            "set-value": command_set_value,
            "read-led": command_read_led,
            "write-led": command_write_led,
            "reset": command_reset,
            "status": command_status,
        }
        if args.command == "poll":
            return poll(args)
        result = handlers[args.command](args)
        emit_success(result, args.json)
        return EXIT_OK
    except KeyboardInterrupt:
        error = CliError("interrupted", EXIT_INTERRUPT, "interrupted")
        emit_error(error, json_requested)
        return EXIT_INTERRUPT
    except CliError as error:
        emit_error(error, json_requested)
        return error.exit_code


if __name__ == "__main__":
    sys.exit(main())
