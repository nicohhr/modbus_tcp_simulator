# Remote repository instructions

This is not a local-desktop project. The authoritative checkout and ESP-IDF toolchain run on the remote Arch Linux machine.

## Connection and paths

- Connect to the host with Zed Remote Development or SSH: `ssh nico@100.69.241.17`
- Tailscale host: `100.69.241.17`
- Host checkout: `/home/nico/workspaces/mks/modbus_tcp_simulator`
- Zed/devcontainer workspace: `/workspaces/modbus_tcp_simulator`
- ESP-IDF project root inside the container: `/workspaces/modbus_tcp_simulator/app`
- Devcontainer user: `ubuntu`
- Pinned toolchain: ESP-IDF `v6.0.2`

Do not assume that a checkout on another computer is current. Inspect and edit the remote checkout above unless the user explicitly requests a different workflow.

## Normal workflow

1. Connect to `nico@100.69.241.17` with Zed.
2. Open `/home/nico/workspaces/mks/modbus_tcp_simulator`.
3. Reopen the folder in its devcontainer.
4. Run ESP-IDF commands from `/workspaces/modbus_tcp_simulator/app`.

Useful host-side verification:

```bash
ssh nico@100.69.241.17
cd /home/nico/workspaces/mks/modbus_tcp_simulator
docker ps
```

Useful container-side commands:

```bash
cd /workspaces/modbus_tcp_simulator/app
idf.py --version
idf.py build
idf.py menuconfig
```

## Hardware rules

- Target: Waveshare ESP32-S3-ETH with ESP32-S3R8, 8 MB PSRAM, 16 MB W25Q128 flash, and onboard W5500.
- Verified W5500 wiring: MOSI GPIO11, MISO GPIO12, SCLK GPIO13, CS GPIO14, INT GPIO10, RESET GPIO9.
- These values come from the official Waveshare ESP32-S3-ETH wiki and schematic. Check the PCB revision and never apply them to another board.
- DHCP is intentional for the first milestone. Static addressing belongs to a later milestone.
- The first OTA endpoint is unauthenticated HTTP for an isolated learning network only. Do not describe it as production-safe.

## Fleet firmware synchronization

- All project boards must run the same firmware build and version.
- If a firmware image is flashed or uploaded over OTA to one board, deploy that
  exact image to every other project board before treating the firmware update
  as complete.
- Discover the complete board fleet before deployment and verify the reported
  firmware version on every board afterward. If any board is unavailable or an
  update fails, report the fleet update as incomplete rather than silently
  leaving mixed firmware versions.
- Preserve each board's persistent runtime configuration, including its Unit ID,
  simulated variable profile, and other board-specific settings, while updating
  the shared firmware image.

## Scope and verification

The current source baseline is deliberately limited to printing `Hello World`
once per second. The next milestones, in order, are:

1. W5500 Ethernet link and DHCP, following `docs/01_ETHERNET_DHCP.md`.
2. Upload a new ESP-IDF application image over Ethernet and reboot into it,
   following `docs/02_ETHERNET_OTA.md`.

Build after source, Kconfig, partition, or dependency changes. Hardware completion requires the real GPIO map and a connected board; a successful build alone does not prove Ethernet or OTA behavior.

Preserve unrelated user changes. Do not remove tracked build artifacts or rewrite repository history without explicit approval.
