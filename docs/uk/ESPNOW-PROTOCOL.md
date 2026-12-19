# Протокол ESP-NOW

> English: [../ESPNOW-PROTOCOL.md](../ESPNOW-PROTOCOL.md)

Бездротова мережа датчиків/реле на базі ESP-NOW. Реалізація —
`controller_s3/espnow_manager.cpp`, шифрування — `controller_s3/EspNowCrypto.cpp`,
провізія — `controller_s3/provision.cpp`.

- `PROTO_VERSION = 1`, поточна версія пакетів — `3` (`EspNowPacketV3`)
- `ESPNOW_CHANNEL = 1` (фактично використовується канал Wi-Fi STA — `wifi_channel`)
- Ініціалізація — `espnowInit()` у стані `CONNECT_TO_WIFI`, **після** підключення Wi-Fi
- Callback прийому — `esp_now_register_recv_cb(onEspNowRecv)`

---

## 1. Формат пакета

```c
struct __attribute__((packed)) EspNowPacketV3 {
  uint8_t  version;      // = 3
  uint8_t  type;         // MsgType
  uint8_t  nodeId;       // хто передає (або viaId — ретранслятор)
  uint32_t nonce;        // випадковий, esp_random()
  uint8_t  targetId;     // кінцевий отримувач
  uint8_t  sourceId;     // ── від цього поля і далі payload ШИФРУЄТЬСЯ ──
  uint8_t  seq;          // лічильник послідовності
  uint8_t  cmd;          // код команди (CMD_RELAY_SET = 1, …)
  uint8_t  value;        // аргумент команди
  uint16_t signature;    // = 0xBEEF після розшифрування (перевірка ключа)
  float    fvalue[3];    // корисні дані (напр. val0..val2 вузла)
  uint16_t crc;          // crc16 усього пакета (при обчисленні crc = 0)
};
```

### Типи повідомлень (`enum MsgType`)
| Значення | Тип | Напрямок | Призначення |
|---|---|---|---|
| 1 | `MSG_CMD` | контролер → вузол | Команда (напр. керування реле) |
| 2 | `MSG_ACK` | вузол → контролер | Підтвердження виконання |
| 3 | `MSG_POLL` | контролер → вузол | Запит стану |
| 4 | `MSG_STATE` | вузол → контролер | Стан/значення (`fvalue[]`) |
| 5 | `MSG_HELLO` | новий вузол → контролер | Заявка на провізію (`HelloPacket`) |
| 6 | `MSG_HELLO_ACK` | контролер → вузол | Прийняття у мережу |
| 7 | `MSG_INFO` | вузол → контролер | Варіант, версія, flash — лише на `CMD_INFO` і раз після OTA (розд. 8) |
| 8 | `MSG_OTA` | контролер → вузол | Команда OTA (`EspNowOtaPacket`, розд. 8) |
| 9 | `MSG_EVENT_ACK` | контролер → вузол | Подію прийнято: `seq` — той, що був у `MSG_STATE` (розд. 4а) |

Команди в `MSG_CMD.cmd`: `CMD_RELAY_SET = 1`, `CMD_INFO = 2`. У `MSG_STATE.cmd`:
`STATE_ACK_REQ = 1` — вузол чекає `MSG_EVENT_ACK` (розд. 4а).

### `HelloPacket`
```c
struct __attribute__((packed)) HelloPacket {
  uint8_t version;
  uint8_t type;         // MSG_HELLO
  uint8_t nodeId;
  uint32_t nonce;
  uint8_t lmk[16];      // ключ, який пропонує вузол
  uint8_t device_type;
};
```

---

## 2. Шифрування

**Потоковий XOR** (`EspNowCrypto.cpp`), симетричний:

```c
data[i] ^= key[i % 16] ^ ((nonce >> ((i % 4) * 8)) & 0xFF);
```

- `key` — 16-байтний **LMK** вузла (з `devices.json → lmk`, hex-рядок).
- Шифрується діапазон від `sourceId` до `crc` (не включно):
  `sizeof(pkt) - offsetof(EspNowPacketV3, sourceId) - sizeof(crc)`.
- `version`, `type`, `nodeId`, `nonce`, `targetId` передаються **відкрито**
  (потрібні для маршрутизації до розшифрування).
- Перевірка цілісності після розшифрування: `pkt.signature == 0xBEEF`.
- Захист від повтору мінімальний: і вузол, і контролер пам'ятають один останній `nonce`
  (прийнятий або власний) і відкидають пакет із таким самим — цього досить, щоб гасити
  дублікати від ретранслятора, але не для захисту від навмисного повтору.
- Додатково — `crc16` (поліном `0xA001`, init `0xFFFF`) по всьому пакету.

> ⚠️ Це не криптостійка схема (XOR + короткий nonce). Достатньо для домашньої
> мережі, але не варто вважати її захистом від цілеспрямованої атаки. LMK-ключі —
> секрет, не публікувати.

---

## 3. Маршрутизація через ретранслятор

Якщо у вузла `viaId != 0`:
- `pkt.nodeId = viaId`, `pkt.targetId = <кінцевий>`, payload шифрується LMK кінцевого вузла.
- Пакет іде unicast-ом на MAC ретранслятора (пристрій із `nodeid == viaId`).
- Ретранслятор payload не розшифровує: переписує `nodeId = targetId`, перераховує CRC і
  шле пакет broadcast-ом.
- Відповідь кінцевого вузла ретранслятор протягом 3 с пересилає назад без змін.

Якщо `viaId == 0` — прямий зв'язок, `nodeId == targetId`.

Працює з прошивки контролера 1.1.32 і прошивки вузла від 2026-10-10 (BUG-13 у
[`KNOWN-BUGS.md`](KNOWN-BUGS.md)). Логіка вузла — у [`ESPNOW-NODE.md`](ESPNOW-NODE.md).

---

## 4. Опитування (polling)

`handlePolling()` у циклі `NORMAL_MODE`:
- Для кожного ESP-пристрою з `devices.json` з `nodeid` і `pollInterval > 0` тримається
  `PollState { nodeId, lastPoll }`; період — `pollInterval` пристрою (кімнатні датчики —
  300 с). За один виклик — не більше одного опитування, між опитуваннями ≥ 300 мс.
- `sendENCPacket(mac, lmk, MSG_POLL, 0, 0, viaId, nodeId)`.
- Якість зв'язку (`linkstat`): RSSI кожного прийнятого V3-пакета — за MAC того, кого чули
  в ефірі (для вузла за ретранслятором — ретранслятора); `MSG_POLL` без `MSG_STATE` до
  наступного опитування — пропуск (останні 16). `/api/link/stats`.
- Peer додається динамічно (`setPollingPeer` — один активний peer, `encrypt = false`,
  бо шифрування власне на рівні payload).
- Відповідь `MSG_STATE` → `processEspNowPacket()` → `decryptPayload` →
  перевірка `signature` → `setValue(key, fvalue[i])` для `val0..val2`.

---

## 4а. Підтвердження подій (з 1.1.56, вузол `door` 1.0.7)

Датчик подій шле `MSG_STATE` з `cmd = STATE_ACK_REQ` і випадковим `seq` (однаковим у всіх
повторах однієї події) і повторює його з випадковою паузою 20–40 мс, доки не отримає
`MSG_EVENT_ACK`, але не довше 1 с. Пауза випадкова, щоб повтори не потрапляли щоразу в
ті самі вікна BLE-сканування контролера (радіо одне на Wi-Fi і BLE, інтервал скану 100 мс).

Контролер відповідає **прямо з callback прийому** (`onEspNowRecv`, задача Wi-Fi), а не з
`loop()`: той може стояти секундами на HTTPS до Google чи на звуку. Відповідь іде, лише
якщо пакет став у чергу прийому (16 місць) — інакше вузол повторить сам. Для цього LMK
вузлів тримаються в RAM (`nodeKeys`, до 32): заповнюються з `devices.json` на першому
`processEspNowPackets()` і оновлюються на кожному розібраному пакеті. Переповнення черги
рахується й пишеться в debug-лог (`Черга прийому повна: відкинуто …`).

Сумісність: старий контролер поле `cmd` у `STATE` не читає — для нього це звичайні
повтори, вузол відпрацює все вікно 1 с і вимкнеться. Старі вузли `cmd = 0` не ставлять —
новий контролер їм не відповідає. Ретранслятор пересилає назад лише `STATE`/`ACK`, тож
`MSG_EVENT_ACK` не повторює. Вузол за ретранслятором підтвердження не отримає.

---

## 5. Керування реле

- `sendRelay(nodeId, state)` → `sendENCPacket(..., MSG_CMD, CMD_RELAY_SET, state, ...)`.
- Черга відкладених команд `PendingCmdV3 { pkt, retries, lastSend, active }` — ретраї
  до отримання `MSG_ACK`.
- `HandleControlsCache()` порівнює бажаний стан (`ControlEntry`) з підтвердженим і
  ставить команди в чергу; `incrementControlFail` / `acknowledgeControl`.

---

## 6. Провізія нового вузла

```mermaid
sequenceDiagram
    participant N as Новий вузол
    participant C as Контролер
    participant U as Оператор (UI)

    U->>C: GET /api/provision/scan (відкрити вікно 180 с)
    N->>C: MSG_HELLO (nodeId, lmk, device_type)
    C->>C: addProvisionCandidate() → черга → provision.json
    U->>C: GET /api/provision/list
    U->>C: POST /api/provision/add (підтвердити)
    C->>C: buildDeviceFromType() → devices.json (nodeid, lmk, viaId)
    C->>N: MSG_HELLO_ACK
    Note over C: далі — звичайне опитування MSG_POLL / MSG_STATE
```

- Вікно провізії: `PROVISION_WINDOW = 180 000 мс` (`isProvisioningActive()`).
- Черга кандидатів `SimpleQueue<CandidateEvent, N>` — без дублікатів (за `interface`+`addr`).
- Ті самі черги обслуговують DS18B20, RS485 (KWS) та BLE-кандидатів
  (`enqueueDsCandidate`, `enqueueKwsCandidate`, `enqueueBleCandidate`).
- `ensureSystemDevices()` у `setup()` гарантує наявність системних записів
  (мережа 220 В — тип 101, REST-сервер — тип 100 тощо).
- Оновлення LMK наявного вузла — `tryUpdateLmk()` (rekey, тег логів `LOG_REKEY`).

---

## 8. OTA вузлів (ESP8266)

Контролер: `controller_s3/node_ota.cpp`. Вузли: `node_ota.cpp/.h` — **однаковий файл** у
`esp8266nowretransmit/` і `catsensor/`.

```mermaid
sequenceDiagram
    participant U as Оператор (update.html)
    participant C as Контролер
    participant N as Вузол
    U->>C: POST /api/node/info (Опитати)
    C->>N: MSG_CMD / CMD_INFO
    N->>C: MSG_INFO → devices.json fw
    U->>C: POST /api/node/ota/upload (.bin)
    C->>C: маркер + місце → /fw/node_<id>.bin
    C->>N: MSG_OTA (EspNowOtaPacket: Wi-Fi, токен, size, MD5)
    N->>N: тимчасово Wi-Fi STA
    N->>C: GET /api/node/fw?t=<токен>
    N->>N: Update + MD5, ESP.restart()
    N->>C: MSG_INFO (код результату) → devices.json fw.ota
```

- **`MSG_INFO`** — звичайний `EspNowPacketV3`: `value` — варіант (1 thermostat, 3 door,
  10 catsensor), `fvalue[0]` — версія `major*10000+minor*100+patch`, `fvalue[1]` — реальна
  flash, КБ, `fvalue[2]` — вільне місце під OTA, КБ, `cmd` — результат OTA (0 ок,
  1 Wi-Fi, 2 HTTP/токен/обрив, 3 MD5/місце). У кеш значень не пишеться.
- **`EspNowOtaPacket`** (139 байт): `ssid[33]`, `pass[65]`, IP і порт контролера, одноразовий
  токен, розмір і MD5 `.bin`, `signature`. Шифрується **AES-128-CTR** (`aesCtrCrypt`, ключ —
  LMK, IV — nonce), а не XOR: у пакеті пароль Wi-Fi. Хвости полів — випадкові байти.
  Ретранслятор такий пакет не пересилає (інший розмір).
- **Доставка.** Команди (`CMD_INFO`, OTA) ідуть broadcast одразу й повторюються з callback
  прийому на кожен пакет від цього вузла (не частіше разу на секунду), поки не виконані.
  Так їх отримує catsensor, що після події слухає ефір 100 мс.
- **Слоти.** Одне OTA-завдання й один запит INFO на всю систему, у RAM (~200 байт).
  Після перезавантаження контролера незавершене завдання губиться.
- **Перевірки до відправки.** У `.bin` має бути маркер `CLDLS-NODE:<variant>;`, що
  збігається з `fw.variant` вузла; розмір ≤ `fw.free`. Не опитаний вузол (без `fw`) не
  оновлюється. Сам вузол додатково відмовить, якщо `Update.begin()` не має місця.
- **Віддача `.bin`** — шматками по 2 КБ, кожен під `SdLock` (50 мс); замок зайнятий —
  `RESPONSE_TRY_AGAIN`. У 1.1.34 файл читався без замка, і це скинуло контролер (BUG-16).
- **Токен** одноразовий: файл віддається один раз, далі 5 хв на `MSG_INFO`, інакше
  `fw.ota = "err:timeout"`. До завантаження строку немає — вузол, що спить, може
  прокинутися через години; скасування — кнопкою.
- **Результат** переживає перезавантаження вузла в RTC user memory (зсув 128 байт,
  перші 128 займає eboot). Облікові дані Wi-Fi вузол у flash не пише (`WiFi.persistent(false)`).

---

## 7. Файли

| Файл | Роль |
|---|---|
| `devices.json` | Запис пристрою з ключами параметрів/керувань (спільний для всіх інтерфейсів); для вузлів — `nodeid`, `lmk`, `viaId`, `pollInterval` |
| `espnow_nodes.json` | Застарілий, не використовується (див. DATA-MODEL) |
| `provision.json` | Кандидати, що очікують підтвердження |
| `device_types.json` | Шаблон типу (`interface: "ESP"`, `params`, `controls`) |
