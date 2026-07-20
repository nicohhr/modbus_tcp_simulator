# Documentation

- [Modbus tester API and CLI](MODBUS_TESTER_CLI.md)

## Hands-on exercises

Work through these in order:

1. [01 - Ethernet with DHCP](01_ETHERNET_DHCP.md)
2. [02 - OTA over Ethernet](02_ETHERNET_OTA.md)

Expanded alternatives with more C, ownership, callback, and API-contract
explanations:

1. [01 V2 - Ethernet with DHCP](01_ETHERNET_DHCP_V2.md)

2. [02 V2 - OTA over Ethernet](02_ETHERNET_OTA_V2.md)

The guides describe the design, APIs, implementation checkpoints, and tests.
They deliberately do not place a finished solution in the application.

## Development environment

- [DEVELOPMENT.md](DEVELOPMENT.md) - ESP-IDF build, flash, and monitor workflow.
- [ZED.md](ZED.md) - remote Zed and clangd setup.

## Hardware references

The `reference/` directory contains local reference copies for the ESP32-S3 and
RACOM RipEX2.

The target is the Waveshare ESP32-S3-ETH. Its current manufacturer resources
are:

- [Waveshare ESP32-S3-ETH wiki](https://www.waveshare.com/wiki/ESP32-S3-ETH)
- [Waveshare ESP32-S3-ETH schematic](https://files.waveshare.com/wiki/ESP32-S3-ETH/ESP32-S3-ETH-Schematic.pdf)
- [AliExpress listing supplied for this board](https://es.aliexpress.com/item/1005008001642764.html)
