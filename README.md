# BluetoothBikeSensorServer Library

[![License](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

**Version**: 3.3.5
**Platform**: ESP32 (Arduino Core 3.x)
**Author**: Martin Lihs  
**Last Updated**: 2026-11-29

> **3.0 is a new major version.** The 2.x functions (`BluetoothBikeSensorServer*`, `BikeSensorServer*`), `BLETelemetry` and `HomewindBleIdentity` are gone; there is no compatibility layer. See [CHANGELOG.md](CHANGELOG.md) for the full list.

---

## Overview

BluetoothBikeSensorServer connects an ESP32 to BLE fitness sensors (Heart Rate `0x180D`, Speed/Cadence `0x1816`, Cycling Power `0x1818`) and relays their measurements to centrals (Zwift, Garmin, phone apps) through a local GATT server.

- One application task: NimBLE callbacks only queue events; `BikeSensor::update()` runs the state machines and calls your callbacks.
- No `delay()` in the library, non-blocking connects, no heap churn while scanning.
- MAC mode (a 5 s sleep scan every 30 s until the MAC is seen; after a drop one direct attempt first) or NAME mode (10 s scan windows until the name is seen).
- Discovery with name, MAC, address type and advertised types.
- HR, CSC cadence and Power (watts, cadence, pedal balance, energy) as callbacks and getters; cadence from the power meter while no CSC sensor is connected.
- On HR disconnect (3.2.2): one 0 bpm notify to centrals (e.g. Zwift); the heart-rate callback is not called with a synthetic 0.
- One-way `quiesce()` for OTA and maintenance.

## Requirements

- ESP32 with BLE (built for ESP32 and ESP32-S3, hardware-tested on the ESP32-S3), arduino-esp32 core 3.3.x.
- [NimBLE-Arduino](https://github.com/h2zero/NimBLE-Arduino) **2.5.0 or newer** (2.5.2 tested).
  Known issue: NimBLE-Arduino 2.3.0–2.5.2 index a `BLE_MAX_CONNECTIONS + 1` array with the controller's connection handle; on the ESP32-S3 a central (relay client) can get a larger handle, which corrupts host memory and crashes on disconnect. Use a NimBLE-Arduino with the fix (per-connection flag, as in upstream esp-nimble) or a patched copy like Homewind's `NimBLE-Arduino` workspace copy (`PATCHES.md`).
- Extended advertising (`CONFIG_BT_NIMBLE_EXT_ADV`) must be off (`#error` otherwise).

Install into your Arduino `libraries` folder and include one header:

```cpp
#include <BikeSensor.h>
```

## Quick start

```cpp
#include <BikeSensor.h>

namespace bs = BikeSensor;

void onHeartRate(uint16_t bpm) { Serial.printf("HR %u\n", bpm); }

void setup() {
  Serial.begin(115200);
  if (!bs::begin("homewind", bs::typeBit(bs::SensorType::HEART_RATE), bs::Mode::MAC)) {
    Serial.println("begin() failed");
    return;
  }
  bs::setHeartRateCallback(onHeartRate);
  bs::addByMac(bs::SensorType::HEART_RATE, "f0:13:c3:ee:56:97", 0, "HR");
}

void loop() {
  bs::update();   // every loop pass
}
```

`begin()` initializes NimBLE (unless it is already up), creates one client per compiled sensor type and the relay server. Advertising starts on the next `update()` with the name `"<prefix>-<chip id>"`. The chip id is eFuse MAC bytes 2–5 in MAC order (bytes 0–2 are the Espressif OUI), e.g. `80:b5:4e:f3:35:60` → `homewind-4ef33560`.

## Examples

| Example | Shows |
|---|---|
| `Basic_MAC` | one HR sensor by MAC, lifecycle events, status |
| `Basic_Name` | one HR sensor by name |
| `Discovery` | periodic discovery, prints name / MAC / address type |
| `Telemetry` | HR + CSC by MAC, `stats()`, heap and `update()` timing |
| `Relay_WebServer` | HR + CSC relay plus a WebSocket page (ESPAsyncWebServer, AsyncTCP) |
| `Power` | power meter by name; ships `build_opt.h` with `-DBBS_COMPILE_POWER=1` |
| `NimBLEHeapTest` | heap cost of NimBLE, the library and one connection |
| `Trainer` | trainer mirror setup and status over Serial; ships `build_opt.h` with `-DBBS_COMPILE_TRAINER=1` |

## API

All functions live in `namespace BikeSensor` (`src/BikeSensor.h`).

### Threading

Call `update()` and every mutating function from one task, normally `loop()`. Getters marked *any task* in the header (`info`, `connected`, `discovering`, `discovered*`, `last*`, `scanning`, `advertising`, `centralCount`, `serverName`) copy under a lock and may run from other tasks. `quiesced()` and `stats()` belong to the `update()` task. Never call the library from AsyncTCP or other web callbacks; set a flag and act in `loop()` (see `Relay_WebServer`). Callbacks run inside `update()`; never call `end()` from one.

### Lifecycle

| Function | Notes |
|---|---|
| `bool initStack(const char* deviceName)` | Optional two-phase start: NimBLE only. |
| `bool begin(const char* deviceName, uint8_t typeMask, Mode mode)` | Check the result. Starts the relay server. False while already begun, after an `end()` that returned false, or if the name and service UUIDs do not fit the advertising data. |
| `void update()` | Call on every loop pass. |
| `bool end()` | Quiesces, disconnects every link, deinitializes NimBLE. False means not torn down: reboot. |

Before a successful `begin()` (and after a successful `end()`), `update()`, `addByName()`, `addByMac()`, `remove()`, `startDiscovery()`, `stopDiscovery()` are ignored and return false; `end()` returns true. `pause()`, `resume()` and `quiesce()` are not blocked: `pause()` before `begin()` also stops advertising the application started itself, and `quiesce()` before `begin()` makes `begin()` fail until reboot. `typeMask` is built with `typeBit()`: `HEART_RATE` 0x01, `SPEED_CADENCE` 0x02, `POWER` 0x04. Types that are not compiled are ignored. Changing types or mode needs `end()` + `begin()`.

`deviceName` is the name prefix only when `begin()` (or `initStack()`) initializes NimBLE; if NimBLE is already up, `begin()` ignores it and keeps the current prefix (call `setNamePrefix()` before `begin()` in that case). When `begin()` does initialize NimBLE, its `deviceName` replaces a prefix set earlier with `setNamePrefix()`.

### Sensors

| Function | Notes |
|---|---|
| `bool addByMac(SensorType, const char* mac, int8_t addrType, const char* name = nullptr, bool nameFallback = false)` | MAC mode. `mac` = `xx:xx:xx:xx:xx:xx`; `addrType` 0 public, 1 random, -1 auto. `nameFallback` (3.1): see below. |
| `bool addByName(SensorType, const char* name)` | NAME mode. Exact, case-sensitive match. |
| `bool remove(SensorType)` | From every state; a live link is disconnected first. True once the slot is empty or on its way there. |
| `bool connected(SensorType)` | Subscribed: between `SENSOR_CONNECTED` and `SENSOR_DISCONNECTED`. |
| `bool info(SensorType, SensorInfo&)` | Name, MAC, address type, state, battery, last disconnect reason, `encrypted`, `providesCadence`; for diagnostics `failCount`, `nameFallback`, `capWait`, `capReason`. False only for a type that is not compiled. |

`addBy*` returns false for a type outside the `begin()` mask, in the other mode, under quiesce, for an empty name, or when **another** type already holds the same MAC (or, in NAME mode, the same name). Identical names for different types are rejected on purpose. Calling `addBy*` again for the same type replaces the identity and reconnects. In NAME mode, avoid a name that equals another sensor's shortened advertised name: the slot that resolves first keeps that address until `remove()` or a replace.

Name fallback (3.1): some sensors with a random address (for example the Garmin Cadence Sensor 2) pick a new one after deep sleep. With `nameFallback = true`, a random address (`addrType` 1, or -1 that detects random) and a non-empty `name`, the waiting slot also accepts a scan report (advertising or scan response) with exactly that name from any address, takes over its address and connects; `info().mac` shows the new address, so the application can store it. A report that lists 16-bit service UUIDs must list the slot's service. A report from the configured MAC still wins, and an address held by another slot is ignored. While such a slot waits, its sleep scans run without the controller's duplicate filter (like NAME windows), so a name sent only in the scan response is seen; every advertising report then reaches the scan callback. Otherwise the flag is ignored and `addByMac()` behaves as in 3.0.

> The fallback trusts the exact name. Use it only for names that identify one device, such as names with a serial number (`CAD-BLE0446949`); with a generic name a nearby sensor of the same model can be taken over.

Battery and `encrypted` are only known while the sensor is connected. One device cannot fill two slots: a power meter that also advertises CSC delivers cadence through the Power slot (below).

### Discovery

| Function | Notes |
|---|---|
| `bool startDiscovery(uint8_t typeMask, uint32_t durationMs = 15000)` | False under quiesce, while a discovery is open, or for a duration of 0 or ≥ `INT32_MAX − BBS_SCAN_END_GRACE_MS`. Waits for a running connect; no connect starts until it ends. |
| `void stopDiscovery()` | Finishes with `FinishReason::MANUAL`; results are kept. |
| `bool discovering()` | True until `DISCOVERY_DONE`. |
| `uint8_t discoveredCount()`, `bool discovered(uint8_t i, DiscoveredSensor&)` | Table of the last finished discovery: named sensors first (sorted by name), unnamed last with an empty name. At most `BBS_MAX_DISCOVERED` (16). |

Discovery also works while the server is paused.

### Measurements

| Function | Notes |
|---|---|
| `setHeartRateCallback(void (*)(uint16_t bpm))` | Every HR packet from the sensor (no synthetic 0 on disconnect). |
| `setCadenceCallback(void (*)(uint16_t rpm))` | Packets that report a cadence, plus one 0 when the cadence stops (cadence source below). |
| `setPowerCallback(void (*)(const PowerSample&))` | Every valid CPS packet (needs `BBS_COMPILE_POWER=1`). |
| `bool lastHeartRate(uint16_t&, uint32_t& ageMs)`, `bool lastCadence(...)`, `bool lastPower(PowerSample&, uint32_t& ageMs)` | False while the sensor is not connected or has not delivered yet. `ageMs` = age of the packet that produced the value. |

CSC speed is not reported (raw CSC packets are still relayed). `PowerSample`: `watts`, `cadence` (0 when stale: no crank event for `BBS_POWER_STALE_MS`, 3 s), `hasCadence`, `balance` (½ %, 0xFF = none), `balanceIsLeft`, `energyKJ`/`hasEnergy`, raw `flags`.

**Cadence source** (3.2.1). A connected CSC sensor (`connected(SPEED_CADENCE)`) is the cadence source. Otherwise a connected power meter is (`info(POWER).providesCadence` is then true). Otherwise there is none. The source changes as soon as the CSC sensor connects or disconnects (for example when it sleeps): from the power meter to the CSC sensor without a 0 in between (`lastCadence()` is false until the CSC sensor's second crank packet), back to the power meter with its current cadence. After a non-zero value the cadence callback reports one 0 when the cadence stops: the CSC sensor reports its own 0s; otherwise when the power meter is the source and sent no crank event for `BBS_POWER_STALE_MS`, or the source is none. So a CSC sensor whose last value was non-zero also gets one 0 when it disconnects, unless the power meter takes over with fresh crank data. While the CSC sensor is the source, the relayed Cycling Power Measurement is sent without its crank revolution data (flag bit 5 and its 4 bytes; all other bytes unchanged; a malformed packet is relayed as received), so a central such as Zwift sees one cadence; otherwise it is relayed as received, crank data included. The local CP Feature keeps the meter's value. Nothing is synthesized onto the local CSC service.

Pairing: with a CSC sensor set up, pair the app's cadence to the relay's CSC service. The power service carries cadence only while the CSC sensor is not connected.

### Events

`setEventCallback(void (*)(const EventInfo&))` reports:

| Event | Fields |
|---|---|
| `SENSOR_FOUND` | scan found the configured sensor |
| `SENSOR_CONNECTED` / `SENSOR_DISCONNECTED` | subscribed / link ended; `reason` = NimBLE disconnect reason (0 if the library found the link gone). On HR disconnect the relay also notifies centrals once with 0 bpm so apps do not keep the last value. |
| `SENSOR_FAILED` | attempt failed, backoff 1 s → 30 s; `reason` 0, or the NimBLE host return code `6`, `0x207` or `0x209` of a capacity wait (below) — not a disconnect reason |
| `DATA` | a parsed packet from a sensor |
| `DISCOVERY_DONE` | `count`, `generation`, `reason` = `FinishReason` |
| `CENTRAL_CONNECTED` / `CENTRAL_DISCONNECTED` | `count` = centrals now; `reason` on disconnect |
| `CENTRAL_SUBSCRIBED` / `CENTRAL_UNSUBSCRIBED` | `sensorType` of the local characteristic |
| `HOST_RESET` | NimBLE host reset; slots recover on their own |

`disconnectReasonString(int)` names NimBLE's HCI reasons (`0x200` + HCI code, e.g. `0x213` "Remote User Terminated"); other non-zero codes give "Unknown Reason". Use it only for `SENSOR_DISCONNECTED`/`CENTRAL_DISCONNECTED`/`TRAINER_DISCONNECTED` reasons and `info().lastDisconnectReason` (`TRAINER_DISCONNECTED` gives 0 when the library ended the link itself).

### Relay server and advertising

| Function | Notes |
|---|---|
| `bool advertising()` | NimBLE advertising is active. |
| `void pause()` / `void resume()` | Advertising only; scans, connects and discovery go on. |
| `void setNamePrefix(const char*)` + `bool refreshAdvertising()` | New prefix (lowercase, `[a-z0-9-]`), applied by the refresh. |
| `void setAdvertisedTypes(uint8_t typeMask)` + `bool refreshAdvertising()` | 3.2: service UUIDs to advertise, cut to the `begin()` mask; `0` = name only; default all. Applied by the refresh (or the next `begin()`), kept across `end()` + `begin()`. |
| `void serverName(char* out, size_t len)` | `"<prefix>-<chip id>"`, chip id = MAC bytes 2–5. |
| `uint8_t centralCount()` | Connected centrals. |

The server has one service per type in the `begin()` mask: HR `0x2A37`; CSC `0x2A5B` + Feature `0x2A5C`; CPS `0x2A63` + Feature `0x2A65` + Sensor Location `0x2A5D`. Advertising carries the flags, the name and the service UUIDs in 31 bytes, so the prefix may be at most 13 bytes with one advertised type, 11 with two, 9 with three, 17 with none (`"homewind"` fits). If it does not fit, `refreshAdvertising()` returns false and the old name and UUIDs stay on air, while `serverName()` already returns the new one.

`setAdvertisedTypes()` changes only the advertised UUID list: every service of the `begin()` mask stays registered and relays, so a central that connects by address or already knows the device still finds it. Use it to advertise only the types that have a sensor (apps such as Zwift offer the device as a source for each advertised service). `refreshAdvertising()` starts advertising at once if it is desired (not paused) and no start backoff holds it, also before the first `update()` after `begin()`; otherwise advertising follows from the next `update()` on. While paused it applies the new data and advertising stays off until `resume()`; a central that is scanning may only see the change after it scans again.

- CSC Feature and CP Feature/Location take the sensor's values after it connects, without the bits that need a control point; CSC keeps bit 0 (wheel data) because raw packets are relayed although there is no SC Control Point. A central that read Feature before the sensor connected keeps the old value until it reads again.
- The library does not pair, bond or manage bonds. NimBLE pairs on demand (Just Works, no bonding) when a sensor requires encryption; such a sensor pairs again on every connect.

### Pause, quiesce, maintenance

`quiesce()` stops advertising, discovery, scans and connects and is one-way until `end()` + `begin()` (or reboot). `update()` must keep running; `quiesced()` turns true once nothing is in flight. Connected sensors may remain; remove them afterwards if needed.

### Trainer mirror (`BBS_COMPILE_TRAINER=1`)

The relay copies a smart trainer's GATT once (setup) and serves that copy, so an app connects to the relay as if it were the trainer while the relay keeps its own trainer link and its HR service.

| Function | Notes |
|---|---|
| `void setTrainerMirror(bool on)` | Before `begin()`. With a stored table the server gets the mirrored services instead of the local CSC and Power services (HR stays) and a static random address derived from the table's structure hash. |
| `bool trainerSetup(const char* mac)` | After `begin()`. A 5 s discovery for the trainer's advertising and address type (also ends with `DISCOVERY_DONE`), then connect with advertising off, discover, read and check; `TRAINER_SETUP_DONE` carries a `TrainerCheck` in `reason`, and only `OK` stores the table in NVS (`bbs`/`trn_gatt`). The mirror uses it after `end()` + `begin()` or a reboot. A running mirror stops for the setup; a failed setup resumes it. |
| `bool trainerForget()` | After `begin()` (also a failed one). Erases the stored table. |
| `void trainerInfo(TrainerInfo&)` | State, MACs, hash, counts, MTUs and relay counters. |
| `void trainerReadAlong(uint16_t uuid16, bool on)` + `setTrainerDataCallback(...)` | Subscribes the trainer's notify/indicate characteristics with that UUID for the callback (called inside `update()`), with or without an app. `begin()` turns it on for `0x2A63` when the mirror is on. |
| `bool trainerPower(PowerSample&, uint32_t& ageMs)` + `setTrainerPowerCallback(void (*)(const PowerSample&))` | The trainer's Cycling Power Measurement (`0x2A63` read-along), decoded and stale-checked like `lastPower()`. False until a sample arrived on the ready link; cleared when the link drops. Any task. The callback runs inside `update()` on each sample. |
| `bool trainerInPsram()` | The mirror runtime lies in PSRAM (diagnostics). |

All other trainer functions belong to the `update()` task, like `stats()`.

- The trainer's crank data is the lowest-priority cadence source: CSC sensor, then power meter, then the trainer while its link is ready. `lastCadence()` and the cadence callback (including the one 0 after `BBS_POWER_STALE_MS` without a crank event) work as for the power meter.

- The mirror advertises only while the trainer link is ready and no app is connected; losing the trainer disconnects the app. One app at a time.
- Advertising: flags, the trainer's service data and appearance, and its first 128-bit service if it fits; the scan response holds the 16-bit service list (without `0x180A`/`0x180F`; FTMS `0x1826` first, HR `0x180D` last) and the name. What does not fit 31 bytes is cut: the list first (sent as incomplete, AD type 0x02), a name over 29 bytes is shortened (0x08).
- Reconnects back off from 1 s up to 30 s; after a failed connect, a scan report of the trainer brings the next attempt forward to 1 s (not after a failed discovery or check).
- Not mirrored: GAP `0x1800`, GATT `0x1801`, DFU services and the trainer's HR `0x180D`. Services without characteristics are dropped unless the trainer lists them (service UUIDs or 16-bit service data); if the setup scan caught no scan response, none are dropped. A kept empty service, a notify/indicate characteristic without CCCD or a missing advertised service fails the setup check.
- App writes and subscriptions reach the trainer in order (a subscription before any later write), with the trainer's write type; a failed CCCD write is retried. Values are capped at 104 bytes (`BBS_TRAINER_VALUE_MAX`, the NEO's MTU 107 − 3; its ~70-byte FC82 device-info indication passes whole). Changing the cap changes the stored table's layout: an older table is rejected at `begin()` (no mirror) and the setup must run again. Indications to the app are queued (8) with one outstanding. An app's read gets the value read when the trainer link became ready (or the app's own last write), not a fresh read from the trainer.
- If `update()` stalls, trainer notifications are dropped (counted in `dropped`) before any control event: 8 of the 48 queue slots are kept for writes, subscriptions, link events and trainer indications (NimBLE has confirmed those to the trainer already); a trainer indication that finds even those full is dropped and not resent. If a control event is still lost, the links are checked first, then the trainer link is rebuilt and every app is disconnected.
- While the mirror is active, `NimBLEDevice::setMTU(247)` is set for all links until reboot. With the flag on, static RAM grows by about 19.9 KB (Trainer vs. Basic_MAC); include that in heap checks.
- After a NimBLE host reset, NimBLE briefly advertises with its own random address until the next `update()` sets the mirror's address again (milliseconds; accepted).
- `TRAINER_CONNECTED` with `reason` 1 (reported once, no `TRAINER_DISCONNECTED` follows) means the trainer's GATT no longer matches the stored table (state `CHANGED`, not advertised, retried every 30 s); run the setup again.

### Stats

`stats()` returns counters: connects, connect fails, disconnects, notifies (truncated, malformed), dropped events/notifies/matches, scans started/failed, discovery timeouts, GATT budget aborts, host resets, cancel safety exits, advertising enforced.

## Connection limits

NimBLE's default `CONFIG_BT_NIMBLE_MAX_CONNECTIONS` is 3, shared by sensors and centrals:

- Two sensors leave one central. A further connect fails.
- Three sensors (HR + CSC + Power) leave no central. On a classic ESP32 `-DCONFIG_BT_NIMBLE_MAX_CONNECTIONS=4` helps (more RAM). On the ESP32-S3 the core's prebuilt `sdkconfig.h` sets it to 3 after the `-D` flags, so the flag has no effect there (see below).

### ESP32-S3: more than three links

The prebuilt ESP32-S3 core gives 3 host links (controller `ble_max_act` 5). HR + CSC + one central works. For more links, put this `sdkconfig.h` into the sketch folder:

```cpp
#pragma once
#include_next <sdkconfig.h>
#undef CONFIG_BT_NIMBLE_MAX_CONNECTIONS
#define CONFIG_BT_NIMBLE_MAX_CONNECTIONS 8
```

- Hardware-tested on the ESP32-S3 with 8 (controller `ble_max_act` 10) and with 6 (`ble_max_act` 8). With 4 links connected the free heap was about 233 KB.
- arduino-cli puts the sketch folder first in the include path (core 3.3.12 verbose build log: `-I<sketch folder>` before the core's `include` folders, for sketch, library and core sources). The value applies to the whole build of the sketch, not only to this library.
- Every configured link costs NimBLE host and controller memory. Use the smallest value you need.

A sensor connect refused for lack of controller or host resources (`6`, `0x207`, `0x209`) is not counted as the sensor's fault: the slot waits without backoff or scanning until a sensor link or central goes away, at the latest after `BBS_CAPACITY_RETRY_MS` (60 s). `SENSOR_FAILED` then carries the code in `reason`, once per code. A `0x207` while advertising runs is retried once with advertising stopped (at most about 7 s).

## Compile-time options

Set with `-D` (e.g. a sketch `build_opt.h` on core 3.x, which also reaches library sources):

| Macro | Default |
|---|---|
| `BBS_COMPILE_HEART_RATE`, `BBS_COMPILE_CSC`, `BBS_COMPILE_POWER` | 1, 1, 0 |
| `BBS_MAX_DISCOVERED` | 16 |
| `BBS_CONNECT_TIMEOUT_MS` | 5000 |
| `BBS_GATT_BUDGET_MS` | 8000 (worst-case `update()` stall after a connect) |
| `BBS_SLEEP_SCAN_DURATION_MS` / `BBS_SLEEP_SCAN_INTERVAL_MS` | 5000 / 30000 |
| `BBS_NAME_SCAN_WINDOW_MS` | 10000 |
| `BBS_POWER_STALE_MS` | 3000 |
| `BBS_SCAN_END_GRACE_MS` | 3000 |
| `BBS_CAPACITY_RETRY_MS` | 60000 |
| `BBS_EVENT_QUEUE_DEPTH`, `BBS_NOTIFY_MAX_LEN` | 24, 36 |
| `BBS_COMPILE_TRAINER` | 0 (trainer mirror, see above) |
| `BBS_TRAINER_VALUE_MAX`, `BBS_TRAINER_MAX_SERVICES`, `BBS_TRAINER_MAX_CHRS` | 104, 12, 40 |
| `BBS_TRAINER_PSRAM` | 0; 1 puts the mirror runtime (~19.5 KB) in PSRAM if the heap has it, else internal RAM |

## Host tests

From the library folder (silent on success): `for tr in 0 1; do for p in 0 1; do for t in codec_test event_queue_test slot_machine_test trainer_test; do c++ -std=c++17 -Wall -Wextra -Werror -pthread -DBBS_COMPILE_POWER=$p -DBBS_COMPILE_TRAINER=$tr -Isrc/internal tests/$t.cpp -o /tmp/$t && /tmp/$t || echo "FAIL $t $p $tr"; done; done; done`

On macOS, if linking fails with a `tapi` error, set `SDKROOT` to an installed SDK first (e.g. `export SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk`).

## License

MIT License – see [LICENSE](LICENSE).
