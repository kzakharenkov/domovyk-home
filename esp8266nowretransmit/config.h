// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef CONF
#define CONF

// Налагоджувальний вивід у Serial (115200)
#define DEBUG_NOW

#define DS_READ_TOUT 2000       // пауза між вимірюваннями DS18B20, мс
#define DS_CONVERSION_TIME 800  // час перетворення DS18B20, мс

// Датчик подій: подію повторюємо, доки контролер не підтвердить (MSG_EVENT_ACK)
#define EVENT_ACK_WINDOW 1000   // мс: далі не чекаємо (старий контролер ACK не шле)
#define EVENT_RETRY_MIN 20      // мс: пауза між повторами випадкова — щоб не потрапляти щоразу
#define EVENT_RETRY_MAX 40      //     у ті самі вікна BLE-сканування контролера (кратні 100 мс)
#define EVENT_ACK_GRACE 30      // мс після ACK: команда OTA/INFO для вузла йде одразу за ним
#define NOCONFIG_AWAKE 3000     // мс: вузол без конфігурації чекає кнопку провізії (як імпульс U1)

// Пересилання подій датчиків і підтверджень контролера (1.0.22): лише вузли, що не сплять (не VER3).
// Копію шлемо з випадковою паузою, щоб копії кількох ретрансляторів не збігались в ефірі
#define FORWARD_DELAY_MIN 5     // мс
#define FORWARD_DELAY_MAX 30    // мс
#define FORWARD_QUEUE 4         // копій у черзі; повна — копію пропускаємо (контролер почує інших)

// ===== Варіант плати: має бути ввімкнений рівно один =====
// Можна задати й ззовні (-DVER1 при збірці arduino-cli), тоді типовий не діє
#if !defined(VER1) && !defined(VER3) && !defined(SOLAR)
//#define VER1  // Термостат
#define VER3    // Датчик дверей
//#define SOLAR // Вуличний датчик ESP-01: AHT10 + INA226 (сонце)
#endif

#ifdef VER1  // Термостат
  #define RELAY_PIN 2
  #define PROVISION_BUTTON 0
  #define RELAY_EXIST
  #define DS_PIN 3
  // Тип у HELLO (device_types.json): 3 — «ESP Relay». Було 2 — це «KWS Meter» (RS-485): майстер показував реле
  // як лічильник і додав би з параметрами лічильника (2026-12-08)
  #define DEVICE_TYPE 3
#endif

#ifdef VER3  // Датчик дверей
  // GPIO2 — SENS_EN: живлення виносного датчика на J3 через Q8 AO3403 (LOW — увімкнено). Раніше тут лишався
  // «реле» зі старого варіанта (HIGH на старті) — Q8 був закритий, DS18B20 на J3 без живлення (2026-12-07)
  #define SENS_EN_PIN 2
  #define PROVISION_BUTTON 16
  #define DS_PIN 13
  #define DS_CONV_10BIT 200   // мс: вимір DS18B20 з 10-бітною точністю (0,25 °C), за даташитом 187,5

  #define POWER_PIN 12        // DONE U1 TPL5110; HIGH через D3 тримає EN U5 (провізія)
  #define CONTACT_PIN 14

  // Що підключено до контакту. Поки тип не читається з R36/R37 (SDA/SCL) — задається тут
  #define SENSOR_DOOR  1      // контакт дверей J2: шле стан контакту
  #define SENSOR_SHOCK 2      // датчик струсу SW5 («кіт»): шле лише факт події
  #define SENSOR_LEAK  3      // протікання: XKC-Y26-NPN на J3, U1 у режимі таймера (R34, R1 47 к ≈ 6 хв)
  #define SENSOR_KEYS  4      // ключниця (плата рев. G): гачки на J4, U6 74LVC86 → schock, U1 — таймер ~1 год
  // Можна задати й ззовні (-DSENSOR_KIND=1 при збірці). Образ для сайту — SENSOR_DOOR: детектор подій
  // контролера (appdetector) зважає лише на факт пакета, тож той самий образ годиться і для «кота»
  #ifndef SENSOR_KIND
  #define SENSOR_KIND SENSOR_SHOCK
  #endif

  #if SENSOR_KIND == SENSOR_LEAK
    // Тип у HELLO (device_types.json): 4 — «Leak sensor» (val0 — вода, val1 — батарея)
    #define DEVICE_TYPE 4
    // XKC-Y26-NPN: вихід NPN, LOW — рідина є (R17 підтягує до SENS_VCC). Відгук за даташитом 500 мс
    #define LEAK_SETTLE_MS  800   // від подачі живлення до першого зчитування
    #define LEAK_SAMPLES    5     // зчитувань за пробудження; «вода» — якщо LOW у більшості
    #define LEAK_SAMPLE_MS  40    // пауза між зчитуваннями
  #elif SENSOR_KIND == SENSOR_KEYS
    // Тип у HELLO (device_types.json): 5 — «Key holder». val0 — біти «ключ на гачку», val1 — батарея,
    // val2 — біти зайнятих слотів (+256 — новий ключ не вмістився); контролер розкладає val0 на key1…key8
    #define DEVICE_TYPE 5

    // Звідки стан гачків. Можна задати й ззовні (-DKEYS_SOURCE=2)
    #define KEYS_GPIO    1      // рев. G: 4 гачки на J4, ключ замикає лінію на GND (LOW — ключ на місці)
    #define KEYS_DS18B20 2      // запасний: свій DS18B20 на кожному гачку (J3), кнопка гачка розриває його DQ
    #ifndef KEYS_SOURCE
    #define KEYS_SOURCE KEYS_GPIO
    #endif

    #define KEY_SLOTS    8      // стільки ключів знає контролер (key1…key8)
    #define KEY_NO_ROOM  256    // + до val2: новий ключ не вмістився в слоти

    #if KEYS_SOURCE == KEYS_GPIO
      // K1…K4 на J4: GPIO4 (SDA), GPIO5 (SCL), GPIO14, GPIO13 (DS). Читаються через діоди D9–D12 з INPUT_PULLUP;
      // GPIO13 підтягує ще й R17 — від SENS_VCC, тож SENS_EN на час читання вмикаємо
      #define KEY_PINS      {4, 5, 14, 13}
      #define KEY_COUNT     4
      #define KEY_SETTLE_MS 5     // мс від увімкнення підтяжок до першого зчитування
      #define KEY_SAMPLES   5     // зчитувань; «ключ на місці» — якщо LOW у більшості (брязкіт контакту)
      #define KEY_SAMPLE_MS 2
    #else
      // ROM кожного DS18B20 — у своєму слоті EEPROM (після конфігурації вузла). Провізія слоти не скидає,
      // звільняє їх контролер командою CMD_KEY_FREE (позначка «Звільнити» на сторінці пристроїв)
      #define KEY_EEPROM_ADDR 64
      #define EEPROM_SIZE     (KEY_EEPROM_ADDR + 4 + KEY_SLOTS * 8)
      #define KEY_SEARCH_MAX  12   // стільки ROM максимум шукаємо на шині за пробудження
      #define KEY_FREE_WAIT   200  // мс після ACK події: чекаємо CMD_KEY_FREE (контролер шле його слідом)
    #endif
  #else
    #define DEVICE_TYPE 0
  #endif

  // Напруга батареї: дільник R24/R25 (1 М / 220 к) на ADC. З рев. E від 2026-11-11 він живиться
  // від EN — є лише, поки модуль увімкнений (у провізії EN тримає D3 від GPIO12 — там ~3,0 В)
  #define BATTERY_ADC_RATIO (1220.0f / 220.0f)

  // Після передачі батарея з великим внутрішнім опором (холод, розряд) різко відновлюється:
  // затвори Q2/Q6 відстають, транзистор відкривається, C12 тримає DELAY/M_DRV. DONE у цей момент
  // U1 приймає, а після нього бачить «ручне ввімкнення» — і будить модуль знову. Тож перед DONE
  // радіо вимкнене стільки, щоб усе заспокоїлось (Q2/Q6 ≤ ~120 мс + C12·R1 ~75 мс)
  #define POWER_SETTLE_MS 300

  // Стільки перезапусків поспіль одразу після власного вимкнення — далі модуль не вмикає радіо,
  // лише знімає живлення (захист батарей від зациклення; скидається після довшого знеструмлення)
  #define QUICK_WAKE_LIMIT 5
#endif

// Розмір емуляції EEPROM: конфігурація вузла (provision.cpp) — на початку. Усі begin() — з тим самим
// розміром: commit() пише лише стільки байтів, решта сектора після нього пропадає
#ifndef EEPROM_SIZE
#define EEPROM_SIZE 64
#endif

#ifndef VER3
#define EVENT_FORWARD
#endif

#ifdef SOLAR  // Вуличний датчик на ESP-01: температура/вологість AHT10, струм панелі INA226
  // На ESP-01 вільні лише GPIO0/GPIO2, тож кнопка провізії ділить GPIO0 із SDA.
  // Кнопку слухаємо лише перші PROVISION_WINDOW мс після ввімкнення, до старту I2C:
  // інакше завислий датчик, що тримає SDA в нулі, «натискав» би її (BUG-32)
  #define PROVISION_BUTTON 0
  #define PROVISION_WINDOW 8000
  #define I2C_SDA 0
  #define I2C_SCL 2
  #define DEVICE_TYPE 0

  #define AHT_INTERVAL   10000   // мс між вимірюваннями AHT10
  #define INA_INTERVAL   5000    // мс між вимірюваннями INA226
  #define SOLAR_STATE_INTERVAL 300000  // мс: STATE і без опитування (як стара прошивка)
  #define SENSOR_FAILS_REINIT 3  // невдач поспіль — відновити шину й переініціалізувати

  #define INA_ADDR       0x40
  #define INA_MAX_CURRENT 0.16   // А — малий еталонний модуль «датчик сонця»
  #define INA_SHUNT      0.5     // Ом
#endif

#endif
