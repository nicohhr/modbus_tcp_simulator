# ESP32-S3 Modbus TCP simulator learning project

This repository is intentionally back at its smallest starting point. The
current firmware prints `Hello World` once per second. Ethernet and OTA are not
implemented yet; they are the next two manual learning exercises.

## Target board

- Waveshare ESP32-S3-ETH
- ESP32-S3R8 MCU with 8 MB PSRAM
- W25Q128 16 MB external flash
- Onboard W5500 10/100 Mbps Ethernet controller

The board identity and W5500 wiring are recorded in the Ethernet guide from the
official Waveshare documentation.

## Current firmware

```c
while (1) {
    printf("Hello World\n");
    vTaskDelay(pdMS_TO_TICKS(1000));
}
```

Build from the ESP-IDF project root inside the devcontainer:

```bash
cd /workspaces/modbus_tcp_simulator/app
idf.py build
```

## Learning sequence

1. [Connect the W5500 using Ethernet and DHCP](docs/01_ETHERNET_DHCP.md)
2. [Add application updates over Ethernet](docs/02_ETHERNET_OTA.md)

Complete the first guide before starting the second. OTA depends on a reliable
Ethernet connection.

## Environment

The authoritative checkout and ESP-IDF v6.0.2 toolchain are on the remote Arch
Linux host described in [AGENTS.md](AGENTS.md). Open the repository remotely and
run ESP-IDF commands inside its devcontainer.
