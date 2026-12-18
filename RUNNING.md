# Running DrugNode

Three parts, in order of what you can actually run today.

| Part | Needs | Proves |
|---|---|---|
| 1. Server stack | Docker | The pipeline stores and acknowledges records |
| 2. Simulated node | Docker + `mosquitto_pub` | End-to-end without hardware |
| 3. Firmware | ESP-IDF + a board | The node itself |

---

## Part 1 — The server stack

### Prerequisite

Docker Desktop (Windows/macOS) or Docker Engine (Linux). On Windows, WSL2 must be
enabled — Docker Desktop offers to install it on first launch.

### Steps

```bash
cd drugnode/server/mosquitto
bash setup.sh          # REQUIRED - see the note below
cd ..
docker compose up -d --build
docker compose ps      # both services should show "running"
```

### Why `setup.sh` is required

`mosquitto.conf` refuses anonymous clients and serves TLS on 8883, which needs a
password file and a certificate. Neither can live in a repository — one holds a
credential, the other a private key. Without them mosquitto exits at start-up.

`setup.sh` creates:

- `mosquitto/passwd` — the `drugnode` user, via `mosquitto_passwd` inside the
  broker image
- `mosquitto/certs/ca.crt`, `server.crt`, `server.key` — a private CA and a
  broker certificate with its IP in the subject alternative name

It is idempotent: existing files are left alone.

### If it does not come up

```bash
docker compose logs mosquitto | tail -20
```

| Message | Cause |
|---|---|
| `Unable to open pwfile` | `setup.sh` was not run, or `passwd` is a directory |
| `Error: Unable to load server key file` | certs missing; re-run `setup.sh` |
| `Address already in use` | another broker is on 1883/8883 |

If Docker created a **directory** named `passwd` (it does this when the file is
absent at container start), delete it and re-run `setup.sh`:

```bash
rm -rf mosquitto/passwd
bash setup.sh
```

### Checking the API

```bash
curl http://localhost:8080/api/latest
curl "http://localhost:8080/api/mkt?site=site-a&node=1"
```

Both return JSON. Empty results are correct before any data arrives.

---

## Part 2 — Simulated node (no hardware needed)

This is the most valuable test you can run, because it exercises the whole
server half of the system: ingest, judging, storage, and the acknowledgement.

### Send one record

```bash
mosquitto_pub -h localhost -p 1883 -u drugnode -P ChangeMeMqttPass \
  -t drugnode/site-a/1/telemetry \
  -m '{"node":1,"seq":1,"fl":7,"t":5.2,"rh":55.0,"dp":12,"up":5000,"now":6000,"profile":"CCT"}'
```

`t:5.2` is inside the CCT band (2–8 °C), so this record should be accepted.

### Watch the acknowledgement

In a second terminal, subscribe to the ack topic **before** publishing:

```bash
mosquitto_sub -h localhost -p 1883 -u drugnode -P ChangeMeMqttPass \
  -t 'drugnode/+/+/ack' -v
```

You should see:

```
drugnode/site-a/1/ack {"seq": 1, "result": "stored"}
```

That single exchange demonstrates the four things the report claims:

1. the record was attributed to **node 1**,
2. the server stamped a **measurement time** from `up` and `now`,
3. it was stored **once** — resend the same `seq` and you get
   `"result": "stored"` again with no second row,
4. the acknowledgement came **after** the database commit.

### Prove exactly-once

Send the identical message again. The ack repeats, the row count does not:

```bash
curl -s http://localhost:8080/api/latest | python3 -m json.tool
```

### Prove an out-of-range record is judged, not dropped

```bash
mosquitto_pub -h localhost -p 1883 -u drugnode -P ChangeMeMqttPass \
  -t drugnode/site-a/1/telemetry \
  -m '{"node":1,"seq":2,"fl":7,"t":25.0,"rh":55.0,"dp":12,"up":7000,"now":8000,"profile":"CCT"}'
```

25 °C in a CCT (2–8 °C) store is an excursion. It is still stored — the server
records the severity rather than discarding the reading — and
`/api/alarms` will list it.

---

## Part 3 — Firmware

### Prerequisite

ESP-IDF 6.x installed and the environment exported:

```bash
. $HOME/esp/esp-idf/export.sh      # Linux/macOS
%USERPROFILE%\esp\esp-idf\export.bat   # Windows
```

### Build

```bash
cd drugnode
idf.py set-target esp32c6
idf.py menuconfig
idf.py build
```

### In menuconfig, set at minimum

| Menu | Setting | Notes |
|---|---|---|
| Node Identity & Role | `DRUGNODE_SITE_ID` | letters, digits, `-`, `_` only |
| | `DRUGNODE_NODE_ADDR` | unique per board, 1–254 |
| | `DRUGNODE_PROFILE` | `CRT`, `CCT`, `FROZEN` or `ZONE_IVB` |
| | `MESH_IS_ROOT` | on for exactly one board |
| ESP-WIFI-MESH Network | SSID, password, mesh ID (12 hex chars) | same on every board |
| MQTT TLS Uplink | `MQTT_BROKER_URI` | `mqtts://<server-ip>:8883` |
| | `MQTT_CA_PEM` | paste `certs/ca.crt` — see below |
| Modbus RTU Interface | slave address, baud, base register | unknown until you scan |

### The CA field matters

The firmware validates the broker against the **public Mozilla root store** by
default. A certificate from the private CA that `setup.sh` generates will be
rejected, and the error (`certificate verify failed`) does not say why.

Paste the contents of `server/mosquitto/certs/ca.crt` into **CA certificate PEM**.
Leave it empty only if your broker uses a certificate from a public CA.

### Flash and watch

```bash
idf.py -p COM3 flash monitor      # Windows
idf.py -p /dev/ttyUSB0 flash monitor   # Linux
```

Expected boot sequence:

```
store: Recovered store: count=0, next_seq=1, dropped=0
mesh_transport: Mesh parent connected (layer=1)
main: Heartbeat: ok=0 fail=0 queued=0 dropped=0 mtx=0 mrx=0
```

`ok=` rising means the Modbus poll is succeeding. `fail=` rising means the
controller is not answering — check the wiring and the slave address.

### Finding the controller's register map

Enable `CONFIG_MODBUS_SCAN_MODE`, flash, and watch the log. It reads registers
0–63 in blocks of eight. Warm the sensor and note which indices move, then set
`MODBUS_BASE_REG`, `MODBUS_REG_COUNT`, `MODBUS_OFFSET_*` and `MODBUS_DIV_*` to
match, and turn scan mode off again.

---

## What has and has not been verified

**Verified in this repository:**

- Server unit tests — 4 tests, all passing (`cd server/tests && python3 -m unittest test_server -v`)
- Firmware compiles and links for the ESP32-C6 in both the root and the child
  configuration

**Not verified:**

- Nothing has been flashed. No mesh has been formed. No byte has been exchanged
  with a real controller.
- The Docker stack has not been started here — the certificate and password
  generation was written but not executed in an environment with Docker.

Run Part 2 before your viva. It takes five minutes, needs no hardware, and turns
the server half of the report from a design claim into something you have
watched work.
