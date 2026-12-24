# ESP-NOW node firmware (ESP8266)

> Українською: [uk/ESPNOW-NODE.md](uk/ESPNOW-NODE.md)

The [`esp8266nowretransmit/`](../esp8266nowretransmit/) folder is a separate sketch for the **ESP8266** (not
the ESP32). It is the firmware of the wireless nodes the controller polls over ESP-NOW: a room thermostat
(DS18B20 + relay) and an event sensor (`VER3`, `door`). The same node can forward other nodes' packets —
hence the name `retransmit`.

The controller side of the protocol is described in [`ESPNOW-PROTOCOL.md`](ESPNOW-PROTOCOL.md); this document
covers what the node itself does.

> Verified by building: `esp8266:esp8266@3.1.2`, board `generic`, the `OneWire` library. Flashing over UART —
> [`tools/esp8266/README.md`](../tools/esp8266/README.md).

---

## 1. Files

| File | Purpose |
|---|---|
| `esp8266nowretransmit.ino` | `setup()` / `loop()` |
| `config.h` | Board variant (`VER1` / `VER3`), pins, timings, `DEBUG_NOW` |
| `esp_now_manager.cpp/.h` | Packet format, receiving, sending, forwarding |
| `EspNowCrypto.cpp/.h` | XOR encryption, nonce, CRC16 — **byte for byte the same file as in `controller_s3/`** |
| `provision.cpp/.h` | Config in EEPROM, provisioning button, key generation |
| `ds.cpp/.h` | Non-blocking DS18B20 reading |
| `io.cpp/.h` | Relay, self-power control, door contact |

`EspNowPacketV3`, `HelloPacket`, `MsgType` are duplicated from `controller_s3/espnow_manager.h` — the structures must
match byte for byte; there is no shared header.

---

## 2. Board variants (`config.h`)

Exactly one `#define` must be enabled.

| | `VER1` — thermostat | `VER3` — door sensor | `SOLAR` — outdoor (ESP-01) |
|---|---|---|---|
| `DEVICE_TYPE` (sent in HELLO) | 2 | 0 | 0 |
| Relay `RELAY_PIN` | GPIO 2 | GPIO 2 | — |
| Provisioning button | GPIO 0 | GPIO 16 | GPIO 0 (= SDA), only for 8 s after power-on |
| DS18B20 `DS_PIN` | GPIO 3 (RX) | GPIO 13 | — |
| I²C (AHT10, INA226) | — | — | SDA GPIO 0, SCL GPIO 2 |
| `POWER_PIN` (DONE of TPL5110) | — | GPIO 12 | — |
| `CONTACT_PIN` (contact / shock) | — | GPIO 14 | — |

`VER3` is enabled in the repository. The sensor kind is set by `SENSOR_KIND` in `config.h`: `SENSOR_DOOR`
sends the contact state (1 — closed), `SENSOR_SHOCK` ("the cat") always sends `value = 1`. Reading the kind
from R36/R37 (SDA/SCL) is not implemented yet.

`SENSOR_LEAK` (`-DSENSOR_KIND=3`, image variant `leak`, device type 4 "Leak sensor"): an XKC-Y26-NPN on J3,
U1 in timer mode (R34, R1 47 k ≈ 6 min). On each wake-up the node powers the sensor (SENS_EN), waits 800 ms,
reads GPIO13 five times and sends `val0` = 1 if most reads are LOW, `val1` = battery. What LOW means depends on
the XKC-Y26 output mode: on the installed sensor (node 215) `val0` = 1 is dry and 0 is water. It keeps no state
between wake-ups: how long the water runs is counted by the controller (the "Device run time" app, e.g. 60 min).

`SENSOR_KEYS` (`-DSENSOR_KIND=4`, image variant `keys`, device type 5 "Key holder", since 1.0.21): board revision G,
four hooks on J4 — GPIO4, GPIO5, GPIO14, GPIO13; a key on its hook shorts the line to GND. U1 runs as a timer (R34,
R1 124 k ≈ 1 h) and U6 74LVC86 also wakes the module on any hook change. Before the radio starts the node switches
SENS_EN on (R17 is GPIO13's pull-up), reads the four pins through the diodes with `INPUT_PULLUP` five times and sends
`val0` = bits "key on hook" (bit 0 — K1), `val1` = battery, `val2` = 15 (slots 1–4 always in use); `CMD_KEY_FREE` is
not needed. The type is not read from R36/R37 — SDA/SCL are hooks here. `KEYS_SOURCE=KEYS_DS18B20`
(`-DKEYS_SOURCE=2`) builds the spare variant: a DS18B20 per hook on J3 whose DQ the hook switch breaks; ROMs live
in 8 EEPROM slots (after the node config, `EEPROM_SIZE` 132), a new ROM takes the first free slot (no room —
`val2` + 256), and after the event ACK the node waits 200 ms for `CMD_KEY_FREE` (4) and clears those slots.
On the S3 controller (2.1.5) a key holder gets a 1 h poll interval (values expire after 3 h) and variant `keys`
for OTA.

- **The thermostat** is always on: it measures the temperature, answers `MSG_POLL`, executes `MSG_CMD`.
- **The event sensor** (board `hardware/espnow-sensor-spx`, revision E) lives for a fraction of a second:
  power is switched on by U1 TPL5110 on a contact edge, `POWER_PIN` is high-impedance before `setup()` (R38
  holds it LOW). The very first thing `setup()` does is set `POWER_PIN` = HIGH: through D3 it holds EN by
  itself, so power no longer depends on when U1's pulse ends. The node sends `MSG_STATE` with an
  acknowledgement request and repeats it with a 20–40 ms pause until the controller answers `MSG_EVENT_ACK`,
  but no longer than `EVENT_ACK_WINDOW` = 1 s (`ESPNOW-PROTOCOL.md`, section 4a); after the ACK it waits
  another 30 ms for an OTA/INFO command. Then it turns the radio off, since 1.0.12 waits another
  `POWER_SETTLE_MS` = 300 ms, and pulses DONE on `POWER_PIN` (an edge LOW→HIGH, then LOW again) every 50 ms
  until power is gone: LOW releases EN. The pause prevents a self-restart: in the cold and with a low battery
  the battery voltage jumps back sharply after the transmission, the gates of Q2/Q6 lag, C12 holds
  DELAY/M_DRV, and at that moment U1 would take DONE together with a "manual power-on" (the datasheet does
  not promise that DONE is ignored while M_DRV is high). A node without a config waits 3 s for the
  provisioning button; while the button is pressed the node does not switch off. Polling it is pointless —
  it sends `MSG_STATE` by itself.
- **Loop protection (1.0.12).** The `POWER_OFF_MAGIC` mark in RTC memory survives only a short power loss,
  so a start with it is a quick restart after the node's own switch-off. `quickWakeCheck()` counts them; on
  the `QUICK_WAKE_LIMIT` = 5th in a row the node does not turn the radio on and cuts power at once (the
  provisioning button is the exception). A longer power loss resets the counter. This happened once with a
  node restarting about once a second for an hour and a half.
- **Battery (1.0.12).** `fvalue[1]` (`val1`) is the battery voltage, V: ADC through the R24/R25 divider
  (`BATTERY_ADC_RATIO` = 1220/220, `ADC_TOUT`); before 1.0.12 it was `ESP.getVcc()` — 3.3 V after the
  regulator, which said nothing about the battery. On a board with the divider fed from EN (revision E) it
  draws no current at rest; on older ones it is fed from `Power` (~3.7 µA all the time). Without the divider
  `val1` ≈ 0.

- **The outdoor sensor** (`SOLAR`, `solar.cpp`, since 1.0.8) is always on. An AHT10 gives temperature and
  humidity, an INA226 — the current of a small reference panel ("the sun sensor"). STATE is sent on a poll
  and every 5 minutes: val0 — temperature, val1 — humidity, val2 — current in mA. On errors the node recovers
  the bus (up to 9 SCL clocks) and re-initialises the sensors. The button shares GPIO0 with SDA, so it is only
  read during the first `PROVISION_WINDOW` = 8 s after power-on, before I²C starts (BUG-32). Provisioning:
  power the node on and hold the button within 8 s. Do not hold GPIO0 low while applying power — the ESP8266
  would boot into flashing mode.

`DS_DEFINED` is declared in `ds.h` unconditionally, so the DS18B20 state machine also runs on the door sensor
(it is disabled for `SOLAR`).

---

## 3. Life cycle

```
setup():  Serial → button → [not VER3: delay(1000)] → relay
          → WiFi STA + disconnect → loadConfig() (EEPROM) → esp_now_start()
loop():   provisionMode() → hangleAction() → hangleDsSensor()
          → [VER3: sendEvent(getEventState()); power_off()]
VER3:     the first line of setup() — POWER_PIN = HIGH (hold power)
```

- `esp_now_start()` hard-sets **channel 1** (`ESPNOW_CHANNEL`), role `SLAVE`, the only peer is the broadcast
  `FF:FF:FF:FF:FF:FF`. The controller, on the other hand, works on its Wi-Fi network's channel, so the link
  works only when the router is on channel 1.
- **Everything the node transmits goes as a broadcast.** It receives unicast to its own MAC and broadcast.
- The `onReceive()` callback does not execute its own commands — it only sets `action` (`SEND_STATE` /
  `RUN_COMMAND`), and `hangleAction()` in `loop()` does the work. There is one slot: a second packet before
  the first is handled overwrites it. Forwarding, on the contrary, is sent straight from the callback.
- While there is no config (`noconfig`), the node does not answer and sends no events.

### Config in EEPROM

```c
struct DeviceConfig { uint8_t nodeId; uint8_t lmk[16]; uint8_t valid; };  // valid == 0xA5
```

Address 0, `EEPROM.begin(64)`.

### Provisioning

Holding the button for more than 2 s: a **new** LMK is generated, `nodeId = (chipId % 254) + 1`, then every
2 s (while the button is held) a `HelloPacket` with the new key is sent. Released — provisioning stops.

Since 1.0.8 the new key first lives only in RAM, and the node keeps working with the old one. The key goes to
EEPROM when the node first decrypts a controller packet with it (usually the first poll after provisioning is
approved). An accidental press or a stuck I²C bus no longer cuts the node off (BUG-32). A node without a
config saves the key at once.

- The LMK in `HelloPacket` is sent **in the clear** — provision close to the controller and quickly.
- Every long press changes the key; the controller picks it up through `tryUpdateLmk()` if the provisioning
  window is open at that moment.
- `nodeId` is derived from the chip ID modulo 254 — two nodes may get the same one.
- The node does not handle `MSG_HELLO_ACK`.

---

## 4. Receiving a packet (`onReceive`)

The order of checks for a packet of length `sizeof(EspNowPacketV3)` with `version == 3`:

1. `nonce` equals `lastNonce` → drop. `lastNonce` is the nonce of the last packet on air: received **or our
   own sent one** (so the node ignores its own packet returned by a repeater). Only one is remembered; it is
   updated before the CRC check.
2. CRC16 does not match → drop.
3. `pkt.nodeId != cfg.nodeId` → not for us. If it is the answer of a node we have just forwarded to — forward
   it back (section 5), otherwise drop.
4. `lastSeq = pkt.seq`.
5. `pkt.targetId != 0` and `pkt.targetId != pkt.nodeId` → **forwarding** (section 5), done.
6. Decrypt with our own LMK, check `signature == 0xBEEF`.
7. By type:
   - `MSG_CMD` + `CMD_RELAY_SET`: `relayState = (value == 1)`, action `RUN_COMMAND` →
     `digitalWrite(RELAY_PIN, relayState)` and `MSG_ACK`.
   - `MSG_POLL`: action `SEND_STATE` → `MSG_STATE`.

### What the node sends

| Packet | `nodeId` | Contents | Key |
|---|---|---|---|
| `MSG_STATE` (answer to POLL) | own | `value = relayState`, `fvalue[0] = temperature` | own LMK |
| `MSG_STATE` (door event) | own | `value = fvalue[0] = 0/1` (1 = contact closed to ground); since 1.0.4 `fvalue[1]` — module supply voltage, V (`ESP.getVcc()`), since 1.0.12 — battery voltage (ADC through R24/R25) | own LMK |
| `MSG_ACK` | own | `seq = lastSeq`, `value = relayState` | own LMK |
| `HelloPacket` | own | LMK, `device_type` | not encrypted |

The node leaves `fvalue[1]`, `fvalue[2]`, `targetId`, `sourceId` empty (zeros).

Relay: `value == 1` → HIGH on the pin. The controller treats this as "off" and inverts the value on its side
(BUG-9 in `KNOWN-BUGS.md`). After start `relayState = true`.

---

## 5. Forwarding

### 5.1. The way to the node

For a node with `viaId != 0` the controller builds a packet: `nodeId = viaId`, `targetId = final`, encrypts
the payload with the **final** node's LMK and sends it unicast to the **repeater's MAC** (it looks up the
device with `nodeid == viaId` in `devices.json` and caches the MAC in RAM until a restart).

The repeater does not decrypt the payload. It:

1. rewrites `nodeId = targetId`;
2. remembers `retransmitNodeId = targetId` and the time `retransmitTs`;
3. recomputes the CRC (the nonce stays the same);
4. broadcasts the packet.

The final node sees an ordinary packet "for itself", decrypts it with its key and answers with a broadcast
carrying its own `nodeId`.

### 5.2. The way back

When the repeater hears a `MSG_STATE` or `MSG_ACK` with `nodeId == retransmitNodeId` within
`RETRANSMIT_REPLY_WINDOW = 3000` ms after forwarding, it broadcasts that packet **unchanged** (from 1.0.22 —
only with `targetId = nodeId`, so other repeaters do not forward it again). It is
encrypted with the final node's key, and the controller looks up the key by `nodeId`, so for the controller
this is an ordinary answer from the node.

```
controller ──unicast to node 28's MAC──▶ node 28 ──broadcast──▶ node 242
           (nodeId=28, targetId=242,               (nodeId=242, targetId=242)
            payload under key 242)
controller ◀──broadcast, unchanged── node 28 ◀──broadcast (nodeId=242)── node 242
```

Duplicates are suppressed by nonce:
- the final node drops its own answer returned by the repeater;
- the controller drops the second copy of the answer (direct and forwarded) and its own request repeated by
  the repeater (the last 16 nonces, `nonceSeen()` in `onEspNowRecv()`; a single `lastSeenNonce` before 2.1.6).

### 5.3. Limits of the scheme

- There is one `retransmitNodeId` — the repeater remembers only the last addressee, and only for 3 s. Events
  that a node sends by itself (the door sensor) were not forwarded before 1.0.22. Since 1.0.22 every node that
  does not sleep forwards all events and the controller's `MSG_EVENT_ACK`, one hop, with a random 5–30 ms
  pause (`forwardLater()` / `forwardLoop()`; `ESPNOW-PROTOCOL.md`, section 4a). So `viaId` matters only for
  request-driven nodes.
- A chain of two repeaters is impossible: the packet has one `targetId` field.
- A forwarded broadcast is heard by all nodes; the others drop it by `nodeId`.
- A node with old firmware (before 2026-10-10) works as a final node, but sends an extra packet with
  `nodeId = 0` in reply to its own answer returned by the repeater; as a repeater it does not forward the
  answer back.

### 5.4. History

Before controller firmware 1.1.32 the packet went to the final node's MAC, and the node did not forward the
answer (BUG-13 in `KNOWN-BUGS.md`). The old `SEND_ACK_RETRANSMITTED` branch was unreachable and was removed.

---

## 6. Small details

- `Serial.print` in `sendEvent()`, `power_off()`, `loadConfig()`, `saveConfig()`, `provisionMode()` is not
  wrapped in `#ifdef DEBUG_NOW`; without `DEBUG_NOW` the port is not opened and the output is simply lost.
- `VER1`: the DS18B20 sits on GPIO 3 (UART RX) — with `DEBUG_NOW` enabled the port and the sensor share the
  pin; the button and the relay are on GPIO 0 and GPIO 2 (both affect the boot mode).
- `readTemperature18b20()` returns the last good value on an error; before the first good reading
  `temperature == 0`.
- `power_off()` does `delay(5000)` after cutting power — this is waiting for the power to fade, not a bug.
- The controller does not check `seq`, `targetId`, `sourceId` in received packets.

---

## 7. Clean-up of 2026-10-10

The code was reformatted (4-space indent, braces as in `controller_s3/`), commented-out code and unneeded `#include`s
were removed, `extern`s were moved to headers, `"IO.h"` → `"io.h"`. The clean-up did not change the logic:
the images before and after are **byte-identical** for both board variants (`VER1`, `VER3`). The way back
for forwarding (section 5.2) was added separately, after the clean-up.

---

## 8. Node OTA (esp8266nowretransmit 1.0.2 and later)

Protocol and sequence — [`ESPNOW-PROTOCOL.md`](ESPNOW-PROTOCOL.md), section 8; page — `update.html`.

- `node_ota.cpp/.h` must stay identical in every node sketch; `EspNowCrypto.*` — identical to `controller_s3/`.
- `version.h` in the sketch: `NODE_FW_VERSION`, `NODE_FW_VARIANT`, `NODE_FW_NAME`. The marker
  `CLDLS-NODE:<name>;` is built into the image through `sendInfo()`.
- `CMD_INFO` → `SEND_INFO`, `EspNowOtaPacket` → `RUN_OTA` (executed by `loop()`, like the other actions).
  After OTA the first start sends `MSG_INFO` with the result — after 500 ms and 3 times (`OTA_INFO_*`). On one
  node these packets never arrived after a successful OTA (the cause was not found), so since 1.0.2 the result
  also follows the answers to the first 3 `MSG_POLL`s (`scheduleOtaReport`) — polled nodes confirm OTA within
  30–90 s.
- The variant can be set from outside: `-DVER1` overrides the default `VER3`.

### Building

`arduino-cli`, core `esp8266:esp8266@3.1.2`, board `generic`, **`eesz=1M`** (1MB, FS:none, OTA ~502 KB):

```
arduino-cli compile -b esp8266:esp8266:generic:eesz=1M esp8266nowretransmit
arduino-cli compile -b esp8266:esp8266:generic:eesz=1M --build-property "compiler.cpp.extra_flags=-DVER1" esp8266nowretransmit
```

Ready images (`node_door.bin`, `node_thermostat.bin`, ~300 KB each) are attached to the GitHub releases.

**ESP-01 with 512 KB flash** (old modules; esptool prints `Auto-detected Flash size: 512KB`): an image built
for 1 MB does not work on them — the EEPROM (`0xFB000`) is outside the chip and the config is not saved. OTA
on 512 KB is impossible (the image does not fit twice); build with `eesz=512K` and flash over UART only.

The first flashing with OTA support is UART only: the order, the `arduino-cli upload` parameters
(`ResetMethod=ck`) and diagnostic scripts are in [`tools/esp8266/README.md`](../tools/esp8266/README.md).
**Before OTA of nodes that hold their own power — see BUG-15 in `KNOWN-BUGS.md`.**
