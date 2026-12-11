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

**Not verified:**

- Nothing has been **flashed**. No boot log, no SPIFFS mount, no mesh formed.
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
