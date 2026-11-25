# HTTP API

Веб-сервер — `ESPAsyncWebServer` (порт 80), запускається у стані `SYNC_TIME`
(`setupWebServer()` у `web_server.cpp`). Доступ: `http://domovyk.local` або по IP.

## Загальні правила

- **Статика:** усе, що не `/api/*`, віддається з теки `/web/` на SD як корінь сайту
  (`serveStatic("/", SD, "/web/")`, `Cache-Control: max-age=600`); окремо `/logs/*` →
  тека `/logs/` (без кешу, для `logs.html`). Обидві точки — через фільтр `staticGuard`
  (`isForbiddenFile`, `isBadPath`). Конфіги з кореня SD і звуки статикою не віддаються —
  лише через `/api/fs/download` з токеном.
- **`/`** → редірект на `/index.html`. Повертає `429`, якщо `wifiClientBusy`.
- **Автентифікація:** PIN (`securityCfg.otaPin`), спільний для UI та OTA.
  - `POST /api/auth/ui` `{ "pin": "..." }` → сесія UI.
  - `POST /api/auth/ota` `{ "pin": "..." }` → дозвіл на OTA (`otaAuthorized`).
  - `checkUiAuth()` перевіряє захищені запити.
- **404:** `text/plain "404"`.
- Формат тіла запитів/відповідей — JSON (крім завантаження файлів і OTA).

---

## Система та діагностика (`web_server.cpp`)

| Метод | Шлях | Опис |
|---|---|---|
| GET | `/api/info` | Версія прошивки, uptime, heap, Wi-Fi, час |
| GET | `/api/diagnostics` | Розширена діагностика (пам'ять, стани підсистем) |
| GET | `/api/system/memory` | Без токена. Стан пам'яті для сторінок додавання (`memory_status.cpp`): `cacheUsed`/`cacheReserved`/`cacheMax` — слоти кешу значень; `free`, `largest`, `minFree` — heap зараз і мінімум від старту; `medianFree`/`medianLargest` — медіана за 30 хв; `heapRestarts24h`; `level` 0/1/2 = 🟢/🟡/🔴 (🔴: медіана largest < 32 КБ або ≥2 рестарти через пам'ять за добу; 🟡: медіана largest або free < 40 КБ або 1 рестарт) |
| POST | `/api/restart` | Перезавантаження (`ESP.restart()` через 300 мс) |
| GET | `/api/settings` | Читання `settings.json` |
| POST | `/api/settings` | Запис `settings.json` (нічний/денний режим, координати) |
| GET/POST | `/api/security/settings` | Читання/запис `security_settings.json` (Wi-Fi, PIN, токени) — `securityApi.cpp` |

## Логування (`web_server.cpp`)

| Метод | Шлях | Опис |
|---|---|---|
| GET | `/api/log/status` | Поточна маска тегів, `serialEnabled`, `sdEnabled` |
| GET | `/api/log/tag?...` | Увімкнути/вимкнути окремий тег |
| GET | `/api/log/enableAll` | Увімкнути всі теги |
| GET | `/api/log/disableAll` | Вимкнути всі теги |
| GET | `/api/log/output?...` | Перемкнути вивід (Serial/SD) |
| GET | `/api/log/page?before=N` / `?from=N` `[&size=S]` | Сторінка `debug.csv` (з 1.1.69): `before` — S байт перед зміщенням N (без N — хвіст), `from` — від N до кінця; S ≤ 32768, за замовчуванням 16384. Межі — заголовки `X-Log-Start` / `X-Log-End` / `X-Log-Size`, розрізаний рядок дорізає сторінка. Одночасно один запит, інакше `503 BUSY`. `logs.html` читає журнал лише так — весь файл (до 1 МБ) одним запитом вішав контролер |

## Історія та вимірювання

| Метод | Шлях | Опис |
|---|---|---|
| GET | `/api/history` | Часовий ряд (до `HISTORY_MAX_POINTS = 288`) з `rooms.csv` |
| GET | `/api/room/load` | Налаштування кімнат (опалення) |
| POST | `/api/room/save` | Збереження налаштувань кімнати |
| GET | `/api/boiler/load` | Налаштування котла |
| POST | `/api/boiler/save` | Збереження налаштувань котла |
| GET | `/api/generator/load` | Дані генератора |
| POST | `/api/generator/motohours` | Запис мотогодин генератора |
| GET | `/api/watering/load` | Налаштування поливу |
| POST | `/api/watering/save` | Збереження налаштувань поливу |

> Частина цих ендпойнтів — спадщина; актуальна логіка все більше йде через застосунки.

## Зовнішні REST-пристрої (`extdata.cpp`)

| Метод | Шлях | Опис |
|---|---|---|
| POST | `/api/data[?addr=N]` | Пакет від зовнішнього пристрою: будь-який JSON до 3072 Б (`REST_BODY_MAX`). `addr` — латиниця/цифри до 8 символів, без нього `1` (REST_100, сенсор-хаб). Токен — заголовок `X-Token` або `?token=`. Відповіді: **200** прийнято; **401** на картці пристрою заданий токен, а прийшов інший; **413** завеликий; **400** погана `addr`; **503** попередній пакет ще не розібрано |
| GET | `/api/rest/sample?dev=ID` | Останній зразок пакета пристрою (`/rest_sample_<addr>.json`) як є; **404** `{"error":"no sample"}`, якщо ще не надходив |
| POST | `/api/rest/sample/refresh?dev=ID` | Записати наступний пакет як новий зразок |
| GET | `/api/rest/map?dev=ID` | Обрані параметри: `{"maxParams":24,"otherParams":N,"params":[{dev,name,path,label,type,err?}]}` (`otherParams` — обрані в інших REST-пристроях) |
| POST | `/api/rest/map` | Зберегти вибір `{"dev":ID,"params":[{name,path,label?,type,err?}]}` → `params` пристрою в `devices.json` + записи в `rest_map.json`. **400** некоректне ім'я/шлях/повтор; **413** більше `REST_MAX_PARAMS` (24) на всі REST-пристрої або запис пристрою не вміщається в 1 КБ-документ; **507** немає слотів кешу |

Пакет складається в статичний буфер (обробник AsyncTCP лише копіює), розбирає його
`processRestData()` у `loop()` — через фільтр ArduinoJson з обраних шляхів, тож у пам'ять
потрапляють лише потрібні значення. Без токена пакети приймаються (картка пристрою й
`rest.html` попереджають «вразливо»). Пакет з невідомою `addr` під час вікна провізії стає
кандидатом `rest_<addr>` (тип 105), поза провізією — відкидається.

Сторінка — `rest.html?dev=ID` (кнопка «Параметри пакета» на картці REST-пристрою).

## Файлова система SD

| Метод | Шлях | Опис |
|---|---|---|
| GET | `/api/fs/list?dir=/&offset=0&limit=20` | Перелік файлів/тек однієї теки SD, сторінками |
| GET | `/api/fs/download?file=...` | Завантаження файлу; з `&inline=1` — перегляд у вкладці (тип за розширенням) |
| POST | `/api/fs/upload?dir=/` | Вивантаження файлу на SD (multipart) у теку `dir` |
| POST | `/api/fs/delete` | Видалення файлу (поле форми `file`) |

Усі ендпойнти потребують `?token=...` (401 — токена немає, 403 — токен хибний або
після перезавантаження ще ніхто не входив через PIN).

Звуки сповіщень — для картки застосунку (`application.html` відкривається без токена, як і
збереження застосунків):

| Метод | Шлях | Опис |
|---|---|---|
| GET | `/api/audio/list` | `{"files":["AIRING_DONE.wav",…]}` — лише `*.wav` з `/audio` (до 100) |
| POST | `/api/audio/play?file=NAME.wav` | Програти файл з `/audio` на контролері (ставить у чергу `loop()`) |

**`/api/fs/list`** віддає список сторінками, бо повний перелік не вміщується в ОЗП:

- `dir` — тека (типово `/`), `offset` — скільки записів пропустити (типово 0),
  `limit` — розмір сторінки (типово 20, максимум 25).
- Відповідь: `{"dir":"/","offset":0,"files":[{"name":"apps.json","size":11286,"dir":false}],"more":true}`.
  `more: true` означає, що є ще записи — наступний запит з `offset += files.length`.
  Загальної кількості у відповіді немає.
- Порядок записів — як у FAT (не відсортований); сортує клієнт.
- Помилки: 400 — поганий шлях, 404 — теки немає, 500 — SD не відкрилась,
  503 — замало вільної пам'яті (повторити запит).

**Шляхи.** `file` і `dir` приймають і голе ім'я (`apps.json`), і шлях із підтекою
(`sub/a.txt`, `/sub/a.txt`). Шлях із `..`, `\` або довший за 128 символів — 400.
Теки через API не створюються й не видаляються.

FTP-сервер (`setupftp`) — окремий доступ до SD, сторінка `ftp.html`.

## OTA-оновлення

| Метод | Шлях | Опис |
|---|---|---|
| POST | `/api/auth/ota` | Авторизація PIN перед оновленням |
| POST | `/update` (`Update.h`) | Прийом бінарника прошивки; у `NORMAL_MODE` цикл зупиняється, поки `otaAuthorized` |

Сторінка — `update.html`. PIN на сторінці дає токен UI; токен OTA контролера
запитується лише перед завантаженням прошивки контролера (поки `otaAuthorized`,
цикл контролера стоїть).

## OTA ESP-NOW-вузлів (`node_ota.cpp`)

Протокол — [`ESPNOW-PROTOCOL.md`](ESPNOW-PROTOCOL.md), розд. 8. Усі, крім `/api/node/fw`,
потребують `?token=<uiToken>`.

| Метод | Шлях | Опис |
|---|---|---|
| POST | `/api/node/info?node=<id>` | Опитати вузол (`CMD_INFO`); відповідь пише `devices.json` → `fw` |
| POST | `/api/node/ota/upload?node=<id>` | `.bin` вузла (multipart). 409 — інше оновлення триває, вузол не опитано, чужий варіант, не вміщується, ретранслятор |
| POST | `/api/node/ota/cancel` | Зняти OTA-завдання й запит INFO |
| GET | `/api/node/ota/status` | `{"ota":{"node":5,"state":"waiting"/"downloading"} або null,"info":{"node":5} або null}` |
| GET | `/api/node/fw?t=<токен>` | Віддача `.bin` вузлу (одноразово, заголовок `x-MD5`) |

---

## Застосунки (`server_applications.cpp`)

| Метод | Шлях | Опис |
|---|---|---|
| GET | `/api/apps/catalog` | Каталог типів застосунків (`apps_catalog.json`) |
| GET | `/api/apps/list` | Список налаштованих застосунків (`apps.json`) |
| POST | `/api/apps/add` | Додати застосунок |
| POST | `/api/apps/delete` | Видалити застосунок |
| GET | `/api/apps/display` | Дані для рендеру карток на головній |
| GET | `/api/apps/status` | Поточний стан кожного застосунку (диспетчер `handleAppByType`) |
| GET | `/api/apps/cache` | Дамп кешу значень (`ValueEntry[]`) |
| GET | `/api/apps/ctrlcache` | Дамп кешу керувань (`ControlEntry[]`) |
| GET | `/api/apps/history` | Історія значень застосунків (`log.csv`): `?key=&date=today\|ДДММРР`, chunked-потік |
| POST | `/api/thermostat/airing` | Провітрювання: `?id=<id застосунку>&on=1\|0` — термостат кімнати не працює 15 хв (`on=0` — скасувати) |
| POST | `/api/thermostat/warm` | «Мені холодно»: `?id=<id застосунку>&on=1\|0` — кімната гріється на 1 °C (стеля 24 °C, до 60 хв), налаштування не змінюються (`on=0` — скасувати) |
| GET | `/api/values/list` | Усі доступні параметри (ключ + метадані) для конструктора застосунків |
| GET | `/api/controls/list` | Усі доступні керування |
| POST | `/api/controls/set` | Встановити стан керування: `{ "key": <uint32>, "value": <int> }` → `setControlValue` |
| GET/POST | `/api/application/config` | Конфіг сторінки застосунків (`web_server.cpp`) |

---

## Пристрої та провізія (`server_device_provision.cpp`)

| Метод | Шлях | Опис |
|---|---|---|
| GET | `/api/devices/list` | Провізовані пристрої — `devices.json` потоком, як є |
| POST | `/api/device/save` | Оновити пристрій: `id` + будь-які з `name`, `devicetype`, `application`, `pollInterval`, `viaId`, `absentMin` (BLE-мітка; 0 — прибрати) |
| POST | `/api/devices/delete` | Видалити пристрій |
| GET | `/api/device-types` | Типи пристроїв (`device_types.json`) |
| GET | `/api/link/stats` | Якість зв'язку ESP-NOW / BLE з ОЗП: `{"links":[{addr, rssi, min, avg, seen, answered, polls, miss}]}` — `rssi`/`min`/`avg` дБм за останні 8 пакетів, `seen`/`answered` — секунд тому (`null` — не було), `polls`/`miss` — останні опитування ESP-NOW і скільки без відповіді |
| GET | `/api/provision/list` | Кандидати на додавання — `provision.json` потоком, як є (`{"candidates":[…]}`) |
| GET | `/api/provision/scan` | Запустити вікно провізії (BLE-скан / очікування HELLO) |
| POST | `/api/provision/stop` | Зупинити провізію |
| GET | `/api/provision/status` | Стан вікна провізії (активне / залишок часу) |
| POST | `/api/provision/add` | Підтвердити кандидата → створити пристрій. **507**, якщо параметрів типу більше, ніж вільних слотів кешу (`MAX_VALUES` мінус зарезервовані): `{"error":"Немає вільних слотів: потрібно N, вільно M. …"}`. Стан heap додавання не блокує |
| POST | `/api/provision/delete` | Відхилити кандидата |

Сторінка — `provisioning.html`.

---

## Планувальник (`schedularAPI.cpp`)

| Метод | Шлях | Опис |
|---|---|---|
| GET | `/api/scheduler/list` | Події розкладу (`scheduler.json`) |
| POST | `/api/scheduler/save` | Зберегти події |

Сторінка — `scheduler.html`. Виконання — `handleScheduler()` у циклі.

---

## Контролери

| Метод | Шлях | Опис |
|---|---|---|
| GET | `/api/controllers` | Список контролерів (`controllers.json`: `name` ↔ `ip`) |
| POST | `/api/controllers` | Зберегти список |
| GET | `/api/control` (закоментовано) | — |
| POST | `/api/control` | Пряма команда керування (ретрансляція / зовнішні) |

---

## Примітки щодо реалізації

- Великі відповіді формуються **потоково** через `Print& out` та хелпери
  `jsonField/jsonString/jsonUInt/jsonFloat/jsonBool` (`server_applications.h`),
  щоб не тримати весь JSON у пам'яті.
- POST-и з тілом обробляються акумуляцією чанків у `static String body` до
  `index + len == total`, потім `deserializeJson`.
- Перед важкими операціями перевіряється heap
  (`heap_caps_get_largest_free_block`, `heapOkForHeavyTask`).
