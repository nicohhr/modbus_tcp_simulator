# Persistent Ethernet IPv4 configuration

Firmware `0.5.0` supports persistent DHCP or static IPv4 mode on the W5500
Ethernet interface. Network state is stored as one committed blob under the
separate NVS namespace/key `network/config`; Modbus tester configuration,
including Unit ID and measurement profile, remains under `tester` and is never
modified by a network update.

HTTP management and OTA remain unauthenticated plaintext on port 8080 for an
isolated learning network only. They are not production-safe.

## Resource contract

`GET /api/v1/network` reports the saved mode and values currently active on the
Ethernet netif:

```json
{
  "mode": "dhcp",
  "ipv4": {
    "address": "192.168.30.77",
    "gateway": "192.168.30.1",
    "netmask": "255.255.255.0"
  },
  "dns": "192.168.30.1"
}
```

`PUT /api/v1/network` is strict and mode-specific. DHCP accepts no stale static
fields:

```json
{"mode":"dhcp"}
```

Static mode requires every field:

```json
{
  "mode": "static",
  "ipv4": {
    "address": "192.168.30.80",
    "gateway": "192.168.30.1",
    "netmask": "255.255.255.0"
  },
  "dns": "192.168.30.1"
}
```

Addresses must use canonical dotted-decimal IPv4. Firmware rejects zero-net,
loopback, multicast, and reserved-high unicast values; noncontiguous masks;
prefixes without ordinary usable hosts (`/31`, `/32`, and `/0`); network or
broadcast host addresses; a gateway outside the selected subnet; and a gateway
that equals the board address or subnet endpoints. DNS must be usable unicast.
Unknown, missing, and duplicate JSON fields are rejected.

## Restart semantics

On success, firmware atomically commits the next-boot network blob and sends a
complete `200` JSON response before starting a 1500 ms restart timer. A static
response identifies the URL to use after restart:

```json
{
  "mode": "static",
  "ipv4": {
    "address": "192.168.30.80",
    "gateway": "192.168.30.1",
    "netmask": "255.255.255.0"
  },
  "dns": "192.168.30.1",
  "restart": {
    "scheduled": true,
    "delay_ms": 1500,
    "reconnect": "http://192.168.30.80:8080"
  }
}
```

DHCP responses omit static fields and direct the caller to discover the newly
leased address. The connection used for PUT is expected to close during reboot.
Callers must reconnect at the configured static address or discover the DHCP
lease, then verify `GET /api/v1/network` and `GET /health`.

At boot, static mode stops the DHCP client and calls `esp_netif_set_ip_info` and
`esp_netif_set_dns_info` before `esp_eth_start`. Static services become ready on
`ETHERNET_EVENT_CONNECTED`; DHCP services become ready on
`IP_EVENT_ETH_GOT_IP`. Link loss makes Modbus unavailable in either mode.

## CLI

```bash
python3 scripts/modbus_tester_cli.py --json get-network 192.168.30.77

python3 scripts/modbus_tester_cli.py --json set-network 192.168.30.77 static \
  --address 192.168.30.80 --gateway 192.168.30.1 \
  --netmask 255.255.255.0 --dns 192.168.30.1

# Run against the board's current address, then rediscover its DHCP lease.
python3 scripts/modbus_tester_cli.py --json set-network 192.168.30.80 dhcp
```

Changing network mode does not reset or rewrite `/api/v1/config`. In
particular, a board assigned Unit ID 3 and its existing simulated-variable
profile retain those settings across this operation.
