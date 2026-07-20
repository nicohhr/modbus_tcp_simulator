# ESP32-S3 Modbus TCP simulator learning project

The firmware prints `Hello World` once per second, uses persistent DHCP or
static IPv4 on W5500 Ethernet, accepts push-only application OTA on port 8080,
exposes persistent board identity and a configurable FC04 measurement, and maps
the onboard WS2812 LED to Modbus coil zero through FC01/FC05. A versioned HTTP
API and standard-library Python CLI manage each tester board.

## Target board

- Waveshare ESP32-S3-ETH
- ESP32-S3R8 MCU with 8 MB PSRAM
- W25Q128 16 MB external flash
- Onboard W5500 10/100 Mbps Ethernet controller
- One onboard WS2812 RGB LED on GPIO21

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
3. [Expose simulated temperature with Modbus TCP](docs/03_MODBUS_TEMPERATURE_SERVER.md)
4. [Configure and automate the Modbus tester](docs/MODBUS_TESTER_CLI.md)
5. [Manage persistent DHCP/static IPv4](docs/04_NETWORK_CONFIGURATION.md)

Complete the first guide before starting the second. OTA depends on a reliable
Ethernet connection.

## Environment

The authoritative checkout and ESP-IDF v6.0.2 toolchain are on the remote Arch
Linux host described in [AGENTS.md](AGENTS.md). Open the repository remotely and
run ESP-IDF commands inside its devcontainer.
