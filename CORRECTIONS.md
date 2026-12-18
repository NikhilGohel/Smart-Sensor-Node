# Corrections applied before build

Six defects were found by review and fixed. Two of them would have caused
failures on the bench; the rest were latent. Nothing in this list was found by
compiling, because no compiler was available — they were found by reading the
code against the design.

---

## C1 — Watchdog panic every 30 seconds (would have failed immediately)

`CONFIG_MQTT_HEARTBEAT_INTERVAL_MS` defaulted to **30000 ms** and
`CONFIG_DRUGNODE_WDT_TIMEOUT_S` to **30 s**. The main loop reset the watchdog and
then slept for the full heartbeat interval — exactly the timeout. The watchdog
fires while the task is still sleeping and panics the node, on every cycle,
forever.

**Fix.** The heartbeat sleep is now sliced into one-second steps with a
watchdog reset after each. The heartbeat default is reduced to 10 s. The node no
longer depends on the two settings being configured consistently.

*Files:* `main/main.c`, `main/Kconfig.projbuild`

---

## C2 — The same record was retransmitted every second (would have flooded the mesh)

`store_peek_and_reserve()` never checked whether a record was already in
flight. The flush loop therefore re-read the head slot on every pass — once per
second — and sent the same record again, because the head is not removed until
the acknowledgement arrives. On a child this floods the mesh with duplicates; on
the root it republishes the same record every second.

The reservation flag existed but nothing consulted it.

**Fix.** `store_peek_and_reserve()` now returns `ESP_ERR_INVALID_STATE` while a
record is outstanding, so exactly one record is in flight at a time.

**Also added:** a retry timeout. Without it, a single lost acknowledgement would
leave the reservation set forever and stall the node permanently. The record is
now released and retried after `CONFIG_STORE_ACK_TIMEOUT_MS` (default 60 s).

*Files:* `main/store.c`, `main/Kconfig.projbuild`

---

## C3 — Division by zero if a divisor is set to 0

`CONFIG_MODBUS_DIV_TEMP`, `DIV_RH` and `DIV_DP` had no Kconfig range, so a value
of 0 was accepted. The poll then evaluates `(raw * 100) / DIV_TEMP`, which traps
on the RISC-V core and reboots the node in a loop.

**Fix.** All three divisors now carry `range 1 10000`, and `modbus_rtu_init()`
refuses to start if any of them is zero.

*Files:* `main/Kconfig.projbuild`, `main/modbus_rtu.c`

---

## C4 — Register offsets were never checked against the register count

The poll reads `CONFIG_MODBUS_REG_COUNT` registers into a local array and then
indexes it with `CONFIG_MODBUS_OFFSET_TEMP`, `_RH` and `_DP`. Nothing required
those offsets to be *below* the count. Set a count of 3 with an offset of 5 and
the firmware reads a slot the transaction never filled, storing a plausible but
meaningless value — the worst kind of fault, because the CRC still verifies.

**Fix.** `modbus_rtu_init()` rejects any offset at or above the register count,
and rejects a count above the 32-register buffer, with an explicit log line.

*Files:* `main/modbus_rtu.c`

---

## C5 — Mesh network ID parsed without a length check

`parse_hex_id()` read twelve characters from `CONFIG_MESH_NET_ID_HEX` with no
length test. A short string reads past the end of the literal.

**Fix.** The length is checked; a short ID logs an error and falls back to an
all-zero mesh ID rather than reading out of bounds.

*Files:* `main/mesh_transport.c`

---

## C6 — Pending table loses an entry silently when full

The root tracks which child sent which sequence number so the server's
acknowledgement can be routed back. With 16 entries, a burst of more than 16
unacknowledged records logs a warning and drops the mapping, so that record is
never acknowledged and never leaves the child's queue.

This is **not fixed** — it is documented. With one record in flight per child
(after C2) and the retry timeout, 16 entries is sufficient for a small
installation. If you deploy more than roughly 16 nodes, raise
`PENDING_TABLE_SIZE` in `main/main.c` or key the table on `(node, seq)`.

---

## C7 — The build ignored the project's partition table (found by building)

There was no `sdkconfig.defaults`, so ESP-IDF used its default partition table
with a **1 MB** app partition, and `partitions.csv` was never read. The mesh +
TLS image is 0x101440 bytes, so `app_check_size` failed with an overflow of
0x1440 bytes and the build stopped after linking.

**Fix.** `sdkconfig.defaults` now sets:

```
CONFIG_PARTITION_TABLE_CUSTOM=y
CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"
```

The project's own table gives a **1.88 MB** factory partition — 0.87 MB of
headroom over the current image — and keeps the 0.88 MB SPIFFS partition that
holds the 1 700-record ring (34 kB used).

**Important:** `sdkconfig.defaults` only applies to a *fresh* configuration. A
`sdkconfig` left behind by the failed build will keep the 1 MB table, so delete
it before rebuilding:

```
del sdkconfig
rmdir /s /q build
idf.py set-target esp32c6
idf.py build
```

## C9 — The partition table does not fit the default flash size (found by building)

With the custom table enabled, `gen_esp32part.py` failed before anything was
compiled. ESP-IDF defaults `CONFIG_ESPTOOLPY_FLASHSIZE` to **2 MB** for the
ESP32-C6, and this table runs to **2.81 MB**:

| Partition | Range | Size |
|---|---|---|
| nvs | 0x009000 – 0x00F000 | 24 kB |
| phy_init | 0x00F000 – 0x010000 | 4 kB |
| factory | 0x010000 – 0x1F0000 | 1.88 MB |
| storage | 0x1F0000 – 0x2D0000 | 0.88 MB |

**Fix.** `sdkconfig.defaults` now declares the module's real flash size:

```
CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y
CONFIG_ESPTOOLPY_FLASHSIZE="4MB"
```

The ESP32C6XBEE carries an ESP32-C6-WROOM-1U-**N4** — the N4 suffix means 4 MB.
The table was always valid; the declared flash size was wrong.

## C8 — Two warnings on a child build

`pending_put` and `on_server_ack` were reported as defined but not used. Both
are root-only — the pending table maps a sequence number back to the child that
holds it — and on a child build they are dead code.

**Fix.** The pending table, its helpers, `on_server_ack` and the mutex creation
are now inside `#ifdef CONFIG_MESH_IS_ROOT`.

---

## C10 — A broken guard from the C8 fix (found by building)

The `#ifdef CONFIG_MESH_IS_ROOT` added by C8 was applied to the pending table but
not to `on_server_ack`, because the pattern used to place the closing `#endif`
did not match the file. The result was worse than the warning it was meant to
fix: on a child build `pending_take` was not compiled, but `on_server_ack` still
called it, giving

```
main.c:115:9: error: implicit declaration of function 'pending_take'
```

**Fix.** `on_server_ack` is now inside its own `#ifdef` / `#endif` pair. Both
build configurations have been simulated by stripping the guarded blocks:

| Symbol | Child build | Root build |
|---|---|---|
| `pending_put` | absent, never referenced | defined, called once |
| `pending_take` | absent, never referenced | defined, called once |
| `on_server_ack` | absent, never referenced | defined, passed to `uplink_mqtt_init` |
| `app_main` | present | present |

The lesson: a conditional-compilation change must be checked in **both**
configurations. Only the child build had been compiled, which is why a guard
that removed code from one path and not the other went unnoticed.

---

## C11 — Scaling arithmetic widened (adopted from the v3 codebase)

`modbus_rtu.c` computed the scaled values without widening the operands first:

```c
r.t_c100 = (int16_t)((raw_t * 100) / CONFIG_MODBUS_DIV_TEMP);
```

The v3 codebase casts before multiplying, which is the safer form and states the
intent:

```c
r.t_c100 = (int16_t)(((int32_t)raw_t * 100) / CONFIG_MODBUS_DIV_TEMP);
r.rh100  = (uint16_t)(((uint32_t)raw_rh * 100U) / (uint32_t)CONFIG_MODBUS_DIV_RH);
```

On the ESP32-C6 an `int` is 32 bits, so `raw_t * 100` did not in fact overflow
(32767 x 100 = 3 276 700, well inside int32). The cast is therefore a clarity and
portability improvement rather than a bug fix — but it costs nothing and removes
the need to reason about integer promotion every time the line is read.

Adopted.

---

## C12 — Acknowledgement identity collision (multi-node data loss)

Sequence numbers are per-node: every child counts from 1. The root's pending
table was keyed on the sequence number alone, and `pending_put` overwrote an
existing entry when the sequence matched. Two children both holding `seq=42`
therefore collided — the second overwrote the first, and the server's
acknowledgement, which carries only `{"seq":N}`, was routed to the wrong child.

The consequence is not a lost message but a lost record: the wrong child deletes
a record the server never stored, while the first child's record is never
acknowledged and is retried forever.

The ack topic already identifies the node — `drugnode/<site>/<node>/ack` — but
the firmware subscribed to `drugnode/+/+/ack` and parsed only the payload.

**Fix.** The node is now parsed from the topic and threaded through the
acknowledgement callback. The pending table is keyed on `(node, seq)`, and an
acknowledgement that matches no pending entry and does not belong to the root's
own address is logged and dropped rather than acted on.

Verified against six topic forms, including malformed ones:

| Topic | Parsed |
|---|---|
| `drugnode/site-a/1/ack` | 1 |
| `drugnode/depot-north/255/ack` | 255 |
| `drugnode/site-a/ack` | rejected |
| `drugnode/site-a/x/ack` | rejected |

*Files:* `main/main.c`, `main/uplink_mqtt.c`, `main/include/uplink_mqtt.h`

---

## C13 — Poll interval contradicted the buffer arithmetic

`CONFIG_MODBUS_POLL_INTERVAL_MS` defaulted to **5000 ms**, one record every five
seconds. At 1 700 slots that is 8 500 s — **2.36 hours** of autonomy, not the
**28 hours** the report claimed:

```
1 700 × 5 s  =  8 500 s  = 2.36 h
1 700 × 60 s = 102 000 s = 28.3 h   <- what the report assumes
```

**Fix.** The default is now **60000 ms**, so one record per minute and the
28-hour figure holds. The Kconfig help text states the relationship and warns
that `STORE_CAPACITY` must move in step if the interval changes.

*Files:* `main/Kconfig.projbuild`

---

## C14 — Validity flags were recorded but never transmitted

Each record carries a validity bitmask, but the telemetry JSON published only
`node`, `seq`, `t`, `rh`, `dp` and `up`. A server reading that payload had no way
to distinguish a measured 0.00 °C from a field the instrument never returned.

**Fix.** The payload now carries `"fl"`: bit 0 temperature, bit 1 humidity,
bit 2 differential pressure. A clear bit means unknown, not zero.

Noted honestly: a successful Modbus poll returns the whole register block or an
exception, so all three bits are set today. The mask is a guard for future
partial reads rather than a condition that currently arises — the report says so
in Appendix B.

*Files:* `main/uplink_mqtt.c`, `r4.js` Appendix B

---

## C15–C22 — Second audit: storage, Modbus, MQTT and server

### C15 — Ring-buffer header was written but never read

`write_ring_header()` stored a magic number, head, tail and count at the start of
`ring.bin`, but recovery read the indices from NVS only. The header was dead
data, so an interrupted write left no independent cross-check.

**Fix.** Recovery now reads the header, validates the magic and the bounds, and
compares it with NVS. NVS is treated as authoritative because it is committed
last; a disagreement is logged and the header is rewritten to match.

### C16 — Flash and NVS write failures were ignored

`store_append()` returned `ESP_OK` even when `write_ring_header()` or
`persist_nvs_state()` failed, and `fflush()` was unchecked. A caller could be
told a record was safely queued when its index had never reached the medium.

**Fix.** `fflush` is checked; a failure returns `ESP_FAIL` before the indices
move, so the record is orphaned rather than half-committed. Header and NVS
failures are logged, and an NVS failure is returned to the caller.

### C17 — Sequence allocation could fail silently

`store_next_seq()` ignored both `nvs_set_u32` and `nvs_commit`. If the counter
did not persist, a reboot would reissue numbers that the server had already
seen — and it would discard the new records as duplicates while acknowledging
them as stored.

**Fix.** The signature is now `esp_err_t store_next_seq(uint32_t *out_seq)`. The
counter is committed before the number is returned; on failure the sample is
discarded with a log line rather than stored under a reusable identity.

### C18 — A rejected record could be deleted without being quarantined

If `fopen(QUARANTINE_PATH)` failed, the record was removed from the ring anyway.

**Fix.** The record is removed only after the quarantine write and close both
succeed; otherwise it is retained and `ESP_FAIL` is returned. Noted: the call
site currently always passes `quarantine = false`, so this path is unused today.

### C19 — No physical-range validation on measurements

Every parsed register was marked valid regardless of value, so an out-of-range
reading became a trusted record.

**Fix.** Temperature, humidity and differential pressure are checked against
configurable limits (`MODBUS_T_MIN_C100`, `MODBUS_T_MAX_C100`,
`MODBUS_DP_MIN_PA`, `MODBUS_DP_MAX_PA`) and only the fields that pass get their
validity bit set. Combined with C14, the server now sees which fields are
trustworthy.

### C20 — A fragmented UART reply was rejected, and TX completion was unchecked

A single `uart_read_bytes` is not obliged to return the whole frame, and the
result of `uart_wait_tx_done` was ignored.

**Fix.** The reply is accumulated until the expected length arrives or the
deadline passes, and a transmit timeout aborts the poll with `MODBUS_ERR_IO`.

### C21 — MQTT payload truncation and permissive verdict parsing

`snprintf` return was unchecked, and the acknowledgement was treated as positive
if the word `stored` appeared anywhere in the payload.

**Fix.** A truncated payload is refused rather than published. The verdict is now
read from the `"result"` key and must be exactly `stored` or `rejected`;
anything else is treated as rejected.

### C22 — Server durability, measurement time and API validation

- `PRAGMA synchronous=FULL` added. WAL defaults to `NORMAL`, which survives a
  process crash but not a power loss — and the acknowledgement is published only
  after that commit.
- The telemetry payload now carries `"now"`, the node's uptime at publication,
  so `measured_ms = arrival - (now - up)` actually runs. Previously the argument
  was never supplied and every record was stamped with its arrival time.
- `/api/mkt?node=hello` returned an unhandled 500; it now returns HTTP 400, and
  the node number is range-checked.

**Not fixed, and stated as such:** the API has no authentication (C-audit 4.3);
database migration recovery is not implemented (4.1); and the measurement-time
reconstruction remains wrong for records queued across a reboot, because
`uptime_ms` restarts at zero.

---

## C23–C32 — Third audit: tasks, mesh trust, identity and schema

### C23 — Task creation failures were ignored
`xTaskCreate` in `main.c` and `mesh_transport.c` returned a value nobody read.
Without the transmit task the queue never drains; without the receive task no
record or acknowledgement is ever processed. Both now check `pdPASS` and fail
initialisation.

### C24 — Mesh configuration strings could overflow
`memcpy` into `mcfg.router.ssid`, `.password` and `mesh_ap.password` used the
configured string length with no bound. Kconfig does not limit these, and the
mesh structures have fixed-size arrays. All three copies are now clamped with an
explicit error log.

### C25 — Mesh ID accepted non-hexadecimal characters
The parser checked the length but not the characters, and `strtoul` was called
with a NULL end pointer, so `77777777777G` silently became a different network
ID. Every character is now validated as hexadecimal before conversion.

### C26 — Acknowledgements were not authenticated
`esp_mesh_recv` supplies the sender's address, but the ack callback discarded it,
so any mesh participant could delete a record by replaying a sequence number.
The receive task now accepts an acknowledgement only when it comes from the
node's current parent.

### C27 — A record could be published with no route for its acknowledgement
`pending_put` logged a full table and returned, and the caller published anyway.
The server stored the record, the ack could not be routed, and the child retried
forever. `pending_put` now returns `bool` and the record is not published unless
its route was registered.

### C28 — Site ID could break the topic hierarchy
The site id is interpolated into `drugnode/<site>/<node>/<suffix>` and the server
splits on `/`. A site id containing `/`, `+` or `#` would change the depth or turn
the topic into a wildcard. Initialisation now rejects any character outside
letters, digits, `-` and `_`.

### C29 — Every node shared one storage profile
Telemetry carried no profile, so the server applied a single global default to
every node — a refrigerator and a room-temperature cabinet would be judged
against the same limits. Each node now sends its own `profile`, taken from the
new `CONFIG_DRUGNODE_PROFILE`, and the server already prefers the payload value
over its default.

### C30 — Malformed status messages could raise inside the ingest loop
`ingest_status` assumed a dictionary and called `int()` on fields without
protection. A payload of `{"state":"online","polls_ok":"invalid"}` would raise.
The handler now validates the type and every field, and dead-letters anything it
cannot parse.

### C31 — The binary record had no layout version
The 20-byte record had no version or magic, so a future layout change of the same
size would pass the CRC and be decoded under the wrong definition. The top two
bits of the flags byte are now reserved as a layout version, with the rule
written down: a layout change must bump it and the reader must reject versions it
does not know.

### C32 — The Modbus parser did not check its output pointer
`modbus_parse_reply` validated `frame` but not `out_regs`, so a NULL caller would
crash on a valid reply. Both are now checked.

**Not fixed:** database migration recovery (previous audit 4.1) and API
authentication (4.3). Both are stated in the report's limitations.

---

## C33–C36 — Deployment: the shipped server could not start

Found by reading `docker-compose.yml` against `mosquitto.conf`, not by any
firmware audit.

### C33 — The broker's password file and certificates do not exist

`mosquitto.conf` declares `allow_anonymous false` and a TLS listener on 8883
that requires `cafile`, `certfile` and `keyfile`. `docker-compose.yml` mounts
`./mosquitto/passwd` and `./mosquitto/certs`, and **neither exists in the
repository** — they cannot be committed, since one holds credentials and the
other a private key.

`docker compose up` therefore fails: mosquitto exits at start-up, and Docker
creates a *directory* named `passwd` where a file is expected, which then
survives and breaks every later attempt.

**Fix.** `server/mosquitto/setup.sh` generates both, idempotently, using
`mosquitto_passwd` inside the broker image and `openssl` for a private CA and a
server certificate with the broker's IP in its SAN. The README now says it must
be run first.

### C34 — A private CA could never be trusted by the node

The firmware validated the broker with `esp_crt_bundle_attach`, which checks
against the **public Mozilla root store**. A certificate from a private CA —
the only practical option on a LAN — would always be rejected, so the TLS path
could not work as shipped, even with valid certificates.

**Fix.** New `CONFIG_MQTT_CA_PEM`. When set, the firmware uses
`broker.verification.certificate` with that PEM and disables the bundle; when
empty it falls back to the bundle as before. `setup.sh` prints the path to the
CA and says what to do with it.

### C35 — The default password is in the repository

`ChangeMeMqttPass` appears in `docker-compose.yml`, `Kconfig.projbuild` and
`setup.sh`. It protects nothing.

**Not fixed** — a credential cannot be invented here. It is documented in the
README and in the script's closing message, and the report lists it under
limitations.

### C36 — Status payload truncation was unchecked

The telemetry path was hardened in C21, but `publish_status` still ignored the
`snprintf` return. Now checked, for consistency.

---

## C37 — A failed temperature sensor was judged "normal"

**Found by running the server, not by reading it.**

`ingest.py` began with `severity = "none"` and only changed it when
`t_c is not None`. A record with no temperature — the sensor did not answer, or
the validity bit was clear — was therefore stored with severity `none` and no
alarm. The system would have reported a perfectly compliant store while it was
blind.

This contradicts the report, which states the opposite position in Section 2.4:
*"a monitoring system that silently stops reporting is more dangerous than one
that reports a bad number"*.

**Fix.** An absent or invalid temperature is now `critical` with reason
`temperature_unavailable`, and an absent humidity is a `warning`. The validity
bitmask (`fl`) is honoured, so a value that is present but flagged invalid is
treated the same as a missing one.

Verified by running the pipeline:

```
node=1 seq=4  t= none C  severity=critical   alarm: temperature_unavailable
```

---

## What was verified, and what was not

**Verified by reading:**

- All eleven source files are brace- and parenthesis-balanced.
- The record layout, pin map, acknowledgement frame, CRC-16 check value and
  queue capacity agree with the report and with the companion firmware.
- Every `CONFIG_*` symbol used in code exists in `Kconfig.projbuild` and is
  defined unconditionally, so a child build compiles as well as a root build.
- `esp_timer` is already in `REQUIRES`, so the new `esp_timer_get_time()` call
  in `store.c` resolves.

**Verified by building (ESP-IDF 6.1.1, both configurations):**

- The partition table has been checked independently: every offset and size is
  4 kB-aligned, the app partition is 64 kB-aligned, no partitions overlap, and
  the table ends at 0x2D0000 (2.81 MB) inside a 4 MB flash.

- **Child configuration** (`CONFIG_MESH_IS_ROOT` clear): all five source files
  compile and link. The build reached `app_check_size`, which runs after
  linking, so there are no compile or link errors.
- **Root configuration** (`CONFIG_MESH_IS_ROOT` set): compiles and links. This
  is the configuration that exercises the 223 lines the child build skips —
  the MQTT client, the pending table and `on_server_ack`. It is the first time
  that code has been through a compiler.
- Together these cover every line of the firmware: nothing remains that has
  never been compiled.

**Verified by running (`server/tests/run_pipeline.py`):**

The server pipeline was executed end to end against a real SQLite database,
calling the same `IngestStore` methods the MQTT handler calls:

| Case | Result |
|---|---|
| In-band CCT reading (5.2 °C) | stored, severity none |
| Identical resend | `duplicate` — no second row |
| 25 °C in a 2–8 °C store | stored, `warning`, alarm raised |
| Node 2 sending its own seq 1 | stored separately — no identity collision |
| Unknown profile | `rejected`, dead-lettered |
| Missing temperature | stored, **critical**, alarm raised |
| Non-numeric sequence | `rejected`, dead-lettered |

Measurement-time reconstruction was also confirmed: records arrived 1000 ms and
500 ms after they were measured, and `measured_ms` reflects the earlier instant.

**Not verified:**

- Nothing has been **flashed**. No boot log, no SPIFFS mount, no mesh formed.
- The **Docker stack has not been started**; the broker certificate and password
  generation in `setup.sh` was syntax-checked but not executed.
- No byte has been exchanged with the **controller**. The Modbus code is
  verified on a host against the CRC check value and known-good frame layouts;
  it has never spoken to an instrument.
- Every behavioural claim therefore remains a design claim. What is now proven
  is narrower but real: the code is complete, self-consistent, and compiles.
- Nothing has been flashed, and no register has been read from a real
  controller.

---

## Build order

```bash
idf.py set-target esp32c6
idf.py menuconfig      # set site, node address, and MESH_IS_ROOT per board
idf.py build
idf.py -p COMx flash monitor
```

Build the **root** with `CONFIG_MESH_IS_ROOT=y` and every other board with it
off. The root is the only node that opens the MQTT connection.

To find the controller's register map on the bench, enable
`CONFIG_MODBUS_SCAN_MODE` and watch the log: it reads registers 0–63 in blocks
of eight.
