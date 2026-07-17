# Exercise 1 V2: W5500 Ethernet and DHCP

## Intended learner level

This guide assumes you can already:

- read and write basic C functions;

- use structures and local variables;

- follow normal control flow and return codes;

- build an ESP-IDF application inside the devcontainer.

It introduces the embedded-C concepts needed for this exercise as they become
relevant: pointers, opaque handles, callbacks, object lifetime, resource
ownership, driver layers, and asynchronous events.

The guide supplies API signatures and configuration values, but not a complete
application to paste. The goal is to understand and assemble the implementation
yourself.

## Result

Starting from the small application, make the Waveshare ESP32-S3-ETH:

1. communicate with its onboard W5500 over SPI;

2. report Ethernet link-up and link-down events;

3. attach Ethernet to the ESP-IDF TCP/IP stack;

4. obtain an IPv4 address from DHCP;

5. log the address, netmask, and gateway.

Do not implement OTA yet. Exercise 2 depends on this Ethernet path working
reliably across a cable disconnect and reconnect.

## System map

```text
application
    -> ESP-NETIF and lwIP       IP interface and DHCP
        -> ESP Ethernet driver  coordinates MAC and PHY
            -> W5500 driver     chip-specific Ethernet behavior
                -> SPI2/GPIO    communication with hardware
                    -> W5500 and cable
```

Each layer has a different success signal:

| Observation | What it proves |
|---|---|
| Driver initialization succeeds | Software objects and peripheral resources were created |
| Ethernet connected event arrives | The physical cable link negotiated |
| GOT_IP event arrives | DHCP completed and supplied IPv4 configuration |

Debug from the lowest missing signal. A connected cable does not automatically
mean the board has an IP address.

## Board contract

This guide targets the verified Waveshare ESP32-S3-ETH revision with ESP32-S3R8,
8 MB PSRAM, 16 MB W25Q128 flash, and onboard W5500.

| W5500 signal | GPIO | Purpose | Source |
|---|---:|---|---|
| MOSI | 11 | ESP32-S3 sends SPI data | Waveshare schematic |
| MISO | 12 | ESP32-S3 receives SPI data | Waveshare schematic |
| SCLK | 13 | ESP32-S3 supplies the SPI clock | Waveshare schematic |
| CS | 14 | Selects the W5500 on the SPI bus | Waveshare schematic |
| INT | 10 | W5500 requests driver attention | Waveshare schematic |
| RESET | 9 | ESP32-S3 resets the W5500 | Waveshare schematic |

Verify the PCB revision before flashing. Do not reuse these values for another
ESP32-S3/W5500 board.

## API-reading conventions used in this guide

### Values and pointers

When a signature contains a pointer, first determine its direction:

| Form | Common meaning |
|---|---|
| `const config_t *config` | Input: the function reads configuration |
| `handle_t *out_handle` | Output: the function writes a result into caller storage |
| `object_t *` return value | Constructor returns an object pointer; `NULL` means failure |

For example:

```c
esp_eth_handle_t eth_handle = NULL;
```

`eth_handle` is the stored value. `&eth_handle` is the address where an API can
write that value.

### Error codes and constructor pointers

ESP-IDF commonly uses two failure patterns:

| API result | Success | Failure check |
|---|---|---|
| `esp_err_t` | `ESP_OK` | Compare the returned code |
| Object pointer | Non-`NULL` | Compare the pointer with `NULL` |

`ESP_ERROR_CHECK()` accepts an `esp_err_t`; it cannot validate a constructor
that returns an object pointer.

### Ownership

After every successful creation step, know:

- what resource now exists;

- which later object uses it;

- how to release it if the next step fails.

Cleanup normally runs in reverse creation order.

## Working method

For every checkpoint:

1. identify the new layer or object;

2. read its function signature;

3. choose each value from the board, protocol, or ESP-IDF defaults;

4. implement only that checkpoint;

5. build;

6. perform the strongest available test.

Run ESP-IDF commands inside the devcontainer:

```bash
cd /workspaces/modbus_tcp_simulator/app
idf.py --version
idf.py build
```

The pinned version is ESP-IDF v6.0.2.

## Checkpoint 1: represent the board

- [ ] Checkpoint 1 complete

Create named constants for the six GPIOs and a starting W5500 SPI clock of
20 MHz.

Use names that express electrical purpose, such as `W5500_INT_GPIO`, instead of
generic pin numbers.

The 20 MHz clock is a conservative project choice for initial bring-up. It is
not the W5500 maximum.

Build. No Ethernet dependency or hardware initialization is needed yet.

Before continuing, be able to explain why CS and RESET are not among the three
shared SPI bus signals.

## Checkpoint 2: initialize SPI2

- [ ] Checkpoint 2 complete

Include:

```c
#include "driver/spi_master.h"
```

Create a `spi_bus_config_t` describing the shared bus.

| Field | Value | Source | Reason |
|---|---:|---|---|
| `mosi_io_num` | GPIO11 constant | Board schematic | Controller-to-W5500 data |
| `miso_io_num` | GPIO12 constant | Board schematic | W5500-to-controller data |
| `sclk_io_num` | GPIO13 constant | Board schematic | Shared clock |
| `quadwp_io_num` | `-1` | ESP-IDF convention | Optional quad-SPI signal is unused |
| `quadhd_io_num` | `-1` | ESP-IDF convention | Optional quad-SPI signal is unused |

API contract:

```c
esp_err_t spi_bus_initialize(spi_host_device_t host_id,
                             const spi_bus_config_t *bus_config,
                             spi_dma_chan_t dma_chan);
```

| Argument | Value | Direction | Reason |
|---|---|---|---|
| `host_id` | `SPI2_HOST` | Input | General-purpose SPI controller; flash/PSRAM use their reserved controller |
| `bus_config` | Address of your bus config | Input pointer | Function reads the shared signal configuration |
| `dma_chan` | `SPI_DMA_CH_AUTO` | Input | ESP-IDF allocates a compatible DMA channel |

DMA transfers SPI data between memory and the peripheral without requiring the
CPU to service every byte.

Store and check the returned `esp_err_t`. On success, this initialization path
owns SPI2. A later failure may need:

```c
esp_err_t spi_bus_free(spi_host_device_t host_id);
```

Build. An optional success log proves the SPI controller accepted the
configuration, but not that the W5500 responds.

## Checkpoint 3: add the W5500 component

- [ ] Checkpoint 3 complete

Add the pinned component:

```bash
idf.py add-dependency "espressif/w5500=2.0.0"
idf.py reconfigure
```

Inspect `app/main/idf_component.yml` and confirm:

| Dependency | Constraint | Reason |
|---|---|---|
| ESP-IDF | `>=6.0.0` | Component compatibility |
| `espressif/w5500` | exactly `=2.0.0` | Keep the exercise aligned with one API version |

Include:

```c
#include "esp_eth_mac_w5500.h"
#include "esp_eth_phy_w5500.h"
```

Build before adding driver logic. This separates dependency problems from code
problems.

## Checkpoint 4: describe the W5500 SPI device

- [ ] Checkpoint 4 complete

The SPI bus can contain multiple devices. Create a
`spi_device_interface_config_t` describing this particular device.

| Field | Value | Source | Reason |
|---|---:|---|---|
| `command_bits` | 16 | W5500 frame format | Register-address phase |
| `address_bits` | 8 | W5500 frame format | Control phase |
| `mode` | 0 | W5500 datasheet/component | Required clock timing |
| `clock_speed_hz` | 20 MHz constant | Project choice | Conservative starting speed |
| `spics_io_num` | GPIO14 constant | Board schematic | W5500 chip select |
| `queue_size` | 16 | Component example | Maintained starting value |

CS belongs to the device configuration because each device sharing the bus
needs its own selection signal.

Create the W5500 configuration with:

```c
ETH_W5500_DEFAULT_CONFIG(spi_host, spi_device_config_pointer)
```

| Macro argument | Value | Reason |
|---|---|---|
| `spi_host` | `SPI2_HOST` | Must match the initialized bus |
| `spi_device_config_pointer` | Address of the device-config variable | Driver needs the clock, frame, queue, and CS settings |

This macro produces an `eth_w5500_config_t` value; it does not return an error
code.

### Enable GPIO interrupt notification

Set:

```c
w5500_config.base.int_gpio_num = W5500_INT_GPIO;
```

The INT signal means the W5500 has something to report. The driver then reads
the chip's status registers over SPI to identify the specific event.

Install ESP-IDF's shared GPIO interrupt service before constructing the MAC:

```c
esp_err_t gpio_install_isr_service(int intr_alloc_flags);
```

| Argument | Value | Reason |
|---|---:|---|
| `intr_alloc_flags` | `0` | No special interrupt allocation requirements in this exercise |

Accept `ESP_OK`. Also accept `ESP_ERR_INVALID_STATE`, which means the shared
service already exists. Treat other results as failure.

The service is process-wide; the W5500 driver later registers GPIO10 with it.

Build before continuing.

## Checkpoint 5: create and install the Ethernet driver

- [ ] Checkpoint 5 complete

### Understand the three objects

| Object | Responsibility |
|---|---|
| W5500 MAC | Moves Ethernet frames over SPI and holds the link-layer address |
| W5500 PHY | Controls reset and reports link, speed, and duplex |
| ESP Ethernet driver | Coordinates one MAC and one PHY and emits Ethernet events |

The W5500 chip contains MAC and PHY functionality, but ESP-IDF represents them
as separate interfaces so the generic driver can support different hardware.

### Create MAC and PHY configurations

Start from:

```c
ETH_MAC_DEFAULT_CONFIG()
ETH_PHY_DEFAULT_CONFIG()
```

Override only:

| Field | Value | Source | Reason |
|---|---:|---|---|
| `phy_config.reset_gpio_num` | GPIO9 constant | Board schematic | Allows hardware reset |
| `phy_config.phy_addr` | Leave default | Component default | SPI W5500 does not need a custom MDIO address |
| Other settings | Leave default | ESP-IDF defaults | Tune only after evidence |

### Construct MAC and PHY

```c
esp_eth_mac_t *esp_eth_mac_new_w5500(
    const eth_w5500_config_t *w5500_config,
    const eth_mac_config_t *mac_config);

esp_eth_phy_t *esp_eth_phy_new_w5500(
    const eth_phy_config_t *config);
```

| Argument | Value | Direction | Reason |
|---|---|---|---|
| `w5500_config` | Address of W5500 config | Input | SPI device and interrupt choices |
| `mac_config` | Address of default MAC config | Input | Generic MAC behavior |
| PHY `config` | Address of PHY config | Input | Reset and link behavior |

Check each returned pointer immediately. If MAC creation fails, free SPI2. If
PHY creation fails, delete the already-created MAC and then free SPI2.

ESP-IDF driver objects contain function pointers. For a valid MAC pointer,
cleanup uses the object's delete operation:

```c
mac->del(mac);
```

Never use `->` on a `NULL` pointer.

### Install the pair

Pair the two pointers with:

```c
ETH_DEFAULT_CONFIG(mac_pointer, phy_pointer)
```

Then install:

```c
esp_err_t esp_eth_driver_install(const esp_eth_config_t *config,
                                 esp_eth_handle_t *out_handle);
```

| Argument | Value | Direction | Reason |
|---|---|---|---|
| `config` | Address of paired driver config | Input | Driver reads MAC/PHY pairing |
| `out_handle` | Address of caller's handle variable | Output | Driver stores the installed handle there |

Use a project helper with this contract:

```c
static esp_err_t w5500_driver_init(esp_eth_handle_t *out_handle);
```

The helper should:

- reject a `NULL` output pointer;

- set `*out_handle = NULL` before acquiring resources;

- return `ESP_OK` with a valid handle on success;

- return an error with the output still `NULL` after cleaning up on failure.

### Cleanup ladder

| Failure point | Cleanup |
|---|---|
| SPI initialization | Return the SPI error |
| ISR service after SPI | Free SPI2 |
| MAC construction | Free SPI2 |
| PHY construction | Delete MAC, free SPI2 |
| Driver installation | Delete PHY, delete MAC, free SPI2 |

This is the central success invariant:

```text
ESP_OK -> caller owns one installed Ethernet handle
error  -> caller handle is NULL and this attempt left no owned driver resource
```

### Assign a unique Ethernet MAC address

Include:

```c
#include "esp_mac.h"
```

Create a six-byte `uint8_t` array, then derive the ESP32-S3 Ethernet address:

```c
esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type);
```

| Argument | Value | Direction | Reason |
|---|---|---|---|
| `mac` | Six-byte array | Output buffer | Receives the derived address |
| `type` | `ESP_MAC_ETH` | Input | Request the Ethernet address |

Apply it to the installed driver:

```c
esp_err_t esp_eth_ioctl(esp_eth_handle_t handle,
                        esp_eth_io_cmd_t command,
                        void *data);
```

| Argument | Value | Direction | Reason |
|---|---|---|---|
| `handle` | Installed Ethernet handle | Input | Selects the driver instance |
| `command` | `ETH_CMD_S_MAC_ADDR` | Input | Set MAC address |
| `data` | Six-byte array | Input buffer | Address copied into the driver |

If a post-install step fails, uninstall the driver before deleting MAC and PHY,
clear the output handle, and free SPI2.

Build. A successful build still does not prove the physical link.

## Checkpoint 6: observe Ethernet events

- [ ] Checkpoint 6 complete

Include:

```c
#include "esp_event.h"
```

Create the default event loop:

```c
esp_err_t esp_event_loop_create_default(void);
```

Call it once and require `ESP_OK`.

### Event callback contract

```c
void eth_event_handler(void *handler_arg,
                       esp_event_base_t event_base,
                       int32_t event_id,
                       void *event_data);
```

| Parameter | Supplied by | Meaning |
|---|---|---|
| `handler_arg` | Registration call | Optional application context |
| `event_base` | Event loop | Family of events, here `ETH_EVENT` |
| `event_id` | Event loop | Specific lifecycle event |
| `event_data` | Event loop | Event-specific data valid during the callback |

Your function must match this signature because the event loop calls it. Write
a `switch` for:

- `ETHERNET_EVENT_START`;

- `ETHERNET_EVENT_CONNECTED`;

- `ETHERNET_EVENT_DISCONNECTED`;

- `ETHERNET_EVENT_STOP`.

Start with clear logs for each event.

Register the callback:

```c
esp_err_t esp_event_handler_register(esp_event_base_t event_base,
                                     int32_t event_id,
                                     esp_event_handler_t event_handler,
                                     void *event_handler_arg);
```

| Argument | Value | Reason |
|---|---|---|
| `event_base` | `ETH_EVENT` | Listen to Ethernet events |
| `event_id` | `ESP_EVENT_ANY_ID` | One callback handles all Ethernet IDs |
| `event_handler` | Callback function name | Function pointer; do not add `()` |
| `event_handler_arg` | `NULL` | No custom context needed initially |

Start the driver only after registration:

```c
esp_err_t esp_eth_start(esp_eth_handle_t handle);
```

The function starts asynchronous driver activity. It does not wait for a cable.

Hardware test:

```text
start -> plug cable -> connected
unplug -> disconnected
plug again -> connected
```

Do not continue to DHCP until this behavior works.

## Checkpoint 7: attach ESP-NETIF and DHCP

- [ ] Checkpoint 7 complete

ESP-NETIF connects the Ethernet driver to lwIP, which provides IPv4 and the
DHCP client.

### Initialize ESP-NETIF

```c
esp_err_t esp_netif_init(void);
```

This initializes the process-wide TCP/IP subsystem. Call it once before
creating an interface.

### Create the Ethernet interface

`ESP_NETIF_DEFAULT_ETH()` produces an `esp_netif_config_t` configured as an
Ethernet DHCP client.

```c
esp_netif_t *esp_netif_new(const esp_netif_config_t *config);
```

| Argument | Value | Direction | Failure check |
|---|---|---|---|
| `config` | Address of default Ethernet netif config | Input | Returned pointer is `NULL` on failure |

### Create and attach the glue

```c
esp_eth_netif_glue_handle_t esp_eth_new_netif_glue(
    esp_eth_handle_t ethernet_handle);
```

Pass the installed Ethernet handle and check the returned glue handle against
`NULL`.

Attach both sides:

```c
esp_err_t esp_netif_attach(esp_netif_t *netif,
                           esp_netif_iodriver_handle driver_handle);
```

| Argument | Value | Reason |
|---|---|---|
| `netif` | Ethernet netif pointer | IP-side interface |
| `driver_handle` | Ethernet glue handle | Adapter to the frame/link driver |

### Observe DHCP completion

Create a second event callback using the standard event-handler signature.
Register it for:

| Registration field | Value |
|---|---|
| Event base | `IP_EVENT` |
| Event ID | `IP_EVENT_ETH_GOT_IP` |
| Handler argument | `NULL` |

Inside the callback, cast `event_data` to `ip_event_got_ip_t *`. Its `ip_info`
member contains:

| Field | Meaning |
|---|---|
| `ip` | Address leased to the board |
| `netmask` | Local subnet mask |
| `gw` | Default gateway |

Use `IPSTR` with `IP2STR(&address)` to log each value.

Do not manually start DHCP or assign a static address. The default Ethernet
netif already enables the DHCP client.

### Final order

| Order | Operation | Result |
|---:|---|---|
| 1 | Optional NVS initialization | Persistent subsystem ready |
| 2 | `esp_netif_init()` | TCP/IP stack ready |
| 3 | Create default event loop | Event dispatcher ready |
| 4 | Initialize W5500 driver | Ethernet handle |
| 5 | Create netif | DHCP-enabled IP interface |
| 6 | Create and attach glue | Ethernet connected to lwIP |
| 7 | Register Ethernet callback | Link events observable |
| 8 | Register GOT_IP callback | DHCP result observable |
| 9 | Start Ethernet | Asynchronous networking begins |

Register and attach everything before starting so early events are not missed.

`app_main()` does not need a polling loop. ESP-IDF tasks continue running after
it returns.

## Code organization

Keeping the first implementation in `app.c` is acceptable while learning.
After both Ethernet and OTA work, a useful refactor is:

```text
app.c                 application composition
ethernet_w5500.c/.h   SPI, MAC, PHY, and driver lifecycle
network_events.c/.h   Ethernet and IP callbacks
ota_server.c/.h       HTTP and OTA behavior
```

Refactor around responsibilities, not merely file length.

## Verification

Build:

```bash
idf.py build
```

Then flash and monitor with USB-C while RJ45 is connected to a DHCP-enabled
network.

Require:

- [ ] SPI/W5500 driver initialization succeeds.

- [ ] Link events follow cable state.

- [ ] DHCP logs IP address, netmask, and gateway.

- [ ] Cable reconnect obtains a working network configuration without reboot.

### Diagnose by layer

| Last successful observation | Investigate next |
|---|---|
| SPI initialization only | CS, RESET, INT, device config, component version |
| Driver starts, no link | Cable, switch port, PHY/reset behavior |
| Link connects, no IP | Netif, glue, event registration, DHCP server/VLAN |
| GOT_IP arrives, traffic fails | Address/gateway, routing, LAN policy |

A build proves API and linker consistency. Only the board proves wiring,
interrupts, link negotiation, and DHCP.

## Completion questions

- What responsibility belongs to SPI, MAC, PHY, Ethernet driver, and ESP-NETIF?

- Why are constructor pointers checked differently from `esp_err_t` results?

- Why is driver cleanup performed in reverse creation order?

- Why does CS belong to a device rather than the shared SPI bus?

- What does GPIO10 notify, and how does the driver discover the actual cause?

- Which event proves physical link, and which proves DHCP?

- Why must callbacks and netif attachment be ready before starting Ethernet?

## Evidence sources

- Waveshare ESP32-S3-ETH wiki and schematic for board wiring.

- ESP-IDF v6.0.2 headers for API signatures and return contracts.

- `espressif/w5500` 2.0.0 for W5500-specific constructors and SPI behavior.

- ESP-IDF Ethernet examples for lifecycle and cleanup patterns.

When an example conflicts with the pinned headers, use the ESP-IDF v6.0.2
headers and W5500 2.0.0 component as the authority for this project.
