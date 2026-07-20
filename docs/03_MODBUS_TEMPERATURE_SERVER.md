# Modbus TCP temperature server

## Test contract

After Ethernet DHCP is ready, the board listens as a Modbus TCP server. A PLC,
SCADA system, or the repository's Python polling client initiates each read.
The board does not connect to a configured SCADA destination.

| Field | Test default | Wire representation |
|---|---:|---|
| Function | `0x04` | Read Input Registers |
| Unit ID | `1` | MBAP unit identifier |
| Register | `0` | Zero-based wire address; often displayed as `30001` |
| Quantity | `1` | One 16-bit input register |
| Temperature | `0.0` through `120.0 °C` | Unsigned 16-bit tenths of a degree, `0..1200` |
| Byte order | Modbus network byte order | High byte before low byte |

An internal task updates the deterministic raw value once per second through
`0, 1, ... 1200, 0`, covering the full range in 0.1 °C steps and wrapping
cleanly. Because the value occupies one 16-bit register, there is no
multi-register word order. A production SCADA mapping must still be agreed with
its integrator; these configurable defaults are only the test contract.

## Server configuration and behavior

Run `idf.py menuconfig` from `app`, then open **Modbus TCP temperature server**.
The TCP listen port, unit ID, and input-register address are build configuration
values. Port `502` is the product default. Use an unprivileged port such as
`1502` for development testing by setting **Modbus TCP listen port** before
building the test image. The Python client also defaults to product port `502`;
the commands below pass `--port 1502` explicitly for the hardware test.

The server uses a dedicated FreeRTOS task and supports two persistent clients.
Each client has a bounded TCP-stream buffer so split and coalesced requests are
parsed correctly. Valid function `0x04` responses echo the request transaction
ID. Unsupported functions and invalid addresses or quantities receive Modbus
exception responses. Unsafe MBAP framing closes the affected connection.

Ethernet event callbacks only signal network state. Any link or DHCP transition
closes listener/client sockets, and the server binds a fresh listener after DHCP
is ready again. Socket work therefore does not block the Ethernet event loop or
the one-second serial `Hello World` loop.

## Host-side Python polling client

Run the standard-library utility directly on the remote Arch Linux host,
outside the ESP-IDF devcontainer. Supply the board's current DHCP address:

```bash
cd /home/nico/workspaces/mks/modbus_tcp_simulator
python3 -u tests/poll_modbus_temperature.py 192.168.30.77 --port 1502
```

It sends one function `0x04` request per second over a persistent session,
validates MBAP length, transaction ID, unit ID, function, byte count, and value
range, then logs the scaled Celsius value. A bounded reconnect test is:

```bash
python3 -u tests/poll_modbus_temperature.py 192.168.30.77 \
    --port 1502 --count 10 --reconnect-every 3 --max-errors 5
```

A successful exchange with this polling client proves the documented MBAP/PDU
contract and network delivery; it does not prove interoperability with an
unspecified production PLC or SCADA.

## Hardware verification record

On 2026-07-20 this implementation was built with ESP-IDF v6.0.2 using a
separate hardware-test configuration for port `1502`. Version `0.3.0` was
uploaded to the real board at DHCP address `192.168.30.77` with the existing
`scripts/push_ota.sh`; `/health` then reported `ota_1` and version `0.3.0`.

The Python client ran on the Arch Linux host, outside the devcontainer, from
host address `192.168.25.23`. It completed 12 valid one-second reads with zero
errors. Transaction IDs `1..12` and raw values `45..56` matched the firmware
logs. `--reconnect-every 3` created four successive TCP sessions, all accepted
by the board. Serial output continued to print `Hello World` once per second
during OTA, reboot, DHCP, polling, and reconnects.

A separate wire probe confirmed exception responses `0x01`, `0x02`, and `0x03`,
successful parsing of fragmented and coalesced requests, and connection closure
for a nonzero MBAP protocol ID. The reboot exercised fresh DHCP acquisition and
listener startup. A physical cable-loss cycle was not induced during this run;
the Ethernet disconnect/lost-IP paths are implemented to close all sockets and
rebind only after DHCP becomes ready again.

The existing OTA endpoint remains push-only, plain unauthenticated HTTP for an
isolated learning network. It is not production-safe and must not be exposed to
an untrusted network.
