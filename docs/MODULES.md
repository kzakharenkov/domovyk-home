# Довідник модулів (`main/`)

Скетч `main.ino` підключає чотири агрегувальні заголовки: `core.h`, `drivers.h`,
`web.h`, `app.h`. Нижче — усі модулі за групами.

---

## Ядро (`core.h`)

| Модуль | Призначення | Ключові функції |
|---|---|---|
| `sd_manager` | Ініціалізація SD (SPI 14/27/13/15), утиліти читання JSON-масивів файлами, атомарний запис | `initSD`, `parseJsonArrayFromFile`, `saveControllers` |
| `data` | Кеш значень (`ValueEntry cache[60]`) і керувань (`ControlEntry`), система ключів/хешів, завантаження `settings.json` | `setValue`/`getValue`, `setControlValue`/`getControlValue`, `makeKey`, `makeDataKey`, `hash32`, `appIdHash`, `HandleControlsCache`, `loadSettings` |
| `time_manager` | NTP-синхронізація, денний/нічний режим, розклади котла/поливу, контроль часу насоса | `SyncInternetTime`, `isNightHours`, `isTimeValid`, `handleBoilerSchedule`, `checkPumpTime` |
| `rtc` | Зовнішній RTC по I²C (`RTClib`), fallback часу без інтернету | `rtcInit`, `rtcLoadToSystem`, `rtcSaveFromSystem`, `rtcPeriodicSync` |
| `wifi_manager` | Сканування/вибір мережі, FTP | `Get_networks`, `setupftp` |
| `notification` | Автомат сповіщень по alert-id, черга Telegram, межі спрацювання | `updateNotification`, `processNotifications`, `tgEnqueue`, `telegramProcess`, `loadTelegramConfig` |
| `audio_notify` | Черга та програвання WAV-сповіщень із SD (I²S/DAC) | `audioEnqueue`, `audioNotifyLoop`, `isAudioRunning` |
| `log` | Історичні CSV-логи (кімнати, застосунки), ретенція 5 днів | `loggerTick`, `logRoomsToSD`, `cleanupOldLogs`, `restoreLogState` |
| `debug_log` | Тегове діагностичне логування (Serial + SD), маска у `debug_settings.json`. Рядки копляться в RTC-буфері 2 КБ (переживає креш і `ESP.restart()`) і пишуться на SD пачкою з loop: раз на 30 с, при ¾ буфера, при зникненні 220 В | `debugLog`, `initDebugLogBuffer`, `debugLogTick`, `debugLogFlush`, `loadDebugSettings`, `saveDebugSettings`, `isLogEnabled`, `heapOkForHeavyTask`, `heapReportTick`, `rtcCrc32` |
| `heap_guard` | Захист від фрагментації heap: largest < 32 КБ безперервно 20 хв → рестарт у безпечний момент; перший за 6 год — тихий (без TG), повторний — з повідомленням про ймовірний витік. Позначка в RTC-пам'яті | `heapGuardInit`, `heapGuardTick`, `heapGuardSilentBoot`, `heapGuardRepeatCount`, `heapGuardRestarts24h`, `heapGuardMedian` |
| `memory_status` | Стан пам'яті для сторінок додавання: слоти кешу значень (зайняті/зарезервовані з `devices.json` + `solar_state`), світлофор за медіаною heap і рестартами, `GET /api/system/memory`. На сторінках — `memstatus.js` | `cacheSlotsUsed`, `cacheSlotsReserved`, `memoryStatusInvalidate`, `memoryLevel`, `setupMemoryApi` |
| `linkstat` | Якість зв'язку бездротових пристроїв у ОЗП (до 40, без SD): RSSI останніх 8 пакетів ESP-NOW / реклам BLE-міток / з'єднань BMS, коли чули, пропущені опитування ESP-NOW (останні 16) | `linkRssi`, `linkPollSent`, `linkAnswered`, `linkAlive`, `writeLinkStatsJson` |
| `extdata` | Зовнішні REST-пристрої: `/api/data`, вибір параметрів пакета (`rest_map.json`), токен, зразок | `setupRestApi`, `processRestData`, `restConfigInvalidate`, `restParamInfo` |

---

## Драйвери (`drivers.h`)

| Модуль | Призначення | Ключові функції |
|---|---|---|
| `espnow_manager` | ESP-NOW-мережа: шифровані пакети `EspNowPacketV3`, опитування, реле, черга Rx/Tx, керування вузлами | `espnowInit`, `sendPoll`, `sendRelay`, `handlePolling`, `processEspNowPackets`, `sendPacketV3`, `upsertNode(Str)` |
| `EspNowCrypto` | Шифрування/розшифрування payload ESP-NOW (потокове, ключ LMK + nonce), AES-128-CTR для OTA, CRC16 | `encryptPayload`, `decryptPayload`, `aesCtrCrypt`, `generateNonce`, `crc16` |
| `node_ota` | OTA ESP-NOW-вузлів: слоти OTA/INFO у RAM, прийом .bin (маркер, MD5), одноразовий токен, `fw` у devices.json, API `/api/node/*` | `setupNodeOtaApi`, `nodeOtaLoop`, `nodeOtaOnRx`, `nodeOtaOnInfo` |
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
| `web_server` | `ESPAsyncWebServer`: реєстрація всіх `/api/*`, статика з SD, mDNS, OTA, PIN-автентифікація, guard-фільтри шляхів, історія, налаштування | `setupWebServer`, `startMDNS`, `setupOTAAsync`, `checkUiAuth`, `staticGuard`, `handleGetSettings`/`handleSaveSettings`, `isInternetAvailable` |
| `server_applications` | API застосунків: каталог, список, статус, дамп кешу, історія; диспетчер `handleAppByType` + таблиця `handlers[]`; хелпери потокового JSON | `setupApplicationApi`, `handleAppByType`, `handleAppStatus`, `writeStatusJson`/`writeValuesJson`/`writeControlsJson` |
| `server_device_provision` | API пристроїв та провізії: список вузлів, скан, статус, додавання/видалення пристроїв та кандидатів | `SetupDeviceAPI`, `setupProvisionListApi`, `SetupProvisionAddAPI`, `SetupDeviceSaveAPI`, `SetupDeviceDeleteAPI` |
| `schedularAPI` | API планувальника + виконання подій за розкладом | `setupScheduarAPI`, `handleScheduler`, `saveSchedulerJson`, `writeSchedulerJson` |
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
| `appvaluecontrol` | `value_control` | Сповіщення, коли значення виходить за `hlimit`/`llimit`. Використовується для дверей, тиску котла, батареї інвертора, міток тощо. Необов'язковий вихід `controls.output` (з 1.1.68) повторює тривогу (`preset.invert` — навпаки), команда — лише на зміну стану. Для `view: "card"` віддає `meta` (значення з переходом на графік, межі, стан виходу) — картка показує лише його |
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
| `main.ino` | `setup()` + `loop()` зі скінченним автоматом (див. [ARCHITECTURE.md](ARCHITECTURE.md)) |
| `version.h` | `FW_NAME`, `FW_VERSION`, `FW_BUILD_DATE` |
| `opermodes.h` | `enum OperationMode`, часові константи режимів |
| `core_queue.h` | Шаблонна кільцева черга `Queue<T, N>` (потокобезпечна для ISR) |
| `main.ino.esp32.bin` | Скомпільований бінарник (артефакт для OTA, оновлюється вручну) |
