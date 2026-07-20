#!/usr/bin/env python3
"""Compatibility wrapper for the configurable Modbus tester CLI poll command.

New automation should call ``scripts/modbus_tester_cli.py poll`` directly. This
wrapper retains the former host/count/timing options, but obtains the port,
unit, register width, encoding, and range from GET /api/v1/config. Deprecated
mapping flags are assertions against that live configuration, not overrides.
"""

from __future__ import annotations

import argparse
import importlib.util
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CLI_PATH = ROOT / "scripts" / "modbus_tester_cli.py"
SPEC = importlib.util.spec_from_file_location("modbus_tester_cli_compat", CLI_PATH)
assert SPEC is not None and SPEC.loader is not None
cli = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = cli
SPEC.loader.exec_module(cli)


def parse_args(argv=None):
    """Parse legacy options while exposing the configurable CLI's common controls."""

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", help="board DHCP address or hostname")
    parser.add_argument("--http-port", type=int, default=8080)
    parser.add_argument("--timeout", type=float, default=2.0)
    parser.add_argument("--interval", type=float, default=1.0)
    parser.add_argument("--retry-delay", type=float, default=1.0)
    parser.add_argument("--count", type=int, default=0)
    parser.add_argument("--reconnect-every", type=int, default=0, metavar="READS")
    parser.add_argument(
        "--max-errors",
        type=int,
        default=1,
        help="new CLI defaults to one error; use a larger finite retry budget if needed",
    )
    parser.add_argument("--json", action="store_true", help="emit one stable JSON object per read")
    parser.add_argument("--port", type=int, help="deprecated: assert configured Modbus port")
    parser.add_argument("--unit-id", type=int, help="deprecated: assert configured unit ID")
    parser.add_argument("--register", type=int, help="deprecated: assert configured register address")
    return parser.parse_args(argv)


def main(argv=None):
    """Assert deprecated mapping flags, then forward to the canonical poll command."""

    args = parse_args(argv)
    # Rebuild argv rather than duplicating polling/network/encoding implementation.
    forwarded = [
        "--http-port",
        str(args.http_port),
        "--timeout",
        str(args.timeout),
        "poll",
        args.host,
        "--count",
        str(args.count),
        "--interval",
        str(args.interval),
        "--retry-delay",
        str(args.retry_delay),
        "--reconnect-every",
        str(args.reconnect_every),
        "--max-errors",
        str(args.max_errors),
    ]
    if args.json:
        forwarded.insert(0, "--json")

    # Old callers may still pass mapping flags; treat them as safety assertions.
    assertions = {
        "port": args.port,
        "unit_id": args.unit_id,
        "register_address": args.register,
    }
    if any(value is not None for value in assertions.values()):
        try:
            config_args = argparse.Namespace(
                host=args.host, http_port=args.http_port, timeout=args.timeout
            )
            configured = cli.get_config(config_args)["modbus"]
            for name, expected in assertions.items():
                if expected is not None and configured[name] != expected:
                    raise cli.ValidationError(
                        f"legacy --{name.replace('_', '-')}={expected} does not match "
                        f"board configuration {configured[name]}"
                    )
        except cli.CliError as error:
            cli.emit_error(error, args.json)
            return error.exit_code

    return cli.main(forwarded)


if __name__ == "__main__":
    raise SystemExit(main())
