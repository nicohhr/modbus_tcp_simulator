# Modbus tester management API and CLI

The ESP32 is a conventional Modbus TCP **server**. A PLC, SCADA client, Python
program, or this CLI selects a board and connects to it. The board has no
outbound SCADA destination setting.

HTTP management and OTA share TCP port 8080. Both are unauthenticated plaintext
for an isolated learning network only. This design is not production-safe and
must not be exposed to untrusted networks.

## Quick start

The CLI uses only the Python standard library. Run it from the repository root:

```bash
python3 scripts/modbus_tester_cli.py --json discover 192.168.30.0/24
python3 scripts/modbus_tester_cli.py --json info 192.168.30.77
python3 scripts/modbus_tester_cli.py --json get-config 192.168.30.77
python3 scripts/modbus_tester_cli.py --json get-value 192.168.30.77
python3 scripts/modbus_tester_cli.py --json status 192.168.30.77
python3 scripts/modbus_tester_cli.py --json poll 192.168.30.77 --count 5
```

Options may appear before or after the subcommand. `discover` probes the IPv4
CIDR concurrently, calls `GET /api/v1/info`, accepts only
`device_type=modbus-tcp-tester` and `api_version=v1`, and sorts results by IP.
This is the supported cross-subnet discovery path; mDNS is not assumed to cross
routed lab networks.

Every successful `--json` command emits compact JSON on stdout. Errors emit a
stable `{"error":{"code":"...","message":"..."}}` object on stderr. `poll`
emits one compact JSON object per accepted FC04 response (NDJSON), which is
safe for streaming agents to parse one line at a time.

Exit codes are stable:

| Code | Meaning |
|---:|---|
| 0 | Success |
| 2 | Command-line usage error |
| 3 | Network/connectivity failure |
| 4 | HTTP management API returned an error |
| 5 | Malformed or inconsistent HTTP/Modbus response |
| 6 | Local validation failure; no mutation was sent |
| 130 | Interrupted |

`--timeout` defaults to two seconds per network operation. Discovery defaults
to 32 workers and refuses more than 4096 candidate hosts unless `--max-hosts`
is explicitly raised. All commands are noninteractive.

## Configuration contract

`GET /api/v1/config` returns the complete persistent resource. `PUT` is a strict
full replacement; missing, unknown, or duplicate fields are rejected. The
committed default preserves the previously tested FC04 input-register profile:

```json
{
  "schema_version": 1,
  "modbus": {
    "port": 502,
    "unit_id": 1,
    "table": "input_registers",
    "function_code": 4,
    "register_address": 0,
    "register_count": 1
  },
  "measurement": {
    "engineering_unit": "degC",
    "custom_unit_label": "",
    "minimum": 0,
    "maximum": 120,
    "encoding": {
      "type": "uint16",
      "scale": 0.1,
      "offset": 0,
      "byte_order": "big",
      "word_order": "high_first"
    }
  },
  "generator": {
    "mode": "ramp",
    "step": 0.1,
    "period_ms": 1000
  }
}
```

Engineering values use `engineering = raw * scale + offset`. `uint16` and
`int16` occupy one register and require `word_order=high_first`. `float32`
occupies two adjacent registers. `byte_order` selects byte order within each
16-bit register; `word_order` selects high-first or low-first float words.
Integer ranges, steps, and values must align with the selected scale/offset and
fit the raw type. Float values must be finite and representable as IEEE-754
binary32. The configured address plus width cannot exceed 65535.

Supported engineering units are `degC`, `degF`, `percent`, `bar`, `psi`,
`volt`, `ampere`, and `custom`. A custom unit requires a non-empty ASCII label
of at most 31 bytes using letters, digits, spaces, `_ % . / -`; standard units
require an empty custom label. The Modbus port may be 1..65535 except 8080,
which is reserved for management/OTA. Unit IDs are 1..247. Generator periods
are 100..3600000 ms.

`ramp` advances by `step` and wraps to the minimum. `constant` and `manual`
hold the current value and accept `PUT /api/v1/value`; ramp mode rejects it.
Configuration and explicitly set/reset values are persisted in NVS. Ramp ticks
are runtime-only and do not write flash every period.

## Configuration workflows

The CLI can read the active full resource, patch selected fields locally,
validate the result, and send the complete replacement:

```bash
# Hardware-test port, manual uint16 tenths-degC profile
python3 scripts/modbus_tester_cli.py --json configure 192.168.30.77 \
  --modbus-port 1502 --mode manual
python3 scripts/modbus_tester_cli.py --json set-value 192.168.30.77 23.4
python3 scripts/modbus_tester_cli.py --json poll 192.168.30.77 \
  --count 4 --reconnect-every 1

# Signed one-register profile: -50.0..50.0, tenths
python3 scripts/modbus_tester_cli.py --json configure 192.168.30.77 \
  --encoding-type int16 --minimum -50 --maximum 50 --scale 0.1 \
  --offset 0 --step 0.1 --mode manual
python3 scripts/modbus_tester_cli.py --json set-value 192.168.30.77 -12.3

# Two-register IEEE-754 profile, low word first
python3 scripts/modbus_tester_cli.py --json configure 192.168.30.77 \
  --encoding-type float32 --minimum -100 --maximum 100 \
  --scale 1 --offset 0 --word-order low_first --mode manual
python3 scripts/modbus_tester_cli.py --json set-value 192.168.30.77 12.5
python3 scripts/modbus_tester_cli.py --json poll 192.168.30.77 --count 3
```

Use `--file config.json`, `--file -`, or `--config-json '{...}'` for a complete
resource. Do not combine `--file` and `--config-json`.

Changing any configuration signals the dedicated Modbus task. It closes the
listener and clients, snapshots the new configuration, and rebinds; clients
must reconnect. The HTTP handler does not own Modbus sockets, and ESP event
callbacks remain nonblocking. Use `poll --reconnect-every 1` to exercise forced
client reconnects.

Reset state explicitly:

```bash
python3 scripts/modbus_tester_cli.py --json reset 192.168.30.77 --scope value
python3 scripts/modbus_tester_cli.py --json reset 192.168.30.77 --scope config
python3 scripts/modbus_tester_cli.py --json reset 192.168.30.77 --scope all
```

`value` resets to the active minimum. `config` restores and persists committed
defaults, retaining the current value only if valid under those defaults. `all`
(the default) restores defaults and their minimum. These operations reset tester
state; they do not reboot the ESP32 or erase OTA slots.

## HTTP API

All responses are JSON except the existing OTA error responses. Management
errors use `{"error":{"code":"...","message":"..."}}`. Relevant statuses are
200, 400 (malformed JSON), 404 (unknown route), 413 (body too large), 422
(semantic validation), and 500 (persistence/internal failure).

```bash
curl --fail-with-body http://192.168.30.77:8080/api/v1/info
curl --fail-with-body http://192.168.30.77:8080/api/v1/config
curl --fail-with-body http://192.168.30.77:8080/api/v1/value
curl --fail-with-body http://192.168.30.77:8080/api/v1/status
curl --fail-with-body -X PUT -H 'Content-Type: application/json' \
  --data '{"value":23.4}' http://192.168.30.77:8080/api/v1/value
curl --fail-with-body -X POST -H 'Content-Type: application/json' \
  --data '{"scope":"all"}' http://192.168.30.77:8080/api/v1/reset
```

The authoritative contracts are:

- `docs/openapi/modbus-tester-v1.json` for every endpoint and response.
- `docs/schemas/tester-config-v1.json` for the complete configuration.

`GET /health` and push-only `POST /ota` remain on port 8080. Deploy only the
new application from inside the devcontainer after a successful build:

```bash
cd /workspaces/modbus_tcp_simulator/app
idf.py build
cd /workspaces/modbus_tcp_simulator
scripts/push_ota.sh 192.168.30.77
```

## Automated verification

Run the standard-library mock suite on the host. It covers CLI parsing, JSON
and exit behavior, discovery, every command's HTTP interaction, MBAP identity
and length checks, exceptions, all encoding/order combinations, and forced
reconnect polling:

```bash
python3 -m unittest -v tests/test_modbus_tester_cli.py
python3 -m py_compile scripts/modbus_tester_cli.py tests/*.py
```

After OTA, deliberately opt into the live suite. It snapshots and restores the
board config/value even when a test fails:

```bash
python3 tests/live_modbus_tester.py \
  --host 192.168.30.77 --cidr 192.168.30.0/24 --allow-write
```

The live suite covers `/health`, every v1 endpoint, malformed JSON, unknown
routes, invalid types/ranges/unit IDs/ports/register widths, atomic rejection,
scoped reset, status, listener rebind, real FC04 reads for uint16/int16/float32,
separate client reconnects, and concurrent discovery.

Use the two-phase workflow to prove NVS persistence across an actual reboot:

```bash
python3 tests/live_modbus_tester.py --host 192.168.30.77 --allow-write \
  --persistence-prepare /tmp/modbus-tester-persistence.json
# Reboot the board, using its reset button or an attached serial tool.
python3 tests/live_modbus_tester.py --host 192.168.30.77 --allow-write \
  --persistence-verify /tmp/modbus-tester-persistence.json
```

`--persistence-verify` checks config, explicit value, and FC04 after reboot and
then restores the saved state. With the current devcontainer hardware mapping,
serial output can be inspected on `/dev/ttyACM0`; confirm multiple consecutive
`Hello World` lines at approximately one-second intervals. Do not corrupt NVS,
OTA partitions, or deliberately interrupt power/network during routine tests.

## Guidance for another agent

1. Discover and verify `device_type`/`api_version`; never identify a board only
   because port 8080 is open.
2. Fetch config immediately before polling. Build FC04 with its exact port,
   unit ID, wire address, and register count.
3. Validate MBAP transaction ID, protocol ID 0, length, unit ID, function 0x04,
   byte count, width, encoding, and engineering range before accepting a value.
4. After config PUT, discard persistent Modbus connections and reconnect.
5. Save the original config/value before a test and restore them afterward.
6. Treat network/API/protocol/validation exit codes differently; do not retry a
   rejected configuration as though it were a timeout.

The CLI and mock tests prove the documented HTTP and Modbus protocol/network
behavior. They do not establish compatibility with an unspecified production
SCADA mapping. Hardware completion additionally requires the Waveshare
ESP32-S3-ETH board with the verified revision-specific W5500 GPIO map, an
attached serial monitor for the one-second `Hello World`, and the intended
isolated lab network. Link loss and corrupting NVS/OTA partitions are not safe
to induce as part of routine automated checks.
