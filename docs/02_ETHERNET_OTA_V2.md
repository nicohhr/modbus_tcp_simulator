# Exercise 2 V2: application OTA over Ethernet

## Intended learner level

This guide assumes Exercise 1 is complete and that you can follow ESP-IDF
functions, structures, return codes, and callbacks with documentation nearby.

It introduces the additional concepts needed for OTA: flash partitions, HTTP
request handlers, opaque operation handles, streamed I/O, validation, boot
selection, and cleanup after partial failure.

API signatures and argument tables are provided as contracts. You will still
write the handler and initialization code yourself.

## Safety boundary

This exercise deliberately begins with unauthenticated plain HTTP on an
isolated learning network.

It is not production-safe. Do not expose this endpoint to an untrusted LAN or
the public internet.

The endpoint updates the ESP-IDF application image only. It does not remotely
replace the bootloader or partition table.

## Result

Extend the working DHCP firmware so the board can:

1. expose `GET /health` with the running application version;

2. accept a raw application binary at `POST /ota`;

3. stream the request body into the inactive OTA partition;

4. validate the complete image;

5. select it for the next boot;

6. respond to the client and restart;

7. prove the new version booted.

## OTA system map

```text
curl sends application binary
    -> Ethernet + TCP/IP
        -> ESP HTTP server
            -> your POST /ota handler
                -> ESP-IDF OTA API
                    -> inactive flash partition
                        -> otadata selects next boot
                            -> bootloader starts new image
```

The running application performs the download, but the bootloader chooses the
application after restart.

## Storage model

| Storage | Contents | Access method |
|---|---|---|
| RAM | Local variables, buffers, runtime objects | Normal C and ESP-IDF allocation APIs |
| NVS | Small persistent key/value data | NVS API |
| OTA app partition | Complete executable application image | OTA API |
| `otadata` partition | Boot-slot selection metadata | OTA API and bootloader |

An application image is not an NVS value. It is written to a dedicated app
partition and validated as an ESP-IDF image.

## OTA state model

```text
running ota_0
    -> write candidate to ota_1
    -> validate ota_1
    -> select ota_1 in otadata
    -> restart
    -> bootloader starts ota_1
```

The next update reverses the roles. Never write over the currently running
partition.

## Handle and pointer conventions

Several types in this exercise represent different kinds of lifetime:

| Type | Meaning | Ownership |
|---|---|---|
| `httpd_handle_t` | Running HTTP server instance | Application stops it with `httpd_stop()` |
| `httpd_req_t *` | Current request supplied to a URI callback | HTTP server owns it |
| `const esp_partition_t *` | Read-only description of a flash partition | ESP-IDF owns it |
| `esp_ota_handle_t` | One active OTA write operation | End with `esp_ota_end()` or `esp_ota_abort()` |

An OTA handle follows a strict lifetime:

```text
esp_ota_begin succeeds
    -> handle is active
        -> success: esp_ota_end
        -> failure: esp_ota_abort
    -> handle is no longer valid
```

Do not release resources after every API call. Release each resource when its
lifetime ends.

## Prerequisites

- [ ] Ethernet link and DHCP work on the real board.

- [ ] Cable reconnect works without rebooting.

- [ ] The W25Q128 16 MB flash is confirmed.

- [ ] The device IP address is visible in logs or reserved by DHCP.

- [ ] USB serial remains available for initial provisioning and recovery.

- [ ] The test network is isolated and trusted.

## Checkpoint 1: create an OTA partition table

- [ ] Checkpoint 1 complete

### Why two application slots are required

The CPU executes code from the running application partition. Overwriting that
partition would destroy the program performing the update. OTA therefore writes
the new image to another slot.

The partition table needs at least:

| Partition | Type/subtype | Purpose |
|---|---|---|
| `nvs` | data/nvs | Existing persistent application data |
| `otadata` | data/ota | Stores next-boot OTA selection |
| `phy_init` | data/phy | Standard ESP-IDF PHY data |
| `ota_0` | app/ota_0 | Application slot A |
| `ota_1` | app/ota_1 | Application slot B |

### Starting layout for this 16 MB board

Create `app/partitions.csv` using this learning-project layout:

| Name | Type | Subtype | Offset | Size | Source/reason |
|---|---|---|---:|---:|---|
| `nvs` | data | nvs | `0x9000` | `0x6000` | Conventional ESP-IDF layout |
| `otadata` | data | ota | `0xF000` | `0x2000` | Redundant boot-selection sectors |
| `phy_init` | data | phy | `0x11000` | `0x1000` | Standard PHY data partition |
| `ota_0` | app | ota_0 | `0x20000` | `0x700000` | 7 MiB application slot |
| `ota_1` | app | ota_1 | `0x720000` | `0x700000` | Equal-size alternate slot |

This leaves unused flash for future data requirements. Application partitions
remain aligned to `0x10000`.

Configure ESP-IDF to use the custom CSV and keep the flash size at the verified
16 MB value.

Build and inspect the generated partition table. Confirm:

- both app slots exist and have equal size;

- neither slot extends beyond the 16 MB flash;

- the built application binary fits comfortably in either slot.

The first full serial flash installs the bootloader, partition table, OTA
metadata, and initial application. Later HTTP updates can replace only the
application.

## Checkpoint 2: expose the running version

- [ ] Checkpoint 2 complete

Implement a read-only health endpoint before writing any flash. This separates
HTTP server problems from OTA problems.

Give the project a visible version using the ESP-IDF project version mechanism.
Use different versions for successive test builds.

Include:

```c
#include "esp_app_desc.h"
```

Read the running application description:

```c
const esp_app_desc_t *esp_app_get_description(void);
```

| Input | Return value | Ownership | Useful field |
|---|---|---|---|
| None | Read-only application-description pointer | ESP-IDF owns it | `version` |

Do not free or modify the returned object.

## Checkpoint 3: start one HTTP server after DHCP

- [ ] Checkpoint 3 complete

Include:

```c
#include "esp_http_server.h"
```

Start from:

```c
HTTPD_DEFAULT_CONFIG()
```

Override only the project-specific port:

| Field | Value | Reason |
|---|---:|---|
| `server_port` | `8080` | Matches the exercise's client commands |
| Other fields | Defaults | Tune only after evidence |

Start the server:

```c
esp_err_t httpd_start(httpd_handle_t *handle,
                      const httpd_config_t *config);
```

| Argument | Value | Direction | Reason |
|---|---|---|---|
| `handle` | Address of a handle initialized to `NULL` | Output | Receives the running server handle |
| `config` | Address of HTTP configuration | Input | Server reads port and task settings |

Start the server from the `IP_EVENT_ETH_GOT_IP` path, not merely on physical
link-up. A client needs an IP address to reach it.

Keep the server handle in state that survives the event callback. A file-level
`static httpd_handle_t` is appropriate. Before starting, check whether it is
already non-`NULL`, because DHCP renewal or reconnect can produce another
GOT_IP event.

The invariant should be:

```text
NULL server handle     -> no server exists
non-NULL server handle -> one server exists; do not start another
```

## Checkpoint 4: register `GET /health`

- [ ] Checkpoint 4 complete

A URI handler must match this callback signature:

```c
esp_err_t health_handler(httpd_req_t *req);
```

The HTTP server supplies `req` when a matching request arrives.

Describe the route using `httpd_uri_t`:

| Field | Value | Reason |
|---|---|---|
| `.uri` | `"/health"` | Protocol endpoint |
| `.method` | `HTTP_GET` | Read-only operation |
| `.handler` | Health callback name | Function pointer |
| `.user_ctx` | `NULL` | No custom context initially |

Register it:

```c
esp_err_t httpd_register_uri_handler(
    httpd_handle_t handle,
    const httpd_uri_t *uri_handler);
```

| Argument | Value | Direction | Reason |
|---|---|---|---|
| `handle` | Running HTTP server | Input | Selects the server instance |
| `uri_handler` | Address of route description | Input | Supplies URI, method, callback, and context |

Send a short version/status response:

```c
esp_err_t httpd_resp_send(httpd_req_t *req,
                          const char *buffer,
                          ssize_t buffer_length);
```

| Argument | Value | Direction | Reason |
|---|---|---|---|
| `req` | Current request pointer | Input | Selects the response |
| `buffer` | Status string containing version | Input buffer | Response body |
| `buffer_length` | `HTTPD_RESP_USE_STRLEN` | Input | Calculate length from C string |

Test:

```bash
curl --fail http://DEVICE_IP:8080/health
```

Do not continue until the running version is returned reliably.

## Checkpoint 5: register `POST /ota` and select a partition

- [ ] Checkpoint 5 complete

Register a second `httpd_uri_t`:

| Field | Value | Reason |
|---|---|---|
| `.uri` | `"/ota"` | Update endpoint |
| `.method` | `HTTP_POST` | Request contains a binary body |
| `.handler` | OTA callback name | Handles one upload |
| `.user_ctx` | `NULL` | No custom context initially |

The callback signature is:

```c
esp_err_t ota_handler(httpd_req_t *req);
```

`req->content_len` contains the declared request-body size. Reject an empty body
before beginning OTA.

Include:

```c
#include "esp_ota_ops.h"
#include "esp_partition.h"
```

Select the inactive slot:

```c
const esp_partition_t *esp_ota_get_next_update_partition(
    const esp_partition_t *start_from);
```

| Argument | Value | Reason |
|---|---|---|
| `start_from` | `NULL` | Let ESP-IDF select the next OTA slot |

| Return | Meaning |
|---|---|
| Non-`NULL` pointer | Valid inactive OTA partition found |
| `NULL` | No suitable partition; reject the request |

Useful partition fields:

| Field | Use |
|---|---|
| `label` | Log which slot is selected |
| `address` | Diagnostic flash offset |
| `size` | Reject a request larger than the slot |

The partition pointer describes ESP-IDF-owned metadata. Do not free it.

Before erasing flash, reject:

- an empty body;

- a missing update partition;

- a body larger than `partition->size`.

## Checkpoint 6: begin the OTA operation

- [ ] Checkpoint 6 complete

Declare a local `esp_ota_handle_t` for this request.

```c
esp_err_t esp_ota_begin(const esp_partition_t *partition,
                        size_t image_size,
                        esp_ota_handle_t *out_handle);
```

| Argument | Value | Direction | Reason |
|---|---|---|---|
| `partition` | Selected inactive partition | Input | Destination for erase/write |
| `image_size` | `req->content_len` | Input | Request size is known |
| `out_handle` | Address of local OTA handle | Output | Receives the active operation handle |

If this returns `ESP_OK`, an OTA operation is active. From this point until
`esp_ota_end()`, every receive or write failure must call:

```c
esp_err_t esp_ota_abort(esp_ota_handle_t handle);
```

Abort releases operation state and leaves the incomplete partition unselected.
The currently running application remains unchanged.

## Checkpoint 7: stream the request into flash

- [ ] Checkpoint 7 complete

Do not allocate RAM for the entire firmware image. Use a fixed-size buffer and
a remaining-byte counter.

```text
remaining = req->content_len

while remaining > 0:
    request at most min(buffer capacity, remaining)
    receive some bytes
    write exactly the received count
    subtract the received count from remaining
```

### Receive bytes

```c
int httpd_req_recv(httpd_req_t *req,
                   char *buffer,
                   size_t buffer_length);
```

| Argument | Value | Direction | Reason |
|---|---|---|---|
| `req` | Current request | Input/state | Server tracks request-body position |
| `buffer` | Small local byte buffer | Output | Receives next chunk |
| `buffer_length` | Minimum of capacity and remaining | Input | Prevent overflow and over-read |

| Return | Meaning | Action |
|---:|---|---|
| Positive | Actual bytes received | Write this exact count |
| `0` | Peer closed or no data | Abort and fail |
| `HTTPD_SOCK_ERR_TIMEOUT` | Receive timeout | Retry only under a finite policy |
| Other negative value | Socket failure | Abort and fail |

TCP may return fewer bytes than requested. Subtract the returned positive
count, not the requested length.

### Write bytes

```c
esp_err_t esp_ota_write(esp_ota_handle_t handle,
                        const void *data,
                        size_t size);
```

| Argument | Value | Direction | Reason |
|---|---|---|---|
| `handle` | Active OTA handle | Input | Selects this update operation |
| `data` | Receive buffer | Input buffer | Bytes just received |
| `size` | Positive receive count | Input | Write only valid bytes |

If a write fails, abort the OTA operation and return an HTTP failure. Do not
select the partition.

Streaming keeps memory usage fixed even when the firmware image is several
megabytes.

## Checkpoint 8: validate and select the new image

- [ ] Checkpoint 8 complete

After the remaining count reaches zero, finish OTA:

```c
esp_err_t esp_ota_end(esp_ota_handle_t handle);
```

`ESP_OK` means the completed application image validated. After this call, the
OTA handle is no longer valid regardless of the result. Do not call
`esp_ota_abort()` afterward.

If validation succeeds, select the written partition:

```c
esp_err_t esp_ota_set_boot_partition(
    const esp_partition_t *partition);
```

| Argument | Value | Reason |
|---|---|---|
| `partition` | Same partition that was written and validated | Update `otadata` for next boot |

Do not change boot selection if validation fails.

Setting the boot partition does not restart the board. It changes persistent
metadata that the bootloader reads later.

## Checkpoint 9: respond and restart

- [ ] Checkpoint 9 complete

After boot selection succeeds:

1. send an HTTP success response;

2. allow a brief bounded time for the response to leave the socket;

3. restart with:

```c
void esp_restart(void);
```

`esp_restart()` does not return. After reboot, the bootloader reads `otadata`
and attempts to start the selected image.

The order matters:

```text
receive all bytes
    -> validate image
        -> select boot partition
            -> send success
                -> restart
```

## Request ownership and failure paths

| Resource/state | Created by | Lifetime end | Failure action |
|---|---|---|---|
| Request pointer | HTTP server | Handler returns or board restarts | Do not free |
| Partition pointer | OTA partition API | ESP-IDF-managed metadata | Do not free |
| Receive buffer | Handler local storage | Handler returns | Automatic cleanup |
| OTA handle | `esp_ota_begin()` | `esp_ota_end()` or `esp_ota_abort()` | Abort only while active |
| Inactive image | OTA writes | Later erase or successful boot | Leave unselected if incomplete/invalid |
| Boot choice | `esp_ota_set_boot_partition()` | Later valid selection | Set only after validation |

Use clear HTTP errors for empty, oversized, interrupted, invalid, or failed
uploads. A low-level receive error should make the handler return an error so
the HTTP server closes the bad connection.

## Initial provisioning

With the custom table configured:

```bash
cd /workspaces/modbus_tcp_simulator/app
idf.py build
idf.py -p /dev/serial/by-id/<board-id> flash monitor
```

| Method | Content installed |
|---|---|
| Full serial flash | Bootloader, partition table, OTA metadata, application |
| HTTP OTA | Application binary only |

Serial remains the recovery path if a network or application failure prevents
another OTA request.

## Ethernet update test

1. Query the current version.

2. change the project version;

3. build a new application binary;

4. upload the binary;

5. wait for reboot;

6. query the version again.

```bash
curl --fail http://DEVICE_IP:8080/health

curl --fail \
  --header 'Content-Type: application/octet-stream' \
  --data-binary @build/APP_NAME.bin \
  http://DEVICE_IP:8080/ota

curl --fail http://DEVICE_IP:8080/health
```

Replace `APP_NAME` with the actual application binary name from the selected
build directory.

## Failure tests

- [ ] Empty body is rejected before OTA begins.

- [ ] Oversized body is rejected before flash erase.

- [ ] Non-ESP-IDF data fails validation and is not selected.

- [ ] Interrupted upload aborts and the current application keeps running.

- [ ] Valid upload responds successfully and then restarts.

- [ ] `/health` reports the new version after restart.

- [ ] A second valid update uses the alternate slot.

- [ ] Serial flashing can still recover the board.

## Diagnose by stage

| Last successful stage | Investigate next |
|---|---|
| DHCP works, `/health` does not | Server start timing, port, route registration |
| `/health` works, `/ota` rejects | Method, content length, partition table |
| OTA begin fails | Partition subtype, running-slot conflict, size, flash config |
| Receive loop stops | Partial-read logic, timeout policy, client disconnect |
| Writes finish, validation fails | Wrong binary, missing bytes, image integrity |
| Boot selection succeeds, old version returns | Version change, restart, otadata, boot logs |
| New image boot-loops | Application behavior; recover over serial |

A successful build proves the API usage compiles. Only hardware testing proves
flash writes, boot selection, restart, and recovery behavior.

## Code organization

After the first working version, a useful separation is:

```text
app.c                 application composition
ethernet_w5500.c/.h   Ethernet driver lifecycle
network_events.c/.h   ETH/IP callbacks
ota_server.c/.h       HTTP server, routes, and OTA handler
```

The GOT_IP callback can call an idempotent `ota_server_start()` helper. Keep
HTTP and flash-update state out of the Ethernet driver module.

## Completion questions

- Why must the running partition remain untouched?

- What is the role of `otadata`?

- What starts and ends an OTA handle's lifetime?

- Why is the firmware received in chunks?

- Why must the receive loop use the actual returned byte count?

- Why does an interrupted upload leave the current firmware bootable?

- Why must validation precede boot selection?

- What is installed by serial provisioning that HTTP OTA does not replace?

## Before production use

A production design needs more than robust error handling. Add a security and
recovery design covering:

- authenticated and encrypted transport;

- signed firmware and secure boot;

- anti-downgrade rules;

- rollback and post-boot confirmation;

- credential provisioning and rotation;

- upload size, time, rate, and concurrency limits;

- recovery after power loss and repeated failed boots;

- durable update/version logging.

Do not describe this unauthenticated HTTP endpoint as safe outside the isolated
learning network.

## Evidence sources

- ESP-IDF v6.0.2 `esp_http_server.h` for server and request contracts.

- ESP-IDF v6.0.2 `esp_ota_ops.h` for OTA handle lifetime and validation.

- ESP-IDF v6.0.2 `esp_app_desc.h` for application version information.

- ESP-IDF partition-table documentation and generated build artifacts.

- Waveshare documentation for the verified 16 MB flash hardware.

When examples conflict with the pinned headers, use the ESP-IDF v6.0.2 headers
as the API authority for this project.
