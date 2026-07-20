# Modbus TCP temperature uplink

## Test contract

After Ethernet DHCP is ready, the board acts as a Modbus TCP client and sends
one Write Single Holding Register request per second. The receiver echoes a
valid response before the next value is sent.

| Field | Test default | Wire representation |
|---|---:|---|
| Function | `0x06` | Write Single Register |
| Unit ID | `1` | MBAP unit identifier |
| Register | `0` | Zero-based wire address; often displayed as `40001` |
| Temperature | `0.0` through `120.0 °C` | Unsigned 16-bit tenths of a degree, `0..1200` |
| Byte order | Modbus network byte order | High byte before low byte |

The deterministic generator sends raw values `0, 1, ... 1200, 0` after valid
responses, covering the full range in 0.1 °C steps and wrapping cleanly.
Because the value occupies one 16-bit register, there is no multi-register word
order. A production SCADA mapping must still be agreed with its integrator;
these test defaults must not be assumed to be a production register contract.

## Destination configuration

Run `idf.py menuconfig` from `app`, then open **Modbus TCP temperature uplink**.
The destination IPv4 address, TCP port, unit ID, and register address are build
configuration values. The repository defaults to IANA documentation address
`192.0.2.1`, not a lab or production endpoint. Port `502` is the normal Modbus
TCP default; use an unprivileged port such as `1502` for local testing.

The client owns its socket in a dedicated FreeRTOS task. Ethernet event
callbacks only signal whether DHCP is ready. The task keeps a TCP session open,
validates the response transaction ID and echoed function/register/value, and
closes and reconnects after a timeout, invalid response, peer disconnect, or
Ethernet/IP loss. Socket work therefore does not block the Ethernet event loop
or the one-second serial `Hello World` loop.

## Minimal host-side mock receiver

Run the repository utility directly on the remote Arch Linux host, outside the
ESP-IDF devcontainer. It uses only the Python standard library:

```bash
cd /home/nico/workspaces/mks/modbus_tcp_simulator
python3 -u tests/mock_modbus_scada.py --bind 0.0.0.0 --port 1502
```

It parses the MBAP header and function `0x06` PDU, enforces unit 1, register 0,
and raw range `0..1200`, logs the scaled Celsius value, and echoes the request as
the valid Modbus response. To exercise firmware reconnect behavior, close every
test session after three requests:

```bash
python3 -u tests/mock_modbus_scada.py --port 1502 --disconnect-after 3
```

Configure the firmware with an address on the host that the board can actually
route to. Do not use a container-only `172.17.x.x` bridge address. A successful
exchange with this host-side mock proves the documented MBAP/PDU contract and
network delivery; it does not prove interoperability with an unspecified
production SCADA.

The existing OTA endpoint remains push-only, plain unauthenticated HTTP for an
isolated learning network. It is not production-safe and must not be exposed to
an untrusted network.
