# Two-board bench procedure

Two boards let you demonstrate the whole chain for the first time:

```
controller --UART--> child node --mesh--> root node --MQTT/TLS--> server
                                                                     |
controller <---------- child deletes <---------- ack <---------------+
```

You do not need two controllers. One board is wired to the instrument; the
other is the root and needs only power and Wi-Fi.

---

## 0. What you need

| Item | Why |
|---|---|
| 2 × ESP32C6XBEE | one root, one child |
| 1 × panel controller | the child polls it |
| USB cables for both | flashing and logs |
| **A Wi-Fi access point** | the root needs an IP to reach the broker |
| A laptop running the server | `docker compose up` |
| ESP-IDF 6.x installed | `idf.py` |

**The access point is not optional.** In ESP-WIFI-MESH only the root holds an IP
stack, and it obtains one by joining a router. With no router the mesh can still
form, but the root cannot publish and you will never see an acknowledgement.
A phone hotspot is fine — 2.4 GHz only, and note the SSID and password.

---

## 1. Choose the roles

| | Board A | Board B |
|---|---|---|
| Role | **root** | **child** |
| Wired to controller | no | **yes** (UART1: GPIO10→J2-10, GPIO11→J2-9) |
| Publishes to broker | yes | no |
| `MESH_IS_ROOT` | `y` | `n` |
| `DRUGNODE_NODE_ADDR` | `1` | `2` |

If your controller has an XBee socket, the child seats in it. The root can sit
anywhere within radio range on USB power.

---

## 2. Configure board A (root)

```bash
idf.py set-target esp32c6
idf.py menuconfig
```

| Menu | Setting | Value |
|---|---|---|
| Node Identity & Role | `DRUGNODE_SITE_ID` | `site-a` |
| | `DRUGNODE_NODE_ADDR` | `1` |
| | `DRUGNODE_PROFILE` | the profile of the store you are monitoring |
| | **`MESH_IS_ROOT`** | **`y`** |
| ESP-WIFI-MESH | `MESH_ROUTER_SSID` | your hotspot |
| | `MESH_ROUTER_PASSWD` | your hotspot password |
| | `MESH_NET_ID_HEX` | 12 hex characters, e.g. `001122334455` |
| | `MESH_AP_PASSWD` | any 8+ characters, **same on both boards** |
| MQTT TLS Uplink | `MQTT_BROKER_URI` | `mqtts://<laptop-ip>:8883` |
| | `MQTT_CA_PEM` | contents of `server/mosquitto/certs/ca.crt` |
| | `MQTT_USERNAME` / `MQTT_PASSWORD` | `drugnode` / as set in compose |
| Modbus RTU | anything | unused on the root |

Find the laptop IP with `ipconfig` (Windows) or `ip addr` (Linux). The phone
hotspot and the laptop must be on the same network as each other.

---

## 3. Configure board B (child)

Identical, except:

| Menu | Setting | Value |
|---|---|---|
| Node Identity & Role | `DRUGNODE_NODE_ADDR` | **`2`** |
| | **`MESH_IS_ROOT`** | **`n`** |
| MQTT TLS Uplink | anything | **ignored on a child** |
| Modbus RTU | `MODBUS_SLAVE_ADDR` | the controller's address |
| | `MODBUS_BAUD_RATE` | from the controller's manual |
| | `MODBUS_REG_COUNT` etc. | unknown — see step 5 |

`MESH_ROUTER_SSID`, `MESH_AP_PASSWD` and `MESH_NET_ID_HEX` **must match board A
exactly.** A single character difference and the child joins nothing.

---

## 4. Flash and watch both

```bash
idf.py -p COM3 flash monitor     # board A
idf.py -p COM5 flash monitor     # board B
```

### Board A (root) should print

```
store: Created new ring buffer (1700 slots)
mesh_transport: Mesh root address acquired
main: Heartbeat: ok=0 fail=0 queued=0 dropped=0 mtx=0 mrx=0
```

### Board B (child) should print

```
store: Created new ring buffer (1700 slots)
mesh_transport: Mesh parent connected (layer=1)
main: Heartbeat: ok=1 fail=0 queued=0 dropped=0 mtx=1 mrx=0
```

`layer=1` means the child is one hop below the root. `ok=1` rising means the
Modbus poll is succeeding — the controller is answering.

### If it goes wrong

| Symptom | Meaning |
|---|---|
| Child never prints `Mesh parent connected` | SSID, password or mesh ID differs between boards |
| `Mesh network ID contains a non-hex character` | the 12-character ID has a letter beyond `f` |
| `Register map invalid` | an offset is at or above `MODBUS_REG_COUNT` |
| `Poll failed` repeating, `ok=0` | wrong slave address, wrong baud, or A/B swapped on the UART |
| Root has no IP | it did not join the hotspot — check the router SSID |

---

## 5. Find the controller's register map (child only)

Enable `CONFIG_MODBUS_SCAN_MODE` on board B, flash, and watch:

```
=== MODBUS SCAN MODE (registers 0..63) ===
Reg 00..07: 0 0 245 481 12 0 0 0
Reg 08..15: 0 0 0 0 0 0 0 0
```

Warm the sensor with your hand and watch which numbers move. Suppose register 2
tracks temperature and 3 tracks humidity:

```
MODBUS_BASE_REG   = 0
MODBUS_REG_COUNT  = 4
MODBUS_OFFSET_TEMP = 2
MODBUS_OFFSET_RH   = 3
MODBUS_DIV_TEMP    = 10      # 245 -> 24.5 C
MODBUS_DIV_RH      = 10      # 481 -> 48.1 %
```

Turn scan mode off and rebuild. The heartbeat `ok=` count should climb.

---

## 6. The tests to record

Run these in order and write down what you see. Each one is a row in the report's
test table.

### T6 — the poll succeeds
Both boards running, child wired to the controller.
**Pass:** child's `ok=` counter increases, `fail=` stays at zero.

### T7 — the register map is identified
Scan mode output, plus plausible values after configuring.
**Pass:** warming the sensor moves the temperature register.

### T8 — the store survives a power cut
Pull the child's USB while `queued=` is above zero, plug it back in.
**Pass:** `Recovered store: count=N` with N close to what it was. At most one
record lost — the one in flight.

### T9 — one hop delivers
Child sends, root receives.
**Pass:** root's `mrx=` increases and its `queued=` stays near zero because it
publishes immediately.

### T10 — the root publishes
Root's MQTT connects.
**Pass:** `mqtt: MQTT TLS connected`, and a row appears in the database:
```bash
curl http://localhost:8080/api/latest
```

### T11 — the acknowledgement returns
**Pass:** child prints `main: Mesh ack received for seq=N`, and its `queued=`
count drops. This is the whole design working.

### T12 — a rejected record is kept
Stop the ingest container:
```bash
docker compose stop ingest
```
**Pass:** the child's `queued=` stops falling and no ack appears. Restart it and
the queue drains within one poll period.

### T13 — the record is stored exactly once
Note a `seq` in the database, then resend it by hand:
```bash
mosquitto_pub -h localhost -p 1883 -u drugnode -P ChangeMeMqttPass \
  -t drugnode/site-a/2/telemetry \
  -m '{"node":2,"seq":<N>,"fl":7,"t":5.2,"rh":55,"dp":12,"up":5000,"now":6000,"profile":"CCT"}'
```
**Pass:** `"result": "stored"` returned, row count unchanged.

### T14 — node identity is preserved
Both nodes publish. **Pass:** the database holds rows for `node=1` and `node=2`
separately, even where their `seq` values coincide.

---

## 7. What to capture for the report

For each test above, record:

- the test number and what you did,
- the actual log lines (copy from the monitor, do not paraphrase),
- pass or fail,
- a photograph of the two boards with the controller.

Then update Table 3.3: change each `Pending hardware` to `Passed` or `Failed`
with the observed value. **A failed test recorded honestly is worth more than a
passed test you cannot show.**

---

## 8. The honest limit of two boards

Two boards prove one hop. They do **not** prove:

- **multi-hop** — that needs three boards in a line, or one far enough that the
  child cannot reach the root directly,
- **re-parenting** — that needs a third board to remove,
- **the pending table beyond 16 entries** — that needs more simultaneous
  in-flight records than one child can produce, since the design keeps one in
  flight per child.

Say so in the report. "Two-node delivery confirmed; multi-hop and re-parenting
remain untested" is a true statement and an examiner will respect it more than a
claim you cannot back.

---

## 9. If you can only get one board

Do the server half instead — it needs no hardware at all:

```bash
cd drugnode/server/tests
python3 run_pipeline.py
```

That produces Table 4.2, which is already in the report.
