# ESP32-S3 Modbus TCP simulator handoff

Updated: 2026-07-13

## Current state

The application has been intentionally reset to a minimal learning baseline. It
prints `Hello World` once per second. There is no Ethernet, DHCP, ping, HTTP, OTA,
custom partition table, or external component dependency in the current
application.

## Authoritative environment

- SSH host: `nico@100.69.241.17`
- Host repository: `/home/nico/workspaces/mks/modbus_tcp_simulator`
- Devcontainer: `modbus_tcp_simulator-devcontainer`
- Container repository: `/workspaces/modbus_tcp_simulator`
- ESP-IDF application: `/workspaces/modbus_tcp_simulator/app`
- ESP-IDF version: `v6.0.2`

## Learning sequence

1. Implement W5500 Ethernet with DHCP by following
   `docs/01_ETHERNET_DHCP.md`.
2. After Ethernet works on hardware, implement application OTA over Ethernet by
   following `docs/02_ETHERNET_OTA.md`.

The guides describe checkpoints and APIs without placing the completed solution
in the application.

## Verified hardware contract

The target is the Waveshare ESP32-S3-ETH from AliExpress item
`1005008001642764`. Waveshare documents an ESP32-S3R8, 8 MB PSRAM, W25Q128
16 MB flash, and onboard W5500 with MOSI GPIO11, MISO GPIO12, SCLK GPIO13,
CS GPIO14, INT GPIO10, and RESET GPIO9.

Check the PCB silkscreen for its revision before hardware work. Never apply
these assignments to a different ESP32-S3/W5500 board.

## OTA boundary

Ethernet can eliminate the serial cable for subsequent application updates, but
the first OTA-capable firmware, bootloader, and partition table require one full
serial flash. Serial should remain available for recovery.

The first learning OTA endpoint may use unauthenticated HTTP only on an isolated
network. It is not production-safe.

## Repository caution

Preserve unrelated user changes. Older tracked build artifacts remain in the
repository and must not be removed without explicit approval.
