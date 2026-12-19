# Модель даних

> English: [../DATA-MODEL.md](../DATA-MODEL.md)

> **Контролер: ESP32-S3, прошивка 2.x (`controller_s3/`).** SD-карти немає: конфіги, веб-сторінки, звуки й
> журнали живуть у LittleFS у флеші модуля (розділ 7,9 МБ). Багато назв за історичною звичкою кажуть «SD»
> (`sd_manager`, `SdLock`, `sdReplaceFile`, `/api/sdfill/*`) — читайте їх як «файлова система».
> Версії 1.1.x нижче — попередня прошивка для ESP32, з якої виросла лінія 2.x.

## 0. Принцип: файли як сховище, ОЗП — лише робочий кеш

Внутрішньої оперативної пам'яті на ESP32-S3 **мало** (вільного суцільного heap — десятки КБ,
і він фрагментується). Тому модель даних побудована так:

| Живе у файлах (LittleFS) | Живе в ОЗП (постійно) |
|---|---|
| Реєстри пристроїв, типи, ESP-NOW-вузли, кандидати провізії | `ValueEntry cache[100]` — значення датчиків |
| Застосунки (`apps.json`), каталог, розклад | `ControlEntry` — бажаний стан керувань |
| Усі конфіги, безпекові налаштування | Розпарсені ключі застосунків: `std::vector<*State>` + прапорці `*Dirty` |
| Історія / діагностичні логи (CSV) | Черги: Telegram (5), аудіо (3), ESP-NOW Rx (5), кандидати |

Правила для коду:

- Великі файли (`apps.json`, `devices.json`, `scheduler.json`) **не завантажувати
  цілком** у `JsonDocument`. Обробляти поелементно через `parseJsonArrayFromFile()`.
- `StaticJsonDocument` — малий (≤ 2048 байт), на **один** елемент, не на файл;
  перевіряти `.overflowed()`.
- Відповіді API — потоково у `Print&` (хелпери в `server_applications.h`).
- Запис — атомарний: `*.tmp` → `sdReplaceFile(tmp, path)`; цикл «прочитати → переписати → замінити» — під `SdLock`.

### `parseJsonArrayFromFile(path, key, callback)`

`controller_s3/sd_manager.cpp`. Знаходить у файлі масив за ключем (`"apps"`, `"devices"`,
`"events"`, …) і викликає `callback(const String& objJson)` **для кожного об'єкта
масиву окремо** — у пам'яті одночасно лише один невеликий елемент замість усього
файлу та всього розпарсеного документа. Це основний спосіб читання конфігів у
проєкті.

> **Компроміс:** реалізація читає файл побайтово (`file.read()`) і збирає об'єкт
> через `String +=`, тож при частих викликах (щосекунди / на кожен ESP-NOW-пакет)
> навантажує SPI і фрагментує heap. У гарячих шляхах кешувати розпарсене в RAM
> (як у модулях `app*`), а не перечитувати файл щоітерації.

## 1. Система ключів

Усі значення датчиків і керувань адресуються 32-бітними ключами. Ключі
**детерміновані** й **захардкоджені** у збережених `*.json` — алгоритми змінювати не можна.

### `hash32(str)` — djb2
```c
uint32_t h = 5381;
while (*str) h = ((h << 5) + h) + (uint8_t)(*str);   // h*33 + c
```

### `makeDataKey(interface, addr)` — ключ пристрою
- Для `interface == "ESP"` адреса нормалізується (`normalizeMac`), далі djb2 по рядку.
- Приклади в `devices.json`: `"kws_1"` → `devkey: 3981579151`.

### `makeKey(deviceKey, paramName)` — ключ параметра
```c
uint32_t h = hash32(paramName);
return deviceKey ^ (h + 0x9e3779b9 + (deviceKey << 6) + (deviceKey >> 2));
```
Приклад: `kws_1` + `"voltage"` → `1521133756` (див. `devices.json → params.voltage`).

### `appIdHash(app["id"])` — ключ застосунку
djb2 по рядку `id` застосунку (напр. `"charger_1779971210690"`). Використовується як
ключ для збереження **обчислених** застосунком значень (напр. потужність панелей,
прогноз SOC) назад у кеш через `setValue(appHash, value)`.

---

## 2. Кеш у ОЗП

### `ValueEntry cache[MAX_VALUES = 100]` (`data.h`)
| Поле | Тип | Опис |
|---|---|---|
| `key` | `uint32_t` | ключ параметра |
| `value` | `float` | останнє значення |
| `valid` | `bool` | чи було хоч одне валідне значення |
| `changes` | `bool` | значення змінилось із минулого читання |
| `online` | `bool` | джерело зараз «живе» |
| `failCount` | `uint8_t` | послідовні невдалі опитування |
| `lastSuccessTs` | `uint32_t` | `millis()` останнього успіху |

API: `getOrCreateEntry`, `getEntry`, `setValue`, `getValue`, `markFail`,
`processValueTimeout`, `clearAllCache`, `hasChanges`/`clearChanges`.

Слоти (`memory_status.cpp`): кожен параметр із `params` пристрою в `devices.json` і кожен
застосунок `solar_state` (пише під `appHash`) займає один запис. Зарезервовано = їхня сума,
але не менше реально зайнятих. `/api/provision/add` не додає пристрій, якщо вільних слотів
менше, ніж параметрів у його типі (507). Переповнення `getOrCreateEntry` пишеться в лог `CORE`
раз на 10 хв (раніше параметр мовчки пропадав).

### `ControlEntry` — кеш керувань
| Поле | Опис |
|---|---|
| `key` | ключ керування (з `devices.json → controls.*`) |
| `value` | бажаний стан (`0`/`1`, …) |
| `failCount` | невдалі спроби доставки |
| `lastSuccessTs` | час підтвердження |

API: `setControlValue`, `getControlValue`, `getControlEntry`,
`incrementControlFail`, `clearControlEntry`, `acknowledgeControl`, `HandleControlsCache`.
Персистенція — `/controls.json` (`saveControl`, `loadControl`, `parseControl`,
`deleteControl`).

### `ParamType` (`data.h`)
| Значення | Тип параметра |
|---|---|
| 1 | температура |
| 2 | напруга |
| 3 | струм |
| 4 | потужність |
| 5 | перемикач (0/1) |
| 6 | відсоток |

---

## 3. Файли

> Корінь файлової системи ≙ теці `sd-template/` у репозиторії (чисті конфіги для нового контролера).

Розкладка картки (з прошивки 1.1.30):

| Тека | Вміст |
|---|---|
| `/` | лише конфіги `*.json` |
| `/web/` | сторінки `*.html` і `common.css` — корінь сайту |
| `/audio/` | звуки `*.wav` |
| `/logs/` | усі `*.csv` |

При кожному старті `organizeSdFiles()` (`sd_manager.cpp`) створює ці теки й переносить
у них файли з кореня за розширенням (`.wav` → `/audio`, `.html`/`.css` → `/web`,
`.csv` → `/logs`). Якщо файл є і в корені, і в теці — перемагає кореневий. Тож картку зі
старою пласкою розкладкою прошивка мігрує сама, а сторінку, залиту в корінь, підбере
після перезавантаження.

### 3.1. Веб-інтерфейс (`/web/`)
`index.html`, `application.html`, `chart.html`, `scheduler.html`, `settings.html`,
`provisioning.html`, `logs.html`, `diagnostics.html`, `json-editor.html`,
`charge_schedule.html`, `ftp.html`, `update.html`, `common.css`, `iconpicker.js`; іконки без інтернету —
`fa.css`, `fa-solid.woff2`, `fa-search.js`, `fa-LICENSE.txt` (Font Awesome Free 6.5.0 solid, генерує `tools/icons/build_fa.py`, з 1.1.108).
`WebPages/` — джерело сторінок (пласка тека); на контролері вони лежать у `/web/`.
URL у браузері не містять `/web/`: `http://domovyk.local/index.html`.

### 3.2. Аудіо-сповіщення (`/audio/*.wav`)
`BOOT.wav`, `MAINS_RECOVER.wav`, `NOTIFY_NO_MAINS.wav`, `NOTIFY_UZO.wav`,
`NOTIFY_BAT_LOW.wav`, `NOTIFY_BOILER_TEMP_HIGH.wav`, `NOTIFY_BOILER_PRESSURE_LOW.wav`,
`NOTIFY_PUMP_OVERRUN.wav`, `NOTIFY_CAT.wav`, `carhome.wav`, `car_complete.wav`,
`charge_complete.wav`, `AIRING_DONE.wav` (кінець провітрювання, голос Клавдії —
`voicenode/tools/tts_wav.py`). Формат — WAV моно 16 біт 16 кГц. На картці застосунку
(`application.html`) файл обирається зі списку `/audio/*.wav` (`GET /api/audio/list`), ▶ —
програти на контролері. Шляхи вказуються в `apps.json → alert.alertAudio / normalAudio`
у вигляді `/audio/NOTIFY_UZO.wav`. Прошивка (`audioEnqueue`) бере з цього значення лише
ім'я файлу й завжди шукає його в `/audio/`, тому старі записи `/NOTIFY_UZO.wav` теж працюють.

### 3.3. Реєстр пристроїв

#### `device_types.json` — шаблони типів
```jsonc
{
  "id": 2, "type": "KWS Meter", "interface": "RS485", "pollInterval": 60000,
  "params":   [ { "name": "voltage", "paramType": 2 }, { "name": "power", "paramType": 4 } ],
  "controls": [ { "name": "pswitch" } ]
}
```
Інтерфейси: `DS`, `RS485`, `ESP`, `REST`, `GPIO`, `BLE`.
Системні типи (`"system": true`): `100 Rest server`, `101 Mains monitor`.
Інші: `102 BMS_monitor` (`SOC`, `temp` — температура батареї), `103 BLETag`, `104 LYWSD` (Xiaomi темп./вологість),
`105 REST device` (зовнішній REST-пристрій, доданий через провізію; параметрів у типі немає —
їх обирають на `rest.html`).

#### `devices.json` — провізовані пристрої
```jsonc
{
  "id": "kws_1", "interface": "RS485", "devicetype": 2, "addr": "1",
  "devkey": 3981579151, "pollInterval": 60000,
  "params":   { "voltage": 1521133756, "temp": 1207786104, "power": 3547042593 },
  "controls": { "pswitch": 425940332 },
  "application": 0
}
```
Для ESP-вузлів додатково: `nodeid`, `viaId` (ретранслятор, 0 — напряму), `lmk` (hex-ключ
шифрування — **секрет**).

Якість зв'язку (RSSI, коли чули, пропущені опитування) у файли не пишеться — лише ОЗП
(`linkstat`, до 40 пристроїв, ~32 Б на кожен), `/api/link/stats`.
Для BLE-міток присутності (`devicetype` 103) — необов'язковий `absentMin`: скільки хвилин
мітку не чути, перш ніж лічильник присутності `status` (3 → 0) почне згасати; немає або 0 —
згасає одразу (крок раз на `pollInterval`, типово 15 с). Задається в картці пристрою на
`provisioning.html`.
Датчики на батареях (1.1.98) — необов'язкові `battThr` (поріг заміни, В) і `battChem` (тип батарей для сторінки:
`alk3` 3,80 В, `li3` 4,00 В, `nimh3` 3,45 В, `custom`). Напругу вузол шле як `val1`; нижче порогу `battmon.cpp`
раз на добу пише в Telegram (знову — після заміни) і рахує пристрій у `/api/info → battLow`.
Для REST-пристроїв (`interface` `REST`) — необов'язковий `token` (до 32 символів): пакети на
`/api/data` без нього відхиляються (401). Немає — приймаються будь-які (вразливо). Їхні
`params` формуються не з типу, а з вибору на `rest.html` (ключ — `makeKey(devkey, name)`).
Запис пристрою мусить вміщатися в `StaticJsonDocument<1024>` — так його читають
`HandleControlsCache`, `/api/values/list` тощо; `/api/rest/map` це перевіряє.

#### `rest_map.json` — обрані параметри REST-пристроїв
```jsonc
{ "map": [
  { "dev": "REST_100", "name": "HeatingT",   "path": "boiler.temp", "label": "Температура котла", "type": 1 },
  { "dev": "REST_100", "name": "t_workshop", "path": "temps[6]",    "label": "Майстерня", "type": 1, "err": 400 }
] }
```
`path` — шлях у JSON пакета (`a.b`, `a[2]`, `a.b[0].c`, до 39 символів); `name` — ім'я
параметра (латиниця, цифри, `_`, до 23), від нього ключ — **перейменування ламає прив'язку
застосунків**; `type` — `ParamType` (для `/api/values/list`); `err` — значення «датчик не
відповів»: воно не записується, і параметр стає offline за тайм-аутом (`pollInterval × 3`).
Записи видаленого пристрою ігноруються. Якщо файлу немає, а REST_100 є, при старті він
створюється з дев'ятьма параметрами, які раніше розбиралися в коді (ті самі імена й ключі).
Кешується в ОЗП (`restParams`, до 24), перечитується після змін.

#### `rest_sample_<addr>.json` — зразок пакета
Перший пакет пристрою (і наступний після «Оновити зразок») — як є, для вибору параметрів
на `rest.html`. Під час інших пакетів картка не пишеться.

#### `espnow_nodes.json` — застарілий, не використовується
Колишня таблиця ESP-NOW-вузлів. Прошивка її не читає й не пише (останній читач —
`/api/nodes` — прибрано в 1.1.52). Усе про вузли — у `devices.json` (`nodeid`, `viaId`,
`lmk`, `pollInterval`). Файл на картці можна видалити; у ньому старі LMK-ключі — **секрет**.

#### `provision.json` — кандидати на додавання
Тимчасовий список виявлених, але ще не підтверджених пристроїв (переважно BLE-мітки).

### 3.4. Застосунки

#### `devices.json` → `fw` (ESP-вузли)
Пише контролер на `MSG_INFO` (опитування / після OTA):
`"fw": { "variant": "catsensor", "ver": "1.0.0", "flash": 1024, "free": 700, "ts": 1781234567, "ota": "ok" }`.
`ota` — підсумок останнього оновлення: `ok`, `err:1` (Wi-Fi), `err:2` (HTTP),
`err:3` (MD5/місце), `err:timeout`. Прошивки вузлів лежать у `/fw/node_<id>.bin`.

#### `apps_catalog.json` — каталог типів застосунків
Описує для кожного `typeId`: `icon`, `unit`, `view` (`alert`/`card`/`icon`/`value`/`weather`),
`inputs[]` (потрібні параметри), `controls[]` (потрібні керування; `"optional": true` —
у випадному списку з'являється «— Відсутній —», у `apps.json` тоді ключ `0`, як-от клапан
термостата), `preset[]` (налаштовувані пороги зі значеннями за замовчуванням), шаблон `alert`.

#### `apps.json` — налаштовані автоматизації
```jsonc
{
  "id": "charger_1779971210690", "typeId": "charger", "enabled": true,
  "inputs":   { "voltage": 1521134079, "power": 3547032674, "temp": 3967848781 },
  "controls": { "pswitch": 425940399 },
  "preset":   { "battery": 18.5 },
  "alert": {
    "id": "1779969167",
    "alertText": "⛽ Заряд розпочався", "normalText": "⛽ Заряд завершено",
    "alertAudio": "", "normalAudio": "/audio/charge_complete.wav", "night": false
  },
  "name": "Зарядка 1.3 кВт"
}
```
`inputs`/`controls` містять **готові ключі** кешу (обчислені під час провізії).
`alert.id` — унікальний ідентифікатор для автомата сповіщень. Порожній `alertText` / `normalText`
у Telegram не надсилається (лише звук, якщо заданий); `{name}` у тексті — назва застосунку.
«Де озвучувати» (з 1.1.109): `here` — цей контролер (немає поля — так), `remote[]` — імена mDNS інших контролерів
(отримують лише ім'я файлу на свій `/api/audio/play` і грають свою копію своєю гучністю), `klavdia` — Клавдія
каже `alertText` / `normalText` (`say` у `/api/apps/status`).
Термостат (`thermostat`) має `alert` для провітрювання: «тривога» — іде провітрювання (типово без
тексту й звуку), нормалізація — 15 хв спливли самі (типово «🪟 Провітрювання завершено: {name}…» і
`/audio/AIRING_DONE.wav`, `night: true`); скасоване вручну — без сповіщення.

`value_control` (умови з 1.1.110): `conds` — до 4 умов `{"key", "op", "v", "n", "src"?}`: ключ входу,
порівняння (`<`, `<=`, `>`, `>=`, `=`, `!=`; `=`/`!=` — з допуском 0,01), поріг, назва входу для картки й
`"src": "ctrl"`, якщо вхід — стан виходу (0/1 з кешу керувань); `mode` — `"all"` (І) або `"any"` (АБО).
ESP32-S3 (з 2.0.1): `"h"` — гістерезис для `<`, `<=`, `>`, `>=`: умова, що виконалась, тримається, доки значення
не відійде за поріг на `h` (`< -0,5`, `h 1,5` — норма від `+1`).
`inputs.any` — перший виміряний вхід (журнал, графік, Клавдія). `preset.dOn` / `preset.dOff` — скільки секунд
результат має триматися до тривоги / норми (0 — одразу, крок 5 с); `preset.noData: 1` — окреме повідомлення
в Telegram, якщо вхід 5 хв без даних. Поки даних входу немає, стан, тривога й вихід лишаються як були.
Старий формат (`preset.hlimit/llimit`, без `conds`) читається далі як «будь-яка» з `> hlimit`, `< llimit`;
сторінка при збереженні пише новий. Необов'язковий вихід
`controls.output` (з 1.1.68; 0 або немає — без виходу) повторює тривогу: тривога — 1, норма — 0,
з `preset.invert: 1` — навпаки. Команда йде лише на зміну «тривога ↔ норма», тож ручна команда
(застосунок «Керування пристроєм») тримається до наступної зміни; після старту реле не чіпаємо до першої
оцінки (норма — одразу; тривога, що висіла до рестарту, — одразу, нова — через `dOn`). Приклад — датчик
потопу (VER3 «двері», 1 = вода) з умовою `> 0,5` і виходом на реле дренажного насоса. У каталозі налаштування з `"type": "bool"` форма показує галочкою (1/0).

`event_detector`: один вхід (`inputs.any`), `preset.holdTime` — тривалість події в
секундах (за замовчуванням 60). Подію визначає сам факт приходу пакета, тому вузлу-
датчику в `devices.json` треба поставити `"pollInterval": 0` — інакше контролер
опитуватиме вимкнений вузол.

`thermostat`: ручні межі в `preset` (`dhlimit/dllimit` — день, `nhlimit/nllimit` — ніч).
Необов'язковий блок `weather` вмикає погодну компенсацію (з 1.1.42) — тоді межі
розраховуються з вуличної температури, а `preset` лишається запасним варіантом:
```jsonc
"weather": { "on": true, "out": 1769495655,   // ключ датчика вуличної t
             "base": 20.0, "nbase": 18.5,       // задана вдень / вночі при вуличній +10° і тепліше
             "k": 0.045,                        // уставка = base (nbase) + k·(10 − Tвул), не більше max
             "max": 22.5, "hyst": 0.3 }
```
Старі записи з `night` (зниження вночі) читаються як `nbase = base − night`.

ESP32-S3 (з 2.0.1): задана діє й без компенсації — межі = `base` / `nbase` ∓ `hyst`, компенсація (`on`) лише додає
морозну надбавку (не для заданої ≤ 5 °C — «не гріти»; без вуличних даних годину — без надбавки). Сторінка
налаштувань чотирьох меж більше не показує, але пише їх дзеркально (`base ∓ hyst`) для ESP32 на 1.1.x. Застосунок,
ще не збережений новою сторінкою: з `on: false` задана — середина меж, `hyst` — половина денної ширини, нічна
верхня межа ≥ 50 (старе «не гріти», напр. 0–80) — 5 °C.

### 3.5. Конфігурація

| Файл | Вміст |
|---|---|
| `settings.json` | Масив `settings[]`: `1` початок ночі, `2` початок дня, `3` широта, `4` довгота, `5` ім'я mDNS, `6` мова, `7` часовий пояс, `8` гучність сповіщень % (80), `9` гучність уночі % (30; обидві з 1.1.109, у старий файл дописуються самі; шкала квадратична, 80 % = колишнє зашите підсилення 0.8) |
| `security_settings.json` | **Секрет.** Wi-Fi SSID/пароль, OTA/UI PIN, Telegram chatId+token, Google token і ключ контролера (`SecuritySettings`; старий `weather.token` з 1.1.94 ігнорується) |
| `scheduler.json` | `events[]`: `startTime`/`endTime`, `controlKey`, `startAction`/`endAction`, `repeat` (`daily`/`custom`), `days[]`, `timeMode` (`duration`/`end`), `durationMinutes`. S3 з 2.0.1: `kind: "thermo"` — задана термостата на інтервал (`app` — id термостата, `appLabel`, `temp` 5–30 °C; без `controlKey`): щохвилини станом (переживає перезапуск, через північ теж), діє та, що почалась пізніше; морозна надбавка додається, `max` її не зрізає; після — знову день / ніч. Перемикач із `durationMinutes` через північ закінчується наступного дня |
| `solar.json` | `solar_arrays[]`: `design_power`, `max_ref_current` для кожної групи панелей |
| `hsettings.json` | Спадщина: кімнати опалення (`rooms[]` з `nodeId`, `day/night min/max`), розклад котла. Актуальна логіка — через `apps.json` |
| `debug_settings.json` | Маска тегів логування + `serialEnabled`/`sdEnabled` |
| `controllers.json` | `controllers[]`: `name`, `ip`, `host` (ім'я mDNS). Власне ім'я — за локальним IP. З 1.1.88 контролер раз на 10 хв шукає інші (служба `_domovyk._tcp`) і сам додає нові (`name` = `host`) або оновлює їхню IP |
| `icons.json` | `icons[]`: `c` — клас Font Awesome solid без `fa-`, `n` — назва в наборі (типову українську перекладає `i18n/en.json`, назва користувача показується як є). Вкладка «Мої» вікна вибору іконки (`iconpicker.js`, `/api/icons`, з 1.1.108); немає файлу — типовий набір із 53 іконок з `iconpicker.js` |
| `webhooks.json` | ESP32-S3 (з 2.0.1): `hooks[]` — `app` (id застосунку), `url`, `method` (`POST`/`GET`), `type` (`json`/`form`/`text`), `body` (шаблон ≤ 512 Б), `header` (один `Назва: значення`). Підстановки в `url` і `body`: `{text}` `{name}` `{state}` (`alert`/`normal`, для `device_control` — `on`/`off`) `{ts}` `{night}` `{v1}`…`{v4}` (значення умов), екранування — за типом вмісту. Надсилається на тривогу / норму (і вночі) та на зміну виходу `device_control`; успіх — HTTP 2xx/3xx, інакше повтор до 10 хв (`webhook.cpp`) |
| `controls.json` | Персистентний знімок `ControlEntry` (бажаний стан реле) |
| `google_commands.json` | Тимчасовий буфер команд із хмари (видаляється після обробки) |
| `google_ack.json` | Тимчасовий буфер підтверджень для відправки в хмару |

### 3.6. Логи (`/logs/*.csv`)

| Файл | Вміст | Ретенція |
|---|---|---|
| `log.csv` | Стан застосунків за поточну добу (`APPLICATIONS_LOG`) | до півночі |
| `DDMMYYa.csv` | Архів `log.csv` за добу (ротація опівночі) | 5 днів (`LOG_RETENTION_DAYS`) |
| `debug.csv` | Діагностичний лог (за увімкненими тегами) | до ротації за розміром |
| `debug_YYMMDD_HHMMSS.csv` | Архіви `debug.csv` | не чистяться автоматично |

---

## 4. Схема зв'язків

```mermaid
graph LR
    DT[device_types.json<br/>шаблони] -->|провізія| DEV[devices.json<br/>пристрої + ключі]
    PROV[provision.json<br/>кандидати] -->|підтвердження| DEV
    DEV -->|ключі params/controls| APPS[apps.json<br/>автоматизації]
    CAT[apps_catalog.json<br/>каталог типів] -->|шаблон| APPS
    APPS -->|inputs → getValue| CACHE[(cache RAM<br/>ValueEntry 100)]
    APPS -->|controls → setControlValue| CCACHE[(ControlEntry)]
    CCACHE -->|persist| CTRLJSON[controls.json]
    CACHE -->|/api/apps/status| UI[Веб-UI]
    CACHE -->|writeCloudPayload| CLOUD[Google Apps Script]
```
