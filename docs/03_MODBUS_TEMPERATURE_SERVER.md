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

The existing OTA endpoint remains push-only, plain unauthenticated HTTP for an
isolated learning network. It is not production-safe and must not be exposed to
an untrusted network.
