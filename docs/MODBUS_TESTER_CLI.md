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
python3 scripts/modbus_tester_cli.py --json get-identity 192.168.30.77
python3 scripts/modbus_tester_cli.py --json set-identity 192.168.30.77 "rack-2 boiler"
python3 scripts/modbus_tester_cli.py --json get-config 192.168.30.77
python3 scripts/modbus_tester_cli.py --json get-value 192.168.30.77
python3 scripts/modbus_tester_cli.py --json get-network 192.168.30.77
python3 scripts/modbus_tester_cli.py --json status 192.168.30.77
python3 scripts/modbus_tester_cli.py --json poll 192.168.30.77 --count 5
python3 scripts/modbus_tester_cli.py --json read-led 192.168.30.81
python3 scripts/modbus_tester_cli.py --json write-led 192.168.30.81 on
```

Options may appear before or after the subcommand. `discover` probes the IPv4
CIDR concurrently, calls `GET /api/v1/info`, accepts only
`device_type=modbus-tcp-tester` and `api_version=v1`, and sorts results by IP.
Each current-firmware result includes both immutable MAC-derived `board_id` and
user-settable `identity`, so automation can find a named board after DHCP changes
its address. The CLI treats identity as empty when discovering older v1 firmware.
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

## Board identity contract

`GET /api/v1/identity` returns `{"identity":"..."}`. `PUT` strictly requires
that one field; missing, unknown, and duplicate fields are rejected. The value
may be empty (unassigned/clear) or 1..63 ASCII bytes using letters, digits,
spaces, `.`, `_`, and `-`. A non-empty value cannot begin or end with a space.

Identity is stored in its own NVS namespace, separately from immutable
MAC-derived `board_id` and the tester config/value blobs. Application OTA and
every `POST /api/v1/reset` scope preserve it. Set and clear it with:

```bash
python3 scripts/modbus_tester_cli.py --json set-identity 192.168.30.77 "rack-2 boiler"
python3 scripts/modbus_tester_cli.py --json set-identity 192.168.30.77 ""
```

`GET /api/v1/info` also includes `identity` and advertises
`capabilities.persistent_identity=true`.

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
are 100..3600000 ms. For `ramp`, `period_ms` is the step interval; for
`sinusoidal`, it is the complete minimum-to-minimum cycle duration.

`ramp` advances by `step` and wraps to the minimum. `constant` and `manual`
hold the current value and accept `PUT /api/v1/value`. `sinusoidal` starts at
the minimum, reaches the maximum at half-period, and returns to the minimum at
the full period; its retained `step` field is ignored. Automatic modes reject
`PUT /api/v1/value`. Configuration and explicitly set/reset values are
persisted in NVS. Automatic samples are runtime-only and do not write flash.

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

# Sinusoidal RPM profile with a 20-second complete cycle
python3 scripts/modbus_tester_cli.py --json configure 192.168.30.77 \
  --engineering-unit custom --custom-unit-label RPM \
  --minimum 1250 --maximum 1625 --scale 1 --step 10 \
  --mode sinusoidal --period-ms 20000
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
state; they do not change identity or network configuration, reboot the ESP32,
or erase OTA slots.

## Network configuration

`GET /api/v1/network`, strict DHCP/static PUT bodies, validation rules, delayed
restart behavior, and reconnect requirements are documented in
[`04_NETWORK_CONFIGURATION.md`](04_NETWORK_CONFIGURATION.md). CLI examples:

```bash
python3 scripts/modbus_tester_cli.py --json set-network 192.168.30.77 static \
  --address 192.168.30.80 --gateway 192.168.30.1 \
  --netmask 255.255.255.0 --dns 192.168.30.1
python3 scripts/modbus_tester_cli.py --json set-network 192.168.30.80 dhcp
```

The command prints restart delay and reconnect guidance before the board
restarts. Network updates use a separate NVS namespace and preserve tester
configuration, Unit ID, profile, identity, and current held value.

## Onboard LED coil

The Waveshare ESP32-S3-ETH onboard WS2812 is driven on GPIO21 by Espressif's
`led_strip` RMT backend. Firmware startup explicitly clears it. Writing on shows
modest white at `RGB(32,32,32)`; writing off clears all channels. LED state is
runtime-only and does not modify persistent identity, Unit ID, measurement
profile, network configuration, or held measurement value.

The fixed Modbus mapping is:

| Item | Mapping |
|---|---|
| Table/address | Coil, zero-based address `0` |
| Read feedback | FC01 Read Coils, start `0`, quantity exactly `1` |
| Write | FC05 Write Single Coil, address `0` |
| On value | `0xFF00` |
| Off value | `0x0000` |
| FC05 success | Exact echo of the request |

For FUXA, configure a writable coil at zero-based address `0`, using the board's
configured Modbus TCP port and Unit ID. Clients should confirm the live
persistent configuration instead of overwriting it.

Malformed FC01/FC05 PDU lengths and invalid FC01 quantities/FC05 values return
Illegal Data Value (`0x03`). An address other than zero returns Illegal Data
Address (`0x02`), and unsupported functions return Illegal Function (`0x01`).
Requests for a different Unit ID remain intentionally unanswered.

## HTTP API

All responses are JSON except the existing OTA error responses. Management
errors use `{"error":{"code":"...","message":"..."}}`. Relevant statuses are
200, 400 (malformed JSON), 404 (unknown route), 413 (body too large), 422
(semantic validation), and 500 (persistence/internal failure).

```bash
curl --fail-with-body http://192.168.30.77:8080/api/v1/info
curl --fail-with-body http://192.168.30.77:8080/api/v1/identity
curl --fail-with-body http://192.168.30.77:8080/api/v1/config
curl --fail-with-body http://192.168.30.77:8080/api/v1/value
curl --fail-with-body http://192.168.30.77:8080/api/v1/status
curl --fail-with-body http://192.168.30.77:8080/api/v1/network
curl --fail-with-body -X PUT -H 'Content-Type: application/json' \
  --data '{"identity":"rack-2 boiler"}' http://192.168.30.77:8080/api/v1/identity
curl --fail-with-body -X PUT -H 'Content-Type: application/json' \
  --data '{"value":23.4}' http://192.168.30.77:8080/api/v1/value
curl --fail-with-body -X POST -H 'Content-Type: application/json' \
  --data '{"scope":"all"}' http://192.168.30.77:8080/api/v1/reset
```

The authoritative contracts are:

- `docs/openapi/modbus-tester-v1.json` for every endpoint and response.
- `docs/04_NETWORK_CONFIGURATION.md` for restart/reconnect operations.
- `docs/schemas/tester-config-v1.json` for the complete configuration.
- `docs/schemas/tester-identity-v1.json` for the persistent user identity.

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
and exit behavior, discovery, every command's HTTP interaction, FC01/FC04/FC05
MBAP identity and length checks, exceptions, all encoding/order combinations,
and forced reconnect polling:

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

The live suite covers `/health`, every v1 endpoint, identity/reset separation,
malformed JSON, unknown routes, invalid types/ranges/unit IDs/ports/register
widths, atomic rejection, scoped reset, status, listener rebind, real FC04 reads
for uint16/int16/float32, FC01 feedback, FC05 echo and exception responses,
separate client reconnects, and concurrent discovery.

Use the two-phase workflow to prove NVS persistence across an actual reboot:

```bash
python3 tests/live_modbus_tester.py --host 192.168.30.77 --allow-write \
  --persistence-prepare /tmp/modbus-tester-persistence.json
# Reboot the board, using its reset button or an attached serial tool.
python3 tests/live_modbus_tester.py --host 192.168.30.77 --allow-write \
  --persistence-verify /tmp/modbus-tester-persistence.json
```

`--persistence-verify` checks config, identity, explicit value, and FC04 after reboot and
then restores the saved state. With the current devcontainer hardware mapping,
serial output can be inspected on `/dev/ttyACM0`; confirm multiple consecutive
`Hello World` lines at approximately one-second intervals. A successful network
PUT deliberately restarts and may change the reachable address. Do not corrupt NVS,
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
