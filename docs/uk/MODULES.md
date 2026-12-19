# Довідник модулів (`controller_s3/`)

> English: [../MODULES.md](../MODULES.md)

> **Контролер: ESP32-S3, прошивка 2.x (`controller_s3/`).** SD-карти немає: конфіги, веб-сторінки, звуки й
> журнали живуть у LittleFS у флеші модуля (розділ 7,9 МБ). Багато назв за історичною звичкою кажуть «SD»
> (`sd_manager`, `SdLock`, `sdReplaceFile`, `/api/sdfill/*`) — читайте їх як «файлова система».
> Версії 1.1.x нижче — попередня прошивка для ESP32, з якої виросла лінія 2.x.

Скетч `controller_s3.ino` підключає чотири агрегувальні заголовки: `core.h`, `drivers.h`,
`web.h`, `app.h`. Нижче — усі модулі за групами.

---

## Ядро (`core.h`)

| Модуль | Призначення | Ключові функції |
|---|---|---|
| `sd_manager` | Монтування LittleFS (назва історична), утиліти читання JSON-масивів файлами, атомарний запис | `initSD`, `parseJsonArrayFromFile`, `saveControllers` |
| `data` | Кеш значень (`ValueEntry cache[100]`) і керувань (`ControlEntry`), система ключів/хешів, завантаження `settings.json` | `setValue`/`getValue`, `setControlValue`/`getControlValue`, `makeKey`, `makeDataKey`, `hash32`, `appIdHash`, `HandleControlsCache`, `loadSettings` |
| `time_manager` | NTP-синхронізація, денний/нічний режим, розклади котла/поливу, контроль часу насоса | `SyncInternetTime`, `isNightHours`, `isTimeValid`, `handleBoilerSchedule`, `checkPumpTime` |
| `rtc` | Зовнішній RTC по I²C (`RTClib`), fallback часу без інтернету | `rtcInit`, `rtcLoadToSystem`, `rtcSaveFromSystem`, `rtcPeriodicSync` |
| `wifi_manager` | Сканування/вибір мережі, FTP; перевірка живості мережі (1.1.100): ping роутера раз на 30 с прямо з циклу (сирий сокет, без задачі); 6 невдач поспіль при «Wi-Fi підключено» → перепідключення Wi-Fi, ще 6 → рестарт; поки роутер жодного разу не відповів — нічого не робить | `Get_networks`, `setupftp`, `netCheckTick` |
| `notification` | Автомат сповіщень по alert-id, черга Telegram, межі спрацювання | `updateNotification`, `processNotifications`, `tgEnqueue`, `telegramProcess`, `loadTelegramConfig` |
| `audio_notify` | Черга та програвання WAV-сповіщень із флешу (I²S, MAX98357A) | `audioEnqueue`, `audioNotifyLoop`, `isAudioRunning` |
| `log` | Історичні CSV-логи (кімнати, застосунки), ретенція 5 днів | `loggerTick`, `logRoomsToSD`, `cleanupOldLogs`, `restoreLogState` |
| `debug_log` | Тегове діагностичне логування (Serial + файл), маска у `debug_settings.json`. Рядки копляться в RTC-буфері 2 КБ (переживає креш і `ESP.restart()`) і пишуться у флеш пачкою з loop: раз на 30 с, при ¾ буфера, при зникненні 220 В. Сторож головного циклу (1.1.99): Task WDT стежить лише за idle CPU0, тож `loop()`, що мовчить 120 с, перезапускає окрема задача з найвищим пріоритетом (не `esp_timer`: його задача спільна з таймерами Wi-Fi і стоїть разом з ними); останній виконаний крок `HEAP_STEP` — у лозі після старту; 5 хв без повного проходу звичайного режиму (цикл крутиться, але виходить раніше — аудіо, `wifiClientBusy`) — теж рестарт із причиною; сама задача-сторож — під апаратним Task WDT | `debugLog`, `initDebugLogBuffer`, `debugLogTick`, `debugLogFlush`, `loadDebugSettings`, `saveDebugSettings`, `isLogEnabled`, `heapOkForHeavyTask`, `heapReportTick`, `rtcCrc32`, `loopWatchStart`/`Beat`/`Step` |
| `heap_guard` | Захист від фрагментації heap: largest < 32 КБ безперервно 20 хв → рестарт у безпечний момент; перший за 6 год — тихий (без TG), повторний — з повідомленням про ймовірний витік. Позначка в RTC-пам'яті Аварійний рівень (1.1.99): найбільший блок < 2 КБ безперервно 2 хв — рестарт одразу (з 1.1.100 — 4 КБ: при ~2,3 КБ мережа вже лежала). | `heapGuardInit`, `heapGuardTick`, `heapGuardSilentBoot`, `heapGuardRepeatCount`, `heapGuardRestarts24h`, `heapGuardMedian` |
| `memory_status` | Стан пам'яті для сторінок додавання: слоти кешу значень (зайняті/зарезервовані з `devices.json` + `solar_state`), світлофор за медіаною heap і рестартами, `GET /api/system/memory`. На сторінках — `memstatus.js` | `cacheSlotsUsed`, `cacheSlotsReserved`, `memoryStatusInvalidate`, `memoryLevel`, `setupMemoryApi` |
| `linkstat` | Якість зв'язку бездротових пристроїв у ОЗП (до 40, без файлів): RSSI останніх 8 пакетів ESP-NOW / реклам BLE-міток / з'єднань BMS, коли чули, пропущені опитування ESP-NOW (останні 16) | `linkRssi`, `linkPollSent`, `linkAnswered`, `linkAlive`, `writeLinkStatsJson` |
| `web_static` | Файли по HTTP по одному (1.1.99): статика сайту з `/web` і JSON-файли API чекають у черзі, не відкриваючи файла; ETag + 304; 503 через 30 с або коли чекають понад 12; захисник пам'яті (503 на будь-який запит, коли heap майже вичерпано) |
| `battmon` | Батареї датчиків (1.1.98): пристрої з `battThr` у `devices.json`, напруга з `val1`; нижче порогу — повідомлення в Telegram раз на добу і лічильник `battLow` для головної | `battMonTick`, `battMonInvalidate`, `battMonLowCount` |
| `cloudsync` | Обмін з Google Apps Script раз на 60 с (підключається в `controller_s3.ino` напряму): знімок стану, команди й ACK, ланцюг редіректів через `ESP_SSLClient`, прапорець `wifiClientBusy`; прогноз Open-Meteo по HTTP зі своєї IP за командою хмари | `processCloudSync`, `writeCloudPayload`, `processGoogleCommands`, `sendGoogleCommandAck`, `processForecastFetch` |
| `extdata` | Зовнішні REST-пристрої: `/api/data`, вибір параметрів пакета (`rest_map.json`), токен, зразок | `setupRestApi`, `processRestData`, `restConfigInvalidate`, `restParamInfo` |

---

## Драйвери (`drivers.h`)

| Модуль | Призначення | Ключові функції |
|---|---|---|
| `espnow_manager` | ESP-NOW-мережа: шифровані пакети `EspNowPacketV3`, опитування, реле, черга Rx/Tx, керування вузлами | `espnowInit`, `sendPoll`, `sendRelay`, `handlePolling`, `processEspNowPackets`, `sendPacketV3`, `upsertNode(Str)` |
| `EspNowCrypto` | Шифрування/розшифрування payload ESP-NOW (потокове, ключ LMK + nonce), AES-128-CTR для OTA, CRC16 | `encryptPayload`, `decryptPayload`, `aesCtrCrypt`, `generateNonce`, `crc16` |
| `node_ota` | OTA ESP-NOW-вузлів: слоти OTA/INFO у RAM, прийом .bin (маркер, MD5), одноразовий токен, `fw` у devices.json, API `/api/node/*` | `setupNodeOtaApi`, `nodeOtaLoop`, `nodeOtaOnRx`, `nodeOtaOnInfo` |
| `improv` | Improv Wi-Fi через USB-роз'єм «UART»: сторінка «Прошити» (ESP Web Tools) одразу передає мережу й пароль; копія Wi-Fi у NVS | `improvLoop`, `wifiCredsFromNvs`, `wifiConfigured` |
| `sdfill` | Автонаповнення й відновлення файлів з підписаного релізу: `manifest.json` + `manifest.sig` (ECDSA P-256), SHA-256 кожного файлу, шляхи за списком у прошивці; конфіги користувача лише створюються з шаблону. Порожня карта — режим наповнення без BLE/хмари/застосунків | `sdFillInit`, `sdFillTick`, `sdFillStart`, `sdFillSetupMode`, `sdFillStatusJson` |
| `provision` | Черги кандидатів (ESP/DS/RS485/BLE), вікно провізії, побудова записів пристроїв із шаблонів типів | `enqueue*Candidate`, `processCandidateQueue`, `startProvisioning`, `ensureSystemDevices`, `buildDeviceFromType` |
| `bmsble` | Читання BMS інвертора по BLE (`NimBLE`), автомат `BMS_*`, парсинг кадрів, CRC; параметри `SOC` (байт 173) і `temp` — температура батареї, максимум із датчиків T1/T2 (байти 162/164, int16 LE × 0,1 °C); при старті дописує `temp` у BMS, провізовані до 1.1.51 | `initBmsBle`, `processAllBms`, `getLastBmsSoc`, `GetBMSstate` |
| `BLEtags` | Виявлення presence-міток по BLE (присутність/відсутність) | `readBlePresence`, `processBlePresence` |
| `ds` | DS18B20 по OneWire (GPIO 4), неблокуюча конверсія, сканування шини | `processDsBus`, `scanDsSensors`, `dsReadSingle` |
| `kwsRS485` | Лічильники енергії KWS по RS485/Modbus (`ModbusMaster`), кількість не обмежена (стеля — слоти кешу), опитування по одному за виклик, пауза під час звуку; перемикання реле | `initKwsBus`, `readKws`, `queueKwsSwitch`, `switchKws`, `scanKwsCandidates` |
| `io` | Світлодіоди статусу/помилки, детектор мережі, `delayElapsed`/`blinkLed` | `setupStatusLed`, `blinkLed`, `setupmainsdetector` |
| `extcontrol` | Відправка команд на зовнішній сервіс керування (HTTP), черга | `sendRemoteCommand`, `QRemoteCommand`, `processRemoteCommands` |
| `mainsmonitor` | Логіка детекторів 220 В / УЗО з дебаунсом, читання GPIO | `processMainsLogic`, `readGPIO` |
| `measurement` | Структури кімнат/статусів/керувань, фільтрація температури (медіана + EMA), лічильник мотогодин | `filterTemperature`, `updateSensorValue`, `handlemains`, `median` |

---

## Веб (`web.h`)

| Модуль | Призначення | Ключові функції |
|---|---|---|
| `web_server` | `ESPAsyncWebServer`: реєстрація всіх `/api/*`, статика, mDNS, OTA, PIN-автентифікація, guard-фільтри шляхів, історія, налаштування | `setupWebServer`, `startMDNS`, `setupOTAAsync`, `checkUiAuth`, `staticGuard`, `handleGetSettings`/`handleSaveSettings`, `isInternetAvailable` |
| `server_applications` | API застосунків: каталог, список, статус, дамп кешу, історія; диспетчер `handleAppByType` + таблиця `handlers[]`; хелпери потокового JSON | `setupApplicationApi`, `handleAppByType`, `handleAppStatus`, `writeStatusJson`/`writeValuesJson`/`writeControlsJson` |
| `server_device_provision` | API пристроїв та провізії: список вузлів, скан, статус, додавання/видалення пристроїв та кандидатів | `SetupDeviceAPI`, `setupProvisionListApi`, `SetupProvisionAddAPI`, `SetupDeviceSaveAPI`, `SetupDeviceDeleteAPI` |
| `schedularAPI` | API планувальника + виконання подій за розкладом | `setupScheduarAPI`, `handleScheduler`, `saveSchedulerJson`, `writeSchedulerJson` |
| `voice_ota` | OTA голосового вузла «Клавдія»: образ кладеться на контролер (`update.html`), нода забирає його сама; на ESP32-S3 образ 2,3 МБ у флеш не вміщається — Клавдію оновлюють з її власної сторінки | `setupVoiceOtaApi` |
| `securityApi` | API безпекових налаштувань (Wi-Fi, PIN, токени) `security_settings.json` | `securityApiSetup`, `loadSecuritySettings`, `saveSecuritySettings` |

> Ендпойнти реєструються також у `web_server.cpp` напряму (діагностика, логи, ФС,
> історія, контролери) — повний перелік у [HTTP-API.md](HTTP-API.md).

---

## Застосунки (`app.h`)

Кожен застосунок: власна `struct *State`, `std::vector<*State>` у пам'яті, прапорець
`*Dirty` для перезавантаження з `apps.json`, `process*Logic()` у циклі та
`handle*()` для серіалізації стану в API.

| Модуль | `typeId` | Логіка |
|---|---|---|
| `appvaluecontrol` | `value_control` | Тривога за умовами (з 1.1.110): до 4 «вхід — порівняння — поріг», усі (І) або будь-яка (АБО), затримки тривоги й норми, повідомлення «немає даних»; старий формат `hlimit`/`llimit` читається як «будь-яка». Використовується для дверей, тиску котла, батареї інвертора, міток тощо. Необов'язковий вихід `controls.output` (з 1.1.68) повторює тривогу (`preset.invert` — навпаки), команда — лише на зміну стану. Для `view: "card"` віддає `meta` (рядок на кожен вхід із переходом на графік, стан виходу; старий формат — значення й межі) — картка показує лише його |
| `apptimecontrol` | `time_control_value` | Сповіщення, коли пристрій (напр. насос) працює довше за `time` хвилин без перерви |
| `appcarCharger` | `charger` | Керування реле зарядки електромобіля; оцінка SOC за потужністю/температурою, прогноз ETA (`forecastRemaSOC`), затримка стабілізації мережі, ретраї старту |
| `appthermostat` | `thermostat` | Термостат із денним/нічним гістерезисом (`dhlimit/dllimit/nhlimit/nllimit`); керування клапаном і котлом (головки NC: відкрито = напруга; котел стоїть — усі клапани закриті; клапан необов'язковий — `controls.valve = 0` («Відсутній» у `application.html`): кімната лише вмикає котел, після рестарту запит тепла такої кімнати відновлюється зі збереженого стану котла); групування (`group.id`); погодна компенсація `weather` — межі з вуличної t, згладженої за 12 год; провітрювання — кнопка в картці на `index.html` (`POST /api/thermostat/airing`): 15 хв кімната тепла не просить і клапан закритий, стан лише в RAM (`airingUntil`), повторне натискання скасовує; кінець провітрювання — сповіщення з блоку `alert` (Telegram і звук, нормалізація; скасоване вручну — мовчки, `dropNotification`); «Мені холодно» — кнопка там само (`POST /api/thermostat/warm`, голосом — дія `warm` voicenode): кімната просить тепла (клапан і котел) поза межами, доки не нагріється на +1 °C від моменту натискання (не вище 24 °C), не мине 60 хв, датчик не замовкне на 10 хв, не скасують, не почнеться провітрювання чи не вимкнуть термостат; далі — гістерезис від поточної t; лише в RAM (`warmUntil`, `warmTo`) |
| `appsolar` | `solar_state` | Оцінка потужності панелей: `power = design_power * clamp(measured_current / max_ref_current, 0, 1.2)`; підсумкова енергія |
| `appdevicecontrol` | `device_control` | Простий ручний перемикач реле (полив, котел) без датчика |
| `appdetector` | `event_detector` | Детектор подій: подія — прихід пакета від датчика (змінився `lastSuccessTs` вхідного параметра), значення не важливе. Стан «подія» триває `holdTime` с від останнього пакета; `alert` як у `value_control`. Картка завжди `online` — датчик подій більшість часу мовчить |

---

## Точка входу

| Файл | Вміст |
|---|---|
| `controller_s3.ino` | `setup()` + `loop()` зі скінченним автоматом (див. [ARCHITECTURE.md](ARCHITECTURE.md)) |
| `version.h` | `FW_NAME`, `FW_VERSION`, `FW_BUILD_DATE` |
| `opermodes.h` | `enum OperationMode`, часові константи режимів |
| `core_queue.h` | Шаблонна кільцева черга `Queue<T, N>` (потокобезпечна для ISR) |
| `partitions.csv` | Таблиця розділів: 2 × 4 МБ програми (OTA) + 7,9 МБ LittleFS |
