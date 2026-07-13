# Exercise 1: W5500 Ethernet with DHCP

## Goal

Replace the Hello World loop with a small application that:

1. initializes the ESP32-S3 networking support;
2. starts the W5500 over SPI;
3. waits for Ethernet link events;
4. obtains its IPv4 configuration from DHCP;
5. prints the assigned IP address, netmask, and gateway to the serial console.

Do not add OTA during this exercise. First make Ethernet reliable and
understand each layer.

## Verified board contract

The supplied product listing identifies the board as the Waveshare
ESP32-S3-ETH. The values below are confirmed by the current official
[Waveshare wiki](https://www.waveshare.com/wiki/ESP32-S3-ETH) and
[schematic](https://files.waveshare.com/wiki/ESP32-S3-ETH/ESP32-S3-ETH-Schematic.pdf):

| Item | Verified value |
|---|---|
| Manufacturer and model | Waveshare ESP32-S3-ETH |
| MCU | ESP32-S3R8, including 8 MB PSRAM |
| External flash | W25Q128, 16 MB |
| Ethernet controller | W5500 over SPI |
| W5500 MOSI | GPIO11 |
| W5500 MISO | GPIO12 |
| W5500 SCLK | GPIO13 |
| W5500 CS | GPIO14 |
| W5500 INT | GPIO10 |
| W5500 RESET | GPIO9 |

Check the physical PCB for a printed revision before the first hardware test.
If its silkscreen identifies a revision with a different schematic, stop and
reconcile it with Waveshare documentation. Do not reuse this table for another
ESP32-S3/W5500 board.

The optional Waveshare PoE module is not required for Ethernet testing. Powering
and flashing through USB-C while using the RJ45 data connection is sufficient.

## Concepts to understand first

The network path has distinct layers:

```text
ESP32-S3 application
        |
ESP-NETIF and lwIP (DHCP/IP)
        |
ESP Ethernet driver
        |
SPI bus
        |
W5500 and Ethernet cable
```

An Ethernet link does not mean the device has an IP address. Treat these as
separate checkpoints:

1. SPI and W5500 driver initialization succeeds.
2. The physical Ethernet link becomes active.
3. DHCP supplies an address.

## Components you will use

| Component | Responsibility |
|---|---|
| `esp_driver_spi` | SPI bus and W5500 device transport |
| `espressif/w5500` | W5500 MAC and PHY implementation |
| `esp_eth` | Ethernet driver lifecycle and link events |
| `esp_netif` | Connects Ethernet to lwIP and its DHCP client |
| `esp_event` | Delivers Ethernet and IP events |

Pin the W5500 component version in `main/idf_component.yml` when you reach the
dependency step.

## Implementation checkpoints

### 1. Prepare top-level initialization

In `app_main()`:

1. initialize NVS;
2. initialize ESP-NETIF;
3. create the default event loop;
4. call a function dedicated to W5500 initialization.

Check every returned `esp_err_t`. If NVS reports an incompatible or exhausted
partition, erase and initialize it again.

### 2. Configure the SPI bus

Create an SPI bus configuration with MOSI GPIO11, MISO GPIO12, and SCLK GPIO13.
Use SPI2 unless a later project requirement creates a conflict.

Then create the W5500 SPI device configuration with CS GPIO14. Start at a
conservative SPI clock such as 20 MHz; optimize only after the connection works
reliably.

### 3. Create and install the W5500 driver

Use the W5500 MAC and PHY constructors, then install the resulting Ethernet
driver. Configure INT as GPIO10 and RESET as GPIO9. This board has both signals
wired, so do not use polling mode or `-1` for either value.

Derive the Ethernet MAC address with ESP-IDF instead of hardcoding one.

### 4. Attach ESP-NETIF

Create the default Ethernet netif, create the Ethernet/netif glue object, and
attach them. The default Ethernet netif starts as a DHCP client; do not add a
static address in this exercise.

### 5. Register events before starting Ethernet

Register handlers for:

- `ETH_EVENT` with `ESP_EVENT_ANY_ID`;
- `IP_EVENT_ETH_GOT_IP`.

Log link start, link up, link down, and driver stop separately. In the got-IP
handler, print the address, netmask, and gateway from `ip_event_got_ip_t`.

### 6. Start the driver

Call `esp_eth_start()` only after the netif and event handlers are ready. The
application should then wait for asynchronous events; it should not busy-wait
for a cable or DHCP response.

## Build and hardware test

Run inside the devcontainer:

```bash
cd /workspaces/modbus_tcp_simulator/app
idf.py build
idf.py -p /dev/serial/by-id/<board-id> flash monitor
```

The initial hardware test still needs serial because Ethernet firmware is not
yet installed on the device.

Expected sequence:

```text
Ethernet driver started
Ethernet link up
DHCP lease acquired
IP      ...
Netmask ...
Gateway ...
```

## Completion checklist

- [x] The board model and manufacturer pin map are recorded.
- [ ] The PCB silkscreen revision has been checked.
- [x] Every W5500 signal comes from the Waveshare documentation.
- [ ] The application builds with ESP-IDF v6.0.2.
- [ ] Link-up and link-down events appear on serial.
- [ ] DHCP supplies an IP address, netmask, and gateway.
- [ ] Unplugging and reconnecting the cable works without rebooting.
- [ ] No static address is configured.

Do not begin OTA until all of these checks pass on the real board.
