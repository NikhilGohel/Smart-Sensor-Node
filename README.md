# ESP-WIFI-MESH Pharmaceutical Storage Sensor Node

Retrofit mesh-networked sensor node built on the **ESP32C6XBEE** module (`ESP32-C6-WROOM-1U-N4`, 4 MB flash, 512 KB SRAM, U.FL antenna) for non-intrusive pharmaceutical storage monitoring (ICH Q1A(R2), USP `<659>`, USP `<1079.2>`, Zone IVb).

## 1. Hardware Wiring (Fixed)

The module seats directly into the commercial panel controller's 2×10 (2.0 mm pitch) XBee socket.

| Function | ESP32-C6 Pin | Header Pin | Notes |
| --- | --- | --- | --- |
| Modbus UART1 TX | `GPIO10` | `J2-10` | TTL UART to controller |
| Modbus UART1 RX | `GPIO11` | `J2-9` | TTL UART from controller |
| Console UART0 TX | `GPIO16` | `J1-2` | Kept free for programming/logs |
| Console UART0 RX | `GPIO17` | `J1-3` | Kept free for programming/logs |
| Status LED (active low) | `GPIO15` | `D1` | On-module indicator |
| User Switch (active low) | `GPIO20` | `SW1` | On-module switch |
| Boot Strapping | `GPIO9` | `J3-2` | Download boot strap |

No RS-485 transceiver, secondary sensors, or actuation relays are used.

## 2. Modbus RTU Frame Format & CRC-16

- **Request (8 bytes):** `[addr][func][reg_hi][reg_lo][cnt_hi][cnt_lo][crc_lo][crc_hi]`
  - Example: `01 03 00 00 00 03 05 CB`
- **Reply:** `[addr][func][byte_count][data...][crc_lo][crc_hi]`
- **Exception Reply:** `func | 0x80` followed by 1-byte exception code.
- **CRC-16/Modbus:** Polynomial `0xA001` (reflected), init `0xFFFF`, no final XOR (`"123456789"` → `0x4B37`).

## 3. Register Scan Procedure (Unknown Controller Map)

1. Run `idf.py menuconfig` → `DrugNode Sensor Configuration` → `Modbus RTU Interface`.
2. Enable `MODBUS_SCAN_MODE` (`y`) and set `MODBUS_SLAVE_ADDR` and `MODBUS_BAUD_RATE`.
3. Flash and monitor (`idf.py flash monitor`). The node reads registers `0..63` in blocks of 8 and prints their raw values.
4. Warm the controller's sensor and observe which register indices track temperature, humidity, and differential pressure.
5. Disable `MODBUS_SCAN_MODE`, configure `MODBUS_BASE_REG`, `MODBUS_REG_COUNT`, `MODBUS_OFFSET_*`, and `MODBUS_DIV_*`, then rebuild.

## 4. Build & Test Instructions

### A. Host Protocol Tests (C11, No Hardware Required)
```bash
cd tests/host
make
```
Verifies T1 (CRC-16 check value `0x4B37`), T2 (request/11-byte reply layout), T3 (corrupted reply rejection), T4 (exception detection), and 20-byte `sensor_record_t` CRC32 sealing.

### B. Firmware Build (ESP-IDF v6.x)
```bash
idf.py set-target esp32c6
idf.py menuconfig   # Configure Wi-Fi SSID, Mesh ID, MESH_IS_ROOT, MQTT URI/credentials
idf.py build
```

### C. Server Stack & Unit Tests
```bash
cd server/tests
python3 test_server.py
```
To deploy Mosquitto + Ingest Service with Docker Compose:

```bash
cd server/mosquitto
bash setup.sh          # creates passwd and certs/ — required, cannot be committed
cd ..
docker compose up -d --build
```

`setup.sh` generates the two things `mosquitto.conf` references but that cannot
live in a repository: the password file and a private CA with a broker
certificate. Without it the broker exits immediately and nothing connects.

**The CA must also be trusted by the node.** `esp_crt_bundle_attach` validates
against the public Mozilla root store, so it will reject a private CA. Paste the
contents of `server/mosquitto/certs/ca.crt` into menuconfig under *MQTT TLS
Uplink -> CA certificate PEM*. When that field is empty the firmware falls back
to the public bundle, which only works with a certificate from a public CA.

The default password `ChangeMeMqttPass` is in this repository and protects
nothing. Change it in `docker-compose.yml` before deploying anywhere reachable.
REST API endpoints exposed on port `8080`: `/api/latest`, `/api/mkt?site=site-a&node=1`, `/api/alarms`.

## 5. Verification Status

### Verified

- **Host protocol tests** (`tests/host`, C11, no hardware): CRC-16 check value
  `0x4B37`, request and 11-byte reply layout, corrupted-reply rejection,
  exception detection, and 20-byte `sensor_record_t` CRC32 sealing.
- **Target build, both roles** (ESP-IDF 6.1.1, `esp32c6`): compiles and links
  with `CONFIG_MESH_IS_ROOT` both set and clear. Between the two
  configurations every line of the firmware is compiled.
- **Server unit tests** (`server/tests`): MKT analytical cases (Table 4.1 —
  `25.0000`, `5.0000`, `25.8582`, `9.9507`, `40.0000`, `24.4477` °C), SQLite
  deduplication, Zone IVb acceptance, unknown-profile dead-letter rejection,
  LWT counter preservation, and SHA-256 chain verification.

### Not yet verified

Nothing in this repository has been **run on hardware**. No board has been
flashed, no mesh has been formed, and no byte has been exchanged with a
controller. The following bench tests are specified and unexecuted:

**T6–T16** — controller register scan, poll success, power-cut queue survival,
1-hop and 2-hop mesh forwarding, re-parenting after node loss, root MQTT/TLS
publish, downward 5-byte acknowledgement deletion, and rejected-record
retention.

Every behavioural claim in the accompanying report is therefore a design claim.
A clean build proves the code is complete and self-consistent; it proves
nothing about runtime behaviour.

## 6. Corrections Applied

Eleven defects were found by review and fixed before the first successful
build. Two would have failed immediately on the bench: a watchdog panic every
30 seconds, and the same record being retransmitted once per second until
acknowledged. See [`CORRECTIONS.md`](CORRECTIONS.md) for each one, what it
would have done, and how it was fixed.
