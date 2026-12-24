# ESP-NOW protocol

> Українською: [uk/ESPNOW-PROTOCOL.md](uk/ESPNOW-PROTOCOL.md)

A wireless network of sensors and relays built on ESP-NOW. Implementation — `controller_s3/espnow_manager.cpp`,
encryption — `controller_s3/EspNowCrypto.cpp`, provisioning — `controller_s3/provision.cpp`.

- `PROTO_VERSION = 1`, current packet version — `3` (`EspNowPacketV3`)
- `ESPNOW_CHANNEL = 1` (in practice the Wi-Fi STA channel is used — `wifi_channel`)
- Initialisation — `espnowInit()` in the `CONNECT_TO_WIFI` state, **after** Wi-Fi connects
- Receive callback — `esp_now_register_recv_cb(onEspNowRecv)`

---

## 1. Packet format

```c
struct __attribute__((packed)) EspNowPacketV3 {
  uint8_t  version;      // = 3
  uint8_t  type;         // MsgType
  uint8_t  nodeId;       // who transmits (or viaId — the repeater)
  uint32_t nonce;        // random, esp_random()
  uint8_t  targetId;     // final recipient
  uint8_t  sourceId;     // ── from this field on the payload is ENCRYPTED ──
  uint8_t  seq;          // sequence counter
  uint8_t  cmd;          // command code (CMD_RELAY_SET = 1, …)
  uint8_t  value;        // command argument
  uint16_t signature;    // = 0xBEEF after decryption (key check)
  float    fvalue[3];    // payload data (e.g. the node's val0..val2)
  uint16_t crc;          // crc16 of the whole packet (computed with crc = 0)
};
```

### Message types (`enum MsgType`)
| Value | Type | Direction | Purpose |
|---|---|---|---|
| 1 | `MSG_CMD` | controller → node | Command (e.g. relay control) |
| 2 | `MSG_ACK` | node → controller | Command done |
| 3 | `MSG_POLL` | controller → node | State request |
| 4 | `MSG_STATE` | node → controller | State/values (`fvalue[]`) |
| 5 | `MSG_HELLO` | new node → controller | Provisioning request (`HelloPacket`) |
| 6 | `MSG_HELLO_ACK` | controller → node | Accepted into the network |
| 7 | `MSG_INFO` | node → controller | Variant, version, flash — only on `CMD_INFO` and once after OTA (section 8) |
| 8 | `MSG_OTA` | controller → node | OTA command (`EspNowOtaPacket`, section 8) |
| 9 | `MSG_EVENT_ACK` | controller → node | Event received: `seq` — the one from `MSG_STATE` (section 4a) |
| 10 | `MSG_EXPLORE` | relay → controller | Explore: joined (`seq` = 0xFF) or a report packet (section 4b) |

Commands in `MSG_CMD.cmd`: `CMD_RELAY_SET = 1`, `CMD_INFO = 2`, `CMD_OTA = 3`, `CMD_KEY_FREE = 4` (S3 2.1.0, key
holder: `value` — bits of the slots the node must forget), `CMD_EXPLORE = 5` (S3 2.1.7, section 4b). In `MSG_STATE.cmd`: `STATE_ACK_REQ = 1` —
the node waits for `MSG_EVENT_ACK` (section 4a).

**Key holder** (device type 5, S3 2.1.0): `fvalue[0]` — bits «key is on its hook» (slot 1 — bit 0), `fvalue[1]` —
battery, `fvalue[2]` — bits of occupied slots, +256 when a new hook did not fit. The controller splits `fvalue[0]`
into parameters `key1…key8` (only for occupied slots). If the device has `keyFree` (`devices.json`), right after
`MSG_STATE` the controller sends `MSG_CMD` / `CMD_KEY_FREE` for the slots that are still occupied; the node waits
for it a few hundred ms after `STATE`. A slot that is no longer occupied drops out of `keyFree` (and its name out of `/labels.json`).

### `HelloPacket`
```c
struct __attribute__((packed)) HelloPacket {
  uint8_t version;
  uint8_t type;         // MSG_HELLO
  uint8_t nodeId;
  uint32_t nonce;
  uint8_t lmk[16];      // the key the node proposes
  uint8_t device_type;
};
```

---

## 2. Encryption

**A stream XOR** (`EspNowCrypto.cpp`), symmetric:

```c
data[i] ^= key[i % 16] ^ ((nonce >> ((i % 4) * 8)) & 0xFF);
```

- `key` — the node's 16-byte **LMK** (from `devices.json → lmk`, a hex string).
- The range from `sourceId` up to (not including) `crc` is encrypted:
  `sizeof(pkt) - offsetof(EspNowPacketV3, sourceId) - sizeof(crc)`.
- `version`, `type`, `nodeId`, `nonce`, `targetId` are sent **in the clear** (they are needed for routing
  before decryption).
- Integrity check after decryption: `pkt.signature == 0xBEEF`.
- Replay protection is minimal: both the node and the controller remember one last `nonce` (received or
  their own) and drop a packet with the same one — enough to suppress duplicates from a repeater, but not to
  protect against a deliberate replay.
- In addition — `crc16` (polynomial `0xA001`, init `0xFFFF`) over the whole packet.

> ⚠️ This is not a cryptographically strong scheme (XOR + a short nonce). It is good enough for a home
> network, but do not treat it as protection against a targeted attack. LMK keys are secret — do not publish
> them.

---

## 3. Routing through a repeater

If the node has `viaId != 0`:
- `pkt.nodeId = viaId`, `pkt.targetId = <final>`, the payload is encrypted with the final node's LMK.
- The packet goes unicast to the repeater's MAC (the device with `nodeid == viaId`).
- The repeater does not decrypt the payload: it rewrites `nodeId = targetId`, recomputes the CRC and
  broadcasts the packet.
- For 3 s the repeater forwards the final node's answer back unchanged.

If `viaId == 0` — direct link, `nodeId == targetId`.

Works since controller firmware 1.1.32 and node firmware of 2026-10-10 (BUG-13 in
[`KNOWN-BUGS.md`](KNOWN-BUGS.md)). Node logic — in [`ESPNOW-NODE.md`](ESPNOW-NODE.md).

---

## 4. Polling

`handlePolling()` in the `NORMAL_MODE` loop:
- For every ESP device in `devices.json` with a `nodeid` and `pollInterval > 0` a
  `PollState { nodeId, lastPoll }` is kept; the period is the device's `pollInterval` (room sensors —
  300 s). At most one poll per call, at least 300 ms between polls.
- `sendENCPacket(mac, lmk, MSG_POLL, 0, 0, viaId, nodeId)`.
- Link quality (`linkstat`): the RSSI of every received V3 packet is stored under the MAC heard on air (for a
  node behind a repeater — the repeater's); a `MSG_POLL` without a `MSG_STATE` before the next poll is a miss
  (last 16). `/api/link/stats`.
- The peer is added on the fly (`setPollingPeer` — one active peer, `encrypt = false`, because encryption is
  done at the payload level).
- The `MSG_STATE` answer → `processEspNowPacket()` → `decryptPayload` → `signature` check →
  `setValue(key, fvalue[i])` for `val0..val2`.

---

## 4a. Event acknowledgement (since 1.1.56, `door` node 1.0.7)

An event sensor sends `MSG_STATE` with `cmd = STATE_ACK_REQ` and a random `seq` (the same in all repeats of
one event) and repeats it with a random 20–40 ms pause until it gets `MSG_EVENT_ACK`, but for no longer than
1 s. The pause is random so that the repeats do not always fall into the same BLE scan windows of the
controller (one radio for Wi-Fi and BLE, scan interval 100 ms).

The controller answers **straight from the receive callback** (`onEspNowRecv`, the Wi-Fi task), not from
`loop()`: the loop can be stuck for seconds on HTTPS to Google or on a sound. The answer is sent only if the
packet got into the receive queue (16 places) — otherwise the node repeats on its own. For this the node LMKs
are kept in RAM (`nodeKeys`, up to 32): filled from `devices.json` on the first `processEspNowPackets()` and
updated on every parsed packet. Queue overflows are counted and written to the debug log.

Compatibility: an old controller does not read the `cmd` field in `STATE` — for it these are ordinary
repeats, the node uses the whole 1 s window and switches off. Old nodes do not set `cmd = 0` — a new
controller does not answer them.

**Event forwarding (nodes 1.0.22, controller S3 2.1.6).** Every node that does not sleep (not VER3) forwards
each `MSG_STATE` with `targetId = 0` and each `MSG_EVENT_ACK` with `targetId = nodeId` once, after a random
5–30 ms pause. The payload stays untouched; the copy only gets the other `targetId` (`STATE` → `nodeId`,
`EVENT_ACK` → 0) and a new CRC. That mark makes it one hop: nobody forwards a copy again. Sensors need no new
firmware: they do not check `targetId` in `EVENT_ACK`. The S3 acknowledges an event with either `targetId`
and drops copies by the last 16 nonces. An older controller processes a forwarded event but does not
acknowledge it. Before 1.0.22, a node behind a repeater got no acknowledgement.

## 4b. Explore: who hears whom (nodes 1.0.23, controller S3 2.1.7)

The `provisioning.html` wizard measures the links so you can choose repeaters. Normal work does not stop.

1. `CMD_EXPLORE` with `value = 1` to each relay (a node that does not sleep), two rounds. The relay clears its
   table, answers `MSG_EXPLORE` with `seq = 0xFF` and from then on records the RSSI of **every** V3 packet it
   hears, by the sender's MAC (last 3 bytes; up to 24 senders: count, average, best). It records before the
   nonce check, so copies from different repeaters count separately.
2. The controller polls each relay 5 times, 200 ms apart: everyone hears its answer.
3. The user wakes each sleeping sensor (Wake button). The controller marks a sensor as heard by its own
   `STATE` or by a forwarded copy (section 4a).
4. `CMD_EXPLORE` with `value = 2`: the relay sends its table in `MSG_EXPLORE` packets: `seq` — packet number,
   `cmd` — entries in total, `value` — entries in this packet, `fvalue` — two 6-byte entries (MAC tail, average,
   best, count). After 1.5 s the controller asks again for each missing packet alone
   (`value = 0x80 | packet`, nodes 1.0.24, S3 2.1.8; up to 8 times), then keeps what it has (`partial`). On the S3
   some packets of a burst are lost (BLE scan windows), so the relay spaces them 25–45 ms at random. Other relays forward `MSG_EXPLORE` one hop, like
   `STATE`.
5. `CMD_EXPLORE` with `value = 0`: leave the mode. Without explore commands for 2 min a relay leaves by itself;
   during the wizard the controller repeats `value = 1` every 60 s. If the page stops asking for the state for
   5 min, the controller aborts.

**RSSI on the ESP8266.** ESP-NOW on the ESP8266 does not give RSSI, and promiscuous mode together with ESP-NOW
does not work (1.0.98: no frames seen, the relay restarted). In the receive callback `data` points to the
ESP-NOW payload at byte 39 of the 802.11 frame; before the frame the SDK puts the 12-byte `RxControl`, whose first
byte is the RSSI stored as a positive number: dBm ≈ byte − 100 (one pair checked, ±3 dB). This is undocumented,
so the frame header is checked first (0xD0, category 127, OUI 18:FE:34).

The controller records the RSSI of everything it hears in this session itself. The page computes the advice:
direct link worse than −85 dBm → via the relay with the best weaker hop, if both hops are at least −80;
otherwise the best available. A repeater (`viaId`) matters only for nodes the controller polls; event sensors
are forwarded by every relay that hears them.

---

## 5. Relay control

- `sendRelay(nodeId, state)` → `sendENCPacket(..., MSG_CMD, CMD_RELAY_SET, state, ...)`.
- A queue of pending commands `PendingCmdV3 { pkt, retries, lastSend, active }` — retries until `MSG_ACK`
  arrives.
- `HandleControlsCache()` compares the desired state (`ControlEntry`) with the confirmed one and queues
  commands; `incrementControlFail` / `acknowledgeControl`.

---

## 6. Provisioning a new node

```mermaid
sequenceDiagram
    participant N as New node
    participant C as Controller
    participant U as Operator (UI)

    U->>C: GET /api/provision/scan (open a 180 s window)
    N->>C: MSG_HELLO (nodeId, lmk, device_type)
    C->>C: addProvisionCandidate() → queue → provision.json
    U->>C: GET /api/provision/list
    U->>C: POST /api/provision/add (confirm)
    C->>C: buildDeviceFromType() → devices.json (nodeid, lmk, viaId)
    C->>N: MSG_HELLO_ACK
    Note over C: then — normal polling MSG_POLL / MSG_STATE
```

- Provisioning window: `PROVISION_WINDOW = 180 000 ms` (`isProvisioningActive()`).
- Candidate queue `SimpleQueue<CandidateEvent, N>` — no duplicates (by `interface` + `addr`).
- The same queues serve DS18B20, RS485 (KWS) and BLE candidates (`enqueueDsCandidate`,
  `enqueueKwsCandidate`, `enqueueBleCandidate`).
- `ensureSystemDevices()` in `setup()` makes sure the system entries exist (230 V mains — type 101,
  REST server — type 100, etc.).
- Updating the LMK of an existing node — `tryUpdateLmk()` (rekey, log tag `LOG_REKEY`).

---

## 7. Files

| File | Role |
|---|---|
| `devices.json` | Device entry with parameter/control keys (shared by all interfaces); for nodes — `nodeid`, `lmk`, `viaId`, `pollInterval` |
| `espnow_nodes.json` | Obsolete, not used (see DATA-MODEL) |
| `provision.json` | Candidates waiting for confirmation |
| `device_types.json` | Type template (`interface: "ESP"`, `params`, `controls`) |

---

## 8. Node OTA (ESP8266)

Controller: `controller_s3/node_ota.cpp`. Nodes: `esp8266nowretransmit/node_ota.cpp/.h` (the same file is used by every
ESP8266 node sketch).

```mermaid
sequenceDiagram
    participant U as Operator (update.html)
    participant C as Controller
    participant N as Node
    U->>C: POST /api/node/info (Query)
    C->>N: MSG_CMD / CMD_INFO
    N->>C: MSG_INFO → devices.json fw
    U->>C: POST /api/node/ota/upload (.bin)
    C->>C: marker + space → /fw/node_<id>.bin
    C->>N: MSG_OTA (EspNowOtaPacket: Wi-Fi, token, size, MD5)
    N->>N: temporary Wi-Fi STA
    N->>C: GET /api/node/fw?t=<token>
    N->>N: Update + MD5, ESP.restart()
    N->>C: MSG_INFO (result code) → devices.json fw.ota
```

- **`MSG_INFO`** is an ordinary `EspNowPacketV3`: `value` — the variant (1 thermostat, 3 door, 10 catsensor),
  `fvalue[0]` — version `major*10000+minor*100+patch`, `fvalue[1]` — real flash size, KB, `fvalue[2]` — free
  space for OTA, KB, `cmd` — OTA result (0 ok, 1 Wi-Fi, 2 HTTP/token/broken connection, 3 MD5/space). It is
  not written to the value cache.
- **`EspNowOtaPacket`** (139 bytes): `ssid[33]`, `pass[65]`, the controller's IP and port, a one-time token,
  the `.bin` size and MD5, `signature`. Encrypted with **AES-128-CTR** (`aesCtrCrypt`, key — LMK, IV — nonce),
  not XOR: the packet carries the Wi-Fi password. Unused tails of the fields are random bytes. A repeater
  does not forward such a packet (different size).
- **Delivery.** Commands (`CMD_INFO`, OTA) go out as a broadcast at once and are repeated from the receive
  callback on every packet from that node (at most once a second) until done. This is how a battery event
  sensor that listens for only 100 ms after an event gets them.
- **Slots.** One OTA job and one INFO request for the whole system, in RAM (~200 bytes). An unfinished job
  is lost when the controller restarts.
- **Checks before sending.** The `.bin` must contain the marker `CLDLS-NODE:<variant>;` matching the node's
  `fw.variant`; size ≤ `fw.free`. A node that has not been queried (no `fw`) is not updated. The node itself
  also refuses if `Update.begin()` has no room.
- **Serving the `.bin`** — in 2 KB chunks, each under `SdLock` (50 ms); if the lock is busy —
  `RESPONSE_TRY_AGAIN`. In 1.1.34 the file was read without the lock, and that crashed the controller
  (BUG-16).
- **The token** is single-use: the file is served once, then there are 5 minutes for `MSG_INFO`, otherwise
  `fw.ota = "err:timeout"`. There is no deadline before the download — a sleeping node may wake up hours
  later; cancel with the button.
- **The result** survives the node's restart in RTC user memory (offset 128 bytes, the first 128 are used by
  eboot). The node does not write Wi-Fi credentials to flash (`WiFi.persistent(false)`).
