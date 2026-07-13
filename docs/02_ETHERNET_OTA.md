# Exercise 2: application OTA over Ethernet

## Goal

Extend the working DHCP firmware so later application versions can be uploaded
over Ethernet and booted without reconnecting a serial cable.

This exercise updates the ESP-IDF application only. It does not remotely
replace the bootloader or partition table.

## Required first provisioning

One initial serial flash is unavoidable. Before Ethernet OTA can work, the
device must already contain:

- an OTA-aware bootloader;
- an OTA partition table;
- the first application that connects to Ethernet and exposes the update path.

After that provisioning step, normal application updates can use Ethernet. Keep
serial flashing available as the recovery path for a broken network or firmware
image.

## Prerequisites

- Exercise 1 passes on the real board.
- The 16 MB W25Q128 flash is confirmed for the Waveshare ESP32-S3-ETH.
- The application IP address is known through DHCP logs or a DHCP reservation.
- The update network is isolated and trusted for this learning implementation.

## Partition design

OTA needs at least:

```text
nvs       persistent data
otadata   boot-slot selection metadata
ota_0     application slot A
ota_1     application slot B
```

The running slot must never be overwritten. If the device boots from `ota_0`,
write the new image to `ota_1`; after reboot, their roles reverse.

Design `partitions.csv` for the board's 16 MB flash. Do not reuse the former
2 MB learning layout. Ensure each OTA slot is larger than the built application
with useful growth margin and leave room for any later data partitions. Configure
the project to use that custom table through `idf.py menuconfig`.

In `Serial flasher config`, keep the detected flash capacity at 16 MB. The
current Hello World baseline has already been corrected to this value.

## First learning protocol

Use a small HTTP server on the device:

```text
GET  /health  -> current firmware version and status
POST /ota     -> raw ESP-IDF application binary
```

This is intentionally plain, unauthenticated HTTP for an isolated learning
network. It is not production-safe and must not be exposed to an untrusted
network.

## Implementation checkpoints

### 1. Start the server after DHCP

Start `esp_http_server` only after `IP_EVENT_ETH_GOT_IP`. Ensure repeated DHCP
events do not create duplicate servers.

Implement `/health` first. Return a short response containing the running
firmware version from the ESP-IDF application descriptor. Verify this endpoint
before writing any flash-update code.

### 2. Select the inactive partition

At the start of `POST /ota`, call the ESP-IDF OTA API to obtain the next update
partition. Reject the request if no suitable partition exists, the body is
empty, or its declared length exceeds that partition.

### 3. Stream instead of buffering

Begin the OTA operation and receive the HTTP request body in small chunks. Write
each chunk immediately:

```text
HTTP receive -> small RAM buffer -> esp_ota_write()
```

Do not store the whole firmware image in RAM. Track the remaining byte count,
handle receive timeouts, and abort the OTA handle on interrupted uploads or
write failures.

### 4. Validate and select the image

After all bytes arrive:

1. finish the OTA operation so ESP-IDF validates the image;
2. select the written partition as the next boot partition;
3. send a successful HTTP response;
4. reboot after giving the response time to leave the socket.

Do not change the boot partition if validation fails.

### 5. Make versions observable

Give each build a visible project version. After reboot, `/health` must report
the new version so you can prove that the update actually booted.

## Initial serial provisioning

With the custom OTA table configured:

```bash
cd /workspaces/modbus_tcp_simulator/app
idf.py build
idf.py -p /dev/serial/by-id/<board-id> flash monitor
```

This full flash installs the bootloader, partition table, OTA metadata, and
initial application.

## Subsequent Ethernet update

Make a visible version change and rebuild. Upload only the application binary:

```bash
curl --fail http://DEVICE_IP:8080/health

curl --fail \
  --header 'Content-Type: application/octet-stream' \
  --data-binary @build/APP_NAME.bin \
  http://DEVICE_IP:8080/ota
```

After the device reboots, query `/health` again and confirm the version changed.

## Failure tests

- Upload an empty body and expect rejection.
- Upload data that is not an ESP-IDF image and expect validation failure.
- Reject an image larger than the inactive slot before writing it.
- Interrupt an upload and confirm the running image still boots.
- Power-cycle after a successful update and confirm the selected image persists.
- Confirm serial flashing can still recover the board.

## Completion checklist

- [ ] `/health` reports the current firmware version.
- [ ] A valid application image is streamed into the inactive slot.
- [ ] Invalid and oversized images are rejected.
- [ ] A successful update selects the new slot and reboots.
- [ ] The reported version changes after reboot.
- [ ] Later updates require Ethernet only.
- [ ] Serial remains documented as initial provisioning and recovery.

## Before production use

Replace this learning endpoint with a security design that includes authenticated
and encrypted transport, signed firmware, rollback with post-boot confirmation,
anti-downgrade policy, and credential provisioning. Plain HTTP upload is only a
teaching mechanism for an isolated network.
