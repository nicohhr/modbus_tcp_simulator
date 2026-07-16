# Exercise 1: reason your way to W5500 Ethernet and DHCP

## The result you are building

Starting from the current small ESP-IDF application, make the board:

1. communicate with its W5500 over SPI;

2. report Ethernet link changes;

3. obtain an IPv4 configuration from DHCP;

4. print its address, netmask, and gateway.

Do not implement OTA yet. Ethernet should survive a cable disconnect and
reconnect before it becomes the transport for firmware updates.

This is a lab, not a finished implementation to transcribe. Each checkpoint
gives you a problem, the relevant API contracts, and a test. Write the code in
your own shape. If you get stuck, inspect the named header before looking at an
upstream example.

Useful ways to inspect an API inside the devcontainer are:

```bash
grep -R -n "spi_bus_initialize" /opt/esp/idf/components
grep -R -n "ETH_W5500_DEFAULT_CONFIG" managed_components
```

The declaration tells you the argument types. The implementation can answer
deeper questions, but try to predict its behavior first.

## Hardware facts you may rely on

This project targets the Waveshare ESP32-S3-ETH with ESP32-S3R8, 8 MB PSRAM,
16 MB W25Q128 flash, and onboard W5500. For the verified board revision:

| W5500 signal | ESP32-S3 GPIO | What it does |
|---|---:|---|
| MOSI | 11 | ESP32-S3 sends SPI data |
| MISO | 12 | ESP32-S3 receives SPI data |
| SCLK | 13 | ESP32-S3 supplies the SPI clock |
| CS | 14 | Selects the W5500 on the bus |
| INT | 10 | W5500 signals received data/events |
| RESET | 9 | ESP32-S3 resets the W5500 |

Check the PCB revision printed on the physical board before flashing. These
values come from the official Waveshare
[wiki](https://www.waveshare.com/wiki/ESP32-S3-ETH) and
[schematic](https://files.waveshare.com/wiki/ESP32-S3-ETH/ESP32-S3-ETH-Schematic.pdf),
not from a generic ESP32-S3/W5500 design.

## Keep the layers separate in your head

```text
your application
    -> ESP-NETIF + lwIP (IPv4 and DHCP)
        -> ESP Ethernet driver (MAC/PHY lifecycle)
            -> W5500 driver
                -> SPI2 and GPIOs
                    -> W5500 hardware and cable
```

Three observations prove three different things:

- driver initialization succeeds: the ESP32-S3 can probably communicate with
  the W5500;

- link becomes connected: the PHY negotiated with the switch/router;

- a GOT_IP event arrives: DHCP completed and the interface has an IPv4 setup.

Do not debug DHCP when the link has never come up.

### How value sources are labeled

Not all numbers have equal authority. The checkpoints distinguish:

- **Waveshare schematic**: a hardware fact for this board, such as GPIO14;

- **W5500 protocol/driver**: a chip requirement, such as the 16+8-bit SPI
  header;

- **ESP-IDF default**: a maintained upstream starting value that you normally
  leave unchanged;

- **project starting choice**: a reversible engineering choice, such as using
  a conservative 20 MHz clock while bringing up hardware.

This distinction matters. Changing a project choice may improve performance;
changing a schematic fact usually breaks communication.

## Working rule for every checkpoint

Before moving forward:

1. explain to yourself what new object or subsystem you are adding;

2. write only that part;

3. build it;

4. fix the first compiler error by reading its type and the relevant header;

5. commit or otherwise save a known-good point if you want easy rollback.

Run ESP-IDF commands inside the devcontainer:

```bash
cd /workspaces/modbus_tcp_simulator/app
source /opt/esp/idf/export.sh   # only if idf.py is not already available
idf.py --version
```

The version should be v6.0.2.

## Checkpoint 1: represent the board, without networking yet

- [ ] Checkpoint 1 complete

Open `app/main/app.c`. Create named constants for the six GPIOs in the hardware
table and for a starting SPI clock of 20 MHz.

Choose whether you prefer an `enum`, `#define`, or typed `static const` values.
Think about these tradeoffs:

- macros are textual substitution and have no C type;

- `static const int` values have a type and storage semantics;

- an `enum` is convenient for related integer constants.

Use signal names such as `W5500_MOSI_GPIO`, not unexplained names such as
`PIN_1`. The electrical meaning is more important than saving characters.

Do not add any Ethernet code or dependency yet.

Test:

```bash
idf.py build
```

Before continuing, be able to answer: why are CS and RESET not part of the
three main SPI bus signals?

## Checkpoint 2: initialize SPI2

- [ ] Checkpoint 2 complete

You now need the built-in SPI driver. Include the header that declares
`spi_bus_config_t` and `spi_bus_initialize()`:

```text
driver/spi_master.h
```

Because `app/main` is ESP-IDF's special `main` component, the current minimal
`CMakeLists.txt` can see built-in ESP-IDF components implicitly. There is no
external dependency to download at this checkpoint.

Your task is to create a `spi_bus_config_t` describing the bus, then initialize
`SPI2_HOST` with automatic DMA channel selection.

Fields you must decide:

| Field | Value | Where it comes from | Why |
|---|---:|---|---|
| `mosi_io_num` | `W5500_MOSI_GPIO` (11) | Waveshare schematic | This is the ESP32-S3-to-W5500 data line. |
| `miso_io_num` | `W5500_MISO_GPIO` (12) | Waveshare schematic | This is the W5500-to-ESP32-S3 data line. |
| `sclk_io_num` | `W5500_SCLK_GPIO` (13) | Waveshare schematic | The SPI controller drives the bus clock here. |
| `quadwp_io_num` | `-1` | SPI API convention | W5500 does not use the optional quad-SPI WP line. |
| `quadhd_io_num` | `-1` | SPI API convention | W5500 does not use the optional quad-SPI HD line. |

ESP-IDF represents an unused GPIO with `-1`. Use `SPI_DMA_CH_AUTO` for the DMA
argument. Capture the returned `esp_err_t`; do not discard it.

Relevant contract:

```c
esp_err_t spi_bus_initialize(spi_host_device_t host_id,
                             const spi_bus_config_t *bus_config,
                             spi_dma_chan_t dma_chan);
```

Supply the call arguments as follows:

| Parameter | Value you supply | Why |
|---|---|---|
| `host_id` | `SPI2_HOST` | Selects a general-purpose SPI controller, not the flash/PSRAM bus. |
| `bus_config` | address of your `spi_bus_config_t` | The API reads the configuration rather than receiving a copy. |
| `dma_chan` | `SPI_DMA_CH_AUTO` | Lets ESP-IDF allocate a compatible DMA channel. |

The return type is `esp_err_t`. `ESP_OK` means the peripheral and DMA resources
were initialized. `ESP_ERR_INVALID_STATE` commonly means that host was already
initialized; it is not success for this checkpoint because your code expects
to own SPI2. Other failures should also stop this initialization path.

This declaration is an API map, not the line you must paste. Write the
configuration variable, call the function with the table above, store its
return value, then decide how your function reports failure.

For this isolated checkpoint, log success after initialization. If you call
the function repeatedly without freeing the bus, expect an invalid-state
error; hardware resources have ownership.

Test:

```bash
idf.py build
```

Optional hardware observation: flash this version and confirm your success log.
That proves the ESP32-S3 SPI peripheral accepted the configuration, but it does
not yet prove the W5500 responds.

Before continuing, answer:

- Why use SPI2 rather than the SPI controller connected to flash?

- What work is DMA intended to remove from the CPU?

- Why is the CS pin absent from `spi_bus_config_t`?

## Checkpoint 3: add the W5500 driver when it first becomes necessary

- [ ] Checkpoint 3 complete

The next checkpoint needs W5500-specific MAC and PHY constructors. Those are
not built into ESP-IDF v6.0.2, so this is the moment to add the dependency:

```bash
idf.py add-dependency "espressif/w5500=2.0.0"
```

Inspect the generated `app/main/idf_component.yml`. Under `dependencies`, the
path `idf.version` should require `>=6.0.0`, and `espressif/w5500` should be
exactly `=2.0.0`. Identify those constraints in the file instead of replacing
the generated manifest wholesale.

The manifest answers a build-system question: *where does the implementation
behind a W5500 header come from?* Merely writing an `#include` cannot download
or link that implementation.

Resolve it now:

```bash
idf.py reconfigure
```

Observe rather than blindly accepting the command:

- `app/dependencies.lock` records the exact resolved graph;

- `app/managed_components` receives component sources;

- `espressif/wiznet_common` 1.x appears transitively because W5500 2.0.0 uses
  shared WIZnet code;

- `build/compile_commands.json` is regenerated for the compiler and LSP.

Do not add `wiznet_common` yourself and do not edit generated component files.

Now include the two headers that declare the W5500 constructors:

```text
esp_eth_mac_w5500.h
esp_eth_phy_w5500.h
```

Build before using anything from them. A clean build at this point proves that
dependency resolution and include paths work independently of your driver
logic.

## Checkpoint 4: describe one SPI device

- [ ] Checkpoint 4 complete

The bus from checkpoint 2 can contain several devices. Now describe the W5500
as one device using `spi_device_interface_config_t`.

Add `driver/gpio.h` now because this checkpoint also installs the GPIO ISR
service. `driver/spi_master.h` remains necessary for the SPI device type.

Fill the device configuration using this evidence:

| `spi_device_interface_config_t` field | Value | Where it comes from | Why |
|---|---:|---|---|
| `command_bits` | 16 | `wiznet_common/src/wiznet_spi.c` and W5500 frame format | WIZnet uses this phase for the 16-bit register address. |
| `address_bits` | 8 | same driver source and frame format | WIZnet uses this phase for its 8-bit control byte. The ESP-IDF field names are slightly misleading for this chip. |
| `mode` | 0 | W5500 component README/datasheet | Clock is idle low and data is sampled using SPI mode 0 timing. |
| `clock_speed_hz` | `20 * 1000 * 1000` using your constant | project starting choice | 20 MHz is deliberately conservative while learning; it is not the W5500 maximum. |
| `spics_io_num` | `W5500_CS_GPIO` (14) | Waveshare schematic | This device is selected by GPIO14. |
| `queue_size` | 16 | W5500 2.0.0 component README example | Allows multiple queued SPI transactions without inventing a new tuning value. |

CS belongs here rather than in the bus configuration because every device
sharing a bus needs its own selection signal. The WIZnet common driver will
also fill 16/8 automatically when both fields are zero, but setting them
explicitly makes the frame format visible in this learning implementation.

Do not call `spi_bus_add_device()` yourself. Read the declaration of
`ETH_W5500_DEFAULT_CONFIG` and notice that the W5500 driver will use both the
SPI host and your device configuration.

The configuration macro has this input contract:

```c
ETH_W5500_DEFAULT_CONFIG(spi_host, spi_device_config_pointer)
```

| Macro argument | Value | Why |
|---|---|---|
| `spi_host` | `SPI2_HOST` | It must identify the bus you initialized. |
| `spi_device_config_pointer` | address of your device configuration | The W5500 MAC constructor needs the device's clock, frame, and CS settings. Keep this variable alive at least through MAC construction. |

The macro produces an `eth_w5500_config_t` value; it is not a function and
does not return `esp_err_t`. Create a variable from that value. Then select
interrupt mode by setting its common WIZnet configuration field:

```c
w5500_config.base.int_gpio_num = W5500_INT_GPIO;
```

This one exact field assignment is shown because it is the important breaking
change in W5500 2.0.0. In older examples, `int_gpio_num` may appear directly in
`eth_w5500_config_t`; that code does not match 2.0.0.

Choose exactly one receive-notification method:

- this board has INT wired to GPIO10, so use interrupt mode;

- do not also set a positive polling period.

Before constructing the MAC, install the shared GPIO ISR service. Its contract
is:

```c
esp_err_t gpio_install_isr_service(int intr_alloc_flags);
```

Pass `0` for `intr_alloc_flags`: this project has no requirement for special
interrupt allocation flags, so ESP-IDF's defaults are appropriate. Accept
`ESP_OK`. Also accept `ESP_ERR_INVALID_STATE` because that specifically means
the shared service already exists and the W5500 can still attach its GPIO10
handler. Treat other results as failures.

Refactor the SPI initialization from checkpoint 2 into the driver helper you
are building; do not leave one call in `app_main()` and add a second call. A
given SPI host is initialized once, then devices are attached to it.

Build again. At this point the compiler should understand every configuration
type even though you have not installed an Ethernet driver.

## Checkpoint 5: construct MAC, PHY, and the Ethernet driver

- [ ] Checkpoint 5 complete

Add `esp_eth.h` for the common Ethernet configurations, driver handle, install
operation, and IO-control command. Add `esp_mac.h` when you reach the unique
MAC-address step. The two W5500-specific headers were added in checkpoint 3.

There are three different objects here:

- the W5500 MAC object moves Ethernet frames over SPI;

- the W5500 PHY object controls reset and reports link/speed/duplex;

- the ESP Ethernet driver owns and coordinates the MAC and PHY.

Start from `ETH_MAC_DEFAULT_CONFIG()`. In ESP-IDF v6.0.2 that macro already
chooses a 4096-byte RX task stack, priority 15, and a 100 ms software-reset
timeout. Do not reassign the stack to the same number merely because an example
does so. Keep the defaults until evidence such as a stack overflow gives you a
reason to tune them.

Start the PHY configuration from `ETH_PHY_DEFAULT_CONFIG()`, then override only
the board-specific reset pin:

| Configuration field | Value | Where it comes from | Why |
|---|---:|---|---|
| `reset_gpio_num` | `W5500_RESET_GPIO` (9) | Waveshare schematic | Lets the driver perform the W5500 hardware reset. |
| `phy_addr` | leave the macro default | ESP-IDF/W5500 component defaults | The SPI W5500 does not need you to invent an MDIO address. |
| reset/autonegotiation timeouts | leave defaults | `ETH_PHY_DEFAULT_CONFIG()` | Change timing only after observing a real timeout problem. |

### Constructor contracts

The MAC constructor is:

```c
esp_eth_mac_t *esp_eth_mac_new_w5500(
    const eth_w5500_config_t *w5500_config,
    const eth_mac_config_t *mac_config);
```

| Parameter | Value you supply | What it describes |
|---|---|---|
| `w5500_config` | address of the W5500 configuration from checkpoint 4 | SPI host/device and GPIO10 interrupt behavior |
| `mac_config` | address of your default MAC configuration | ESP-IDF receive-task/reset behavior |

It returns an `esp_eth_mac_t *`, not `esp_err_t`. A non-`NULL` pointer is the
created MAC object; `NULL` means construction failed.

The PHY constructor is:

```c
esp_eth_phy_t *esp_eth_phy_new_w5500(const eth_phy_config_t *config);
```

Pass the address of the PHY configuration whose reset GPIO you changed to 9.
Again, test the returned pointer against `NULL`.

Once both exist, pair them with:

```c
ETH_DEFAULT_CONFIG(mac_pointer, phy_pointer)
```

That macro produces an `esp_eth_config_t`. The arguments are the two pointers
returned by the constructors, not addresses of the pointer variables.

Install the pair using this contract:

```c
esp_err_t esp_eth_driver_install(const esp_eth_config_t *config,
                                 esp_eth_handle_t *out_handle);
```

| Parameter | Value you supply | Direction |
|---|---|---|
| `config` | address of the `esp_eth_config_t` produced above | input: driver reads the MAC/PHY pairing |
| `out_handle` | address of an `esp_eth_handle_t` variable initially set to `NULL` | output: driver writes the installed handle here |

`ESP_OK` means installation succeeded. `ESP_ERR_INVALID_ARG`,
`ESP_ERR_NO_MEM`, and `ESP_FAIL` mean it did not. This distinction between an
input pointer and an output pointer is why both arguments use `&` even though
they serve different purposes.

Use this contract for your own helper:

```c
static esp_err_t w5500_driver_init(esp_eth_handle_t *out_handle);
```

This is your function, not an ESP-IDF API. Its contract should be:

- input requirement: `out_handle` must not be `NULL`;

- first action: set `*out_handle` to `NULL`, so failure never leaves a stale
  handle in the caller;

- success: return `ESP_OK` and store the installed driver handle through
  `*out_handle`;

- failure: return the most useful `esp_err_t`, leave `*out_handle == NULL`, and
  release everything created by this attempt.

This forces you to think about two results: status and the created object. At
the call site, create one `esp_eth_handle_t` variable, initialize it to `NULL`,
and pass its address to your helper.

Plan the failure paths before writing them:

1. if MAC creation fails, SPI2 is the only resource created here to release;

2. if PHY creation fails, delete the MAC and release SPI2;

3. if driver installation fails, delete PHY, delete MAC, then release SPI2;

4. after successful installation, the driver owns the MAC and PHY.

Object constructors return pointers, while most ESP-IDF operations return an
`esp_err_t`. Therefore `ESP_ERROR_CHECK()` cannot directly validate a MAC or
PHY constructor. Test returned pointers against `NULL`.

For this project, explicitly derive a unique Ethernet MAC from the ESP32-S3:

```c
esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type);
```

Create a six-byte `uint8_t` array. Pass the array as `mac`—arrays decay to a
pointer here—and pass `ESP_MAC_ETH` as `type` so ESP-IDF derives its Ethernet
address rather than its Wi-Fi address.

Apply those six bytes to the installed driver:

```c
esp_err_t esp_eth_ioctl(esp_eth_handle_t handle,
                        esp_eth_io_cmd_t command,
                        void *data);
```

| Parameter | Value | Why |
|---|---|---|
| `handle` | installed Ethernet handle | identifies which driver to configure |
| `command` | `ETH_CMD_S_MAC_ADDR` | `S` means set; the matching `G` command reads it |
| `data` | your six-byte array | this command expects a pointer to exactly six MAC bytes |

The W5500 component notes that manual MAC configuration can be optional, but
doing it explicitly here teaches where the link-layer identity comes from and
avoids hardcoding an address. Do not invent or copy a fixed MAC: duplicates
break frame delivery on the same LAN.

Build. If it compiles, read your helper top to bottom and identify who owns each
resource after every successful line.

## Checkpoint 6: observe the physical Ethernet layer

- [ ] Checkpoint 6 complete

Do not add DHCP yet. First prove the hardware/link layer.

Add `esp_event.h` for the event-loop API and event types, `esp_log.h` for
structured logs, and `<stdint.h>` for the handler's `int32_t` parameter.

You now need ESP-IDF's default event loop and an Ethernet event handler. Include
the header declaring the event APIs, initialize the default loop once, and
register a handler for:

```text
event base: ETH_EVENT
event ID:   ESP_EVENT_ANY_ID
```

Event handlers have this required shape:

```c
void handler(void *handler_arg, esp_event_base_t base,
             int32_t event_id, void *event_data);
```

You choose the function name. The event library chooses when to call it and
supplies all four arguments. In this exercise:

| Handler argument | What it means here |
|---|---|
| `handler_arg` | your optional context; it will be `NULL` because none is needed |
| `base` | `ETH_EVENT`; useful if one callback handles multiple families |
| `event_id` | the particular start/connect/disconnect/stop event |
| `event_data` | event-specific payload owned by the event system |

Write a `switch` for these event IDs:

- `ETHERNET_EVENT_START`

- `ETHERNET_EVENT_CONNECTED`

- `ETHERNET_EVENT_DISCONNECTED`

- `ETHERNET_EVENT_STOP`

For Ethernet events, `event_data` points to an `esp_eth_handle_t`. In other
words, cast it to `esp_eth_handle_t *` and dereference once to obtain the
handle. Start with simple logs. You can later call `esp_eth_ioctl()` with
`ETH_CMD_G_MAC_ADDR` and a six-byte output buffer in the connected case.

Create the default loop with `esp_event_loop_create_default(void)`. It takes no
arguments and returns `ESP_OK` on success. `ESP_ERR_INVALID_STATE` means one
already exists; in this application, where you expect to create it exactly
once, that likely reveals duplicate initialization rather than something to
silently ignore.

Registration uses:

```c
esp_err_t esp_event_handler_register(esp_event_base_t event_base,
                                     int32_t event_id,
                                     esp_event_handler_t event_handler,
                                     void *event_handler_arg);
```

| Parameter | Value for the physical-link handler | Why |
|---|---|---|
| `event_base` | `ETH_EVENT` | listens to Ethernet-driver events only |
| `event_id` | `ESP_EVENT_ANY_ID` | one switch handles all Ethernet event IDs |
| `event_handler` | your handler function name | a function name decays to a function pointer; do not call it with `()` |
| `event_handler_arg` | `NULL` | your handler needs no additional application context |

Finally, `esp_eth_start(esp_eth_handle_t handle)` takes the installed handle
and returns `esp_err_t`. It starts the driver's asynchronous state machine; it
does not wait until a cable connects.

Order is important:

1. create the default event loop;

2. install your W5500 driver;

3. register the Ethernet handler;

4. call `esp_eth_start()`.

Registering before starting prevents you from missing an immediate event.

Build, flash, and monitor. Your success condition is not an IP address yet. It
is this behavior:

```text
driver started
cable connected -> link connected
cable removed   -> link disconnected
cable restored  -> link connected again
```

If driver initialization fails before the start event, inspect SPI, RESET, INT,
and the PCB revision. If the driver starts but link never connects, inspect the
cable, switch port, RJ45 LEDs, and reset/PHY logs.

Before continuing, explain why a physical link does not imply that the board
has an IPv4 address.

## Checkpoint 7: add ESP-NETIF and DHCP

- [ ] Checkpoint 7 complete

Only now add the IP layer. ESP-NETIF is built into ESP-IDF, so no Component
Manager download is required. Include `esp_netif.h` and initialize ESP-NETIF
once before creating an interface.

First call:

```c
esp_err_t esp_netif_init(void);
```

It has no arguments because it initializes the process-wide TCP/IP stack, not
one interface. Call it once, before creating the Ethernet netif, and require
`ESP_OK`.

Then build these objects. The contracts are shown separately so you still have
to write and connect the variables yourself.

### Create the network interface

`ESP_NETIF_DEFAULT_ETH()` produces an `esp_netif_config_t` value. The macro's
ESP-IDF v6.0.2 definition enables the DHCP-client flag, assigns
`IP_EVENT_ETH_GOT_IP`/`IP_EVENT_ETH_LOST_IP`, and selects the Ethernet lwIP
stack. This is where DHCP-client behavior originates; it is not magic performed
by the W5500.

Pass the address of that configuration to:

```c
esp_netif_t *esp_netif_new(const esp_netif_config_t *config);
```

The result is an opaque netif pointer. Test it against `NULL`; it is not an
`esp_err_t`.

### Create and attach the glue

```c
esp_eth_netif_glue_handle_t esp_eth_new_netif_glue(
    esp_eth_handle_t ethernet_handle);
```

Pass the installed Ethernet handle from checkpoint 5. A non-`NULL` result is
the glue object; `NULL` means allocation/setup failed.

Attach it with:

```c
esp_err_t esp_netif_attach(esp_netif_t *netif,
                           esp_netif_iodriver_handle driver_handle);
```

| Parameter | Value | Why |
|---|---|---|
| `netif` | pointer returned by `esp_netif_new()` | identifies the IP interface to configure |
| `driver_handle` | the glue handle | supplies the adapter whose post-attach callback connects Ethernet input/output paths |

The glue handle type is compatible with the generic IO-driver handle expected
by `esp_netif_attach()`. Require `ESP_OK`.

Think of the glue as the adapter between two abstractions: `esp_eth` knows
Ethernet frames and link state, while `esp_netif`/lwIP knows interfaces, DHCP,
and IP packets.

The default Ethernet netif configuration is already a DHCP client. Do not call
`esp_netif_dhcpc_start()` and do not assign a static address in this milestone.

Add a second event handler, this time registered for exactly:

```text
event base: IP_EVENT
event ID:   IP_EVENT_ETH_GOT_IP
```

Use the same `esp_event_handler_register()` contract from checkpoint 6, but
supply these values:

| Parameter | Value for the IP handler |
|---|---|
| `event_base` | `IP_EVENT` |
| `event_id` | `IP_EVENT_ETH_GOT_IP` |
| `event_handler` | the name of your new IP handler |
| `event_handler_arg` | `NULL` |

For this event, cast `event_data` to `ip_event_got_ip_t *`. Its `ip_info`
member is an `esp_netif_ip_info_t` containing three `esp_ip4_addr_t` values:

- `ip`

- `netmask`

- `gw`

`IPSTR` is the `printf`-style format text, while `IP2STR(&address)` expands one
address into the four integer arguments that format expects. Therefore a log
has the conceptual shape “label + `IPSTR`” followed by `IP2STR()` applied to
the address of one of those three members. Write one log for each member rather
than copying a completed handler.

Register both handlers and attach the netif before `esp_eth_start()`.

Checkpoint 6 already had a call to `esp_eth_start()` so you could test the link
without an IP stack. In the final version, **move** that call after the netif
attachment and both registrations; do not add a second start call.

Your final `app_main()` control flow should have these operations in this
order, expressed using the variables and error handling you wrote:

| Order | Operation | Object produced or effect |
|---:|---|---|
| 1 | optional NVS initialization | persistent storage ready; unrelated to DHCP |
| 2 | `esp_netif_init()` | process-wide TCP/IP stack ready |
| 3 | `esp_event_loop_create_default()` | asynchronous event dispatcher ready |
| 4 | your `w5500_driver_init(...)` | installed `esp_eth_handle_t` |
| 5 | `ESP_NETIF_DEFAULT_ETH()` + `esp_netif_new()` | DHCP-client Ethernet netif |
| 6 | `esp_eth_new_netif_glue()` | bridge for that driver handle |
| 7 | `esp_netif_attach()` | frame/link path connected to lwIP |
| 8 | register ETH handler | application can observe physical events |
| 9 | register GOT_IP handler | application can observe DHCP completion |
| 10 | `esp_eth_start()` | asynchronous Ethernet state machine begins |

This table is intentionally not C syntax. Translate each operation using its
earlier contract and keep the returned object for the next operation that
needs it.

There is no need for a polling loop in `app_main()`. The Ethernet RX task, the
event-loop task, and lwIP continue working after `app_main()` returns.

## Where NVS fits—and where it does not

Your current application is learning NVS initialization. You may keep that
code, but DHCP does not require the default NVS partition.

If you keep the erase-and-retry recovery, be clear about its policy:

```text
try nvs_flash_init
if NO_FREE_PAGES or NEW_VERSION_FOUND:
    erase the entire default NVS partition
    try initialization once more
check the final error
```

`ESP_ERROR_CHECK(err)` does not retry anything. It evaluates the supplied
error code; `ESP_OK` continues, and a non-OK result logs information and aborts.
The surrounding `if` statement is what implements the single recovery attempt.

“NVS partition was truncated” means the configured partition is now smaller
than the data layout previously stored there, commonly after changing a
partition table. The old contents cannot be used safely, so the example chooses
to erase them. That is acceptable while learning, but it is a destructive data
recovery policy, not a universal requirement.

## Final verification

Build first:

```bash
idf.py build
```

Then connect USB-C for flashing/logs and RJ45 to a DHCP-enabled LAN:

```bash
idf.py -p /dev/serial/by-id/<board-id> flash monitor
```

Require all of these observations:

- the driver starts without a W5500/SPI error;

- link-up and link-down follow cable state;

- DHCP produces an address, netmask, and gateway;

- disconnecting and reconnecting obtains a working IP again without rebooting.

A successful build proves API and linker consistency only. It cannot prove the
GPIO map, cable, switch, interrupts, or DHCP server.

### Diagnose from the last successful layer

| Last observation | Investigate next |
|---|---|
| no driver start | SPI pins, CS, RESET, ISR service, W5500 communication |
| driver starts, no link | cable, switch port, RJ45 LEDs, PHY/reset behavior |
| link connects, no IP | netif attachment, GOT_IP registration, DHCP server/VLAN |
| IP works once only | disconnect/reconnect event sequence and complete logs |

Do not introduce a static IP to conceal a DHCP failure; DHCP is the behavior
being tested in this milestone.

## Completion questions

You are ready for the OTA milestone when you can answer these without reading
your code:

- Which object owns the MOSI/MISO/SCLK configuration, and which owns CS?

- What is the difference between the W5500 MAC object and PHY object?

- Why does W5500 2.0.0 use `w5500_config.base.int_gpio_num`?

- What does the Ethernet-to-netif glue connect?

- Which event proves physical link, and which event proves DHCP completion?

- Who continues executing after `app_main()` returns?

- Which resources would you release if initialization failed halfway through?

And verify these on the board:

- [ ] PCB revision matches the documented pin map.

- [ ] W5500 dependency is pinned to 2.0.0.

- [ ] Application builds with ESP-IDF v6.0.2.

- [ ] Link-up/down follows cable changes.

- [ ] DHCP supplies address, netmask, and gateway.

- [ ] Cable reconnect works without rebooting.

- [ ] No static address is configured.

## References to consult when you need evidence

- [ESP-IDF v6.0.2 Ethernet example](https://github.com/espressif/esp-idf/blob/v6.0.2/examples/ethernet/basic/main/ethernet_example_main.c)

- [ESP-IDF v6.0.2 SPI master API](https://docs.espressif.com/projects/esp-idf/en/v6.0.2/esp32s3/api-reference/peripherals/spi_master.html)

- [`espressif/w5500` 2.0.0 component](https://components.espressif.com/components/espressif/w5500/versions/2.0.0/readme)

- [`espressif/w5500` 2.0.0 breaking changes](https://components.espressif.com/components/espressif/w5500/versions/2.0.0/changelog)

- [Waveshare ESP32-S3-ETH wiki](https://www.waveshare.com/wiki/ESP32-S3-ETH)
