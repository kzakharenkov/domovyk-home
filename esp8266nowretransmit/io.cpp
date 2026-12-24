// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <espnow.h>
#include "io.h"
#include "ds.h"   // sensorEnd() — живлення J3 перед вимкненням
#include "keys.h"
#include "esp_now_manager.h"
#include "provision.h"
#include "config.h"

bool relayState = true;

void init_relay()
{
#ifdef RELAY_EXIST
    pinMode(RELAY_PIN, OUTPUT);
    digitalWrite(RELAY_PIN, relayState);
#endif
}

void setRelay()
{
#ifdef RELAY_EXIST   // без реле пін може бути зайнятий (SOLAR: GPIO2 — це SCL)
    digitalWrite(RELAY_PIN, relayState);
#endif
#ifdef DEBUG_NOW
    Serial.print("Relay state:");
    Serial.println(relayState);
#endif
}

// Датчик подій (ревізія E): живлення вмикає U1 TPL5110 (DRV → Q7 → EN U5), POWER_PIN —
// його DONE, до setup() у третьому стані (R38 тримає LOW). HIGH на POWER_PIN через D3 сам
// тримає EN: setup() виставляє його першим ділом, і живлення не зникає, доки не скажемо
// (подія, провізія, OTA). Фронт LOW→HIGH U1 сприймає як DONE — тоді EN тримає лише D3
void power_control(int state)
{
#ifdef VER3
    pinMode(POWER_PIN, OUTPUT);
    digitalWrite(POWER_PIN, state);
#endif
}

#ifdef VER3
// Лічильник перезапусків після таймауту в RTC-пам'яті. Переживає не лише перезапуск ESP,
// а й коротке знеструмлення (C4 розряджається ~1 с), тож новий старт за ним не розпізнати —
// подію шлемо на кожному старті, повтори склеює event_detector. Зміщення 40 — після запису OTA (32..).
#define POWER_RTC_OFFSET 40
#define POWER_OFF_MAGIC 0x504F4646UL   // "POFF" — живлення знімається
#define POWER_RELATCH_MAGIC 0x524C5443UL  // "RLTC" — перезапуск після таймауту
#define POWER_DONE_PULSE 10             // мкс HIGH на DONE (за даташитом ≥ 100 нс)
#define POWER_DONE_REPEAT 50            // мс: DONE ігнорується, поки DELAY/M_DRV = HIGH (~0,2 с після події)
#define POWER_OFF_TIMEOUT 6000          // мс: без DONE U1 сам знімає DRV за інтервалом R1 (2,8 с)
#define POWER_RELATCH_MAX 2             // стільки перезапусків поспіль без справжнього знеструмлення

struct PowerOffMark
{
    uint32_t magic;
    uint32_t relatch;   // скільки разів поспіль перезапускались після таймауту
};

static void writePowerMark(uint32_t magic, uint32_t relatch)
{
    PowerOffMark m = {magic, relatch};
    ESP.rtcUserMemoryWrite(POWER_RTC_OFFSET, (uint32_t*)&m, sizeof(m));
}

// DONE для U1: фронт LOW→HIGH. HIGH одразу знімається — через D3 він сам тримає EN U5
static void sendDone()
{
    pinMode(POWER_PIN, OUTPUT);
    digitalWrite(POWER_PIN, LOW);
    delayMicroseconds(POWER_DONE_PULSE);
    digitalWrite(POWER_PIN, HIGH);
    delayMicroseconds(POWER_DONE_PULSE);
    digitalWrite(POWER_PIN, LOW);
}

// Шле DONE, поки не зникне живлення: U1 ігнорує його, поки DELAY/M_DRV ще HIGH після
// події. Якщо модуль живий довше POWER_OFF_TIMEOUT, EN тримає щось, крім U1 (M_DRV
// утримується контактом), — перезапуститись і надіслати стан. Ліміт повторів — на випадок,
// коли EN застряг через витік.
static void waitPowerLoss(uint32_t relatch)
{
    uint32_t start = millis();
    uint32_t lastDone = 0;
    for (;;)
    {
        if (lastDone == 0 || millis() - lastDone >= POWER_DONE_REPEAT)
        {
            sendDone();
            lastDone = millis();
        }
        // Кнопку провізії натиснули, поки модуль живий (живлення не від U1 — адаптер на J1, або ще
        // тримається): перезапуск — setup() побачить кнопку й піде в провізію. Без цього від адаптера
        // кнопка працювала лише першу секунду після старту (2026-12-06). Позначку знімаємо — це не
        // «швидкий перезапуск» після власного вимкнення
        if (digitalRead(PROVISION_BUTTON) == LOW)
        {
            writePowerMark(0, 0);
            Serial.println("Provision button: restart");
            Serial.flush();
            ESP.restart();
        }
        if (relatch < POWER_RELATCH_MAX && millis() - start > POWER_OFF_TIMEOUT)
        {
            writePowerMark(POWER_RELATCH_MAGIC, relatch + 1);
            Serial.println("Still alive, restart");
            Serial.flush();
            ESP.restart();
        }
        delay(5);
    }
}

// Лічильник повторів зберігається, лише поки модуль не знеструмлювався
static uint32_t readRelatchCount()
{
    PowerOffMark m;
    if (!ESP.rtcUserMemoryRead(POWER_RTC_OFFSET, (uint32_t*)&m, sizeof(m))) return 0;
    if (m.magic != POWER_RELATCH_MAGIC || m.relatch > POWER_RELATCH_MAX) return 0;
    return m.relatch;
}

// Швидкі перезапуски: позначка POWER_OFF_MAGIC пережила знеструмлення — отже, воно було коротким
// (RTC-пам'ять живе, поки не сів C4). Лічильник поруч, зі своєю позначкою.
#define QUICK_RTC_OFFSET 44
#define QUICK_MAGIC 0x51574B45UL        // "QWKE"

struct QuickWakeMark
{
    uint32_t magic;
    uint32_t count;
};

static uint32_t quickWakes = 0;

void quickWakeCheck()
{
    PowerOffMark m;
    bool shortOff = ESP.rtcUserMemoryRead(POWER_RTC_OFFSET, (uint32_t*)&m, sizeof(m)) &&
                    m.magic == POWER_OFF_MAGIC;
    QuickWakeMark q;
    bool counted = ESP.rtcUserMemoryRead(QUICK_RTC_OFFSET, (uint32_t*)&q, sizeof(q)) &&
                   q.magic == QUICK_MAGIC;

    quickWakes = shortOff ? (counted ? q.count + 1 : 1) : 0;

    q = {QUICK_MAGIC, quickWakes};
    ESP.rtcUserMemoryWrite(QUICK_RTC_OFFSET, (uint32_t*)&q, sizeof(q));
    // позначку знято: наступний старт рахується швидким, лише якщо знову вимкнемось самі
    if (shortOff) writePowerMark(0, 0);
}

bool quickWakeSuppressed()
{
    return quickWakes >= QUICK_WAKE_LIMIT;
}

// Напруга батареї, В: ADC 0…1,0 В (1023) через дільник R24/R25. Читається раз за пробудження
// Напруга батареї під навантаженням (радіо вже ввімкнене) — свідомо: важливо, чи тримає батарея саме
// момент передачі. Медіана BATT_SAMPLES зчитувань через 1 мс (~15 мс, порівнянно з RC R24/R25·C11 ≈ 18 мс):
// поодиноке зчитування АЦП ESP8266 при працюючому радіо давало викиди (2026-12-07). Міряємо раз за старт
#define BATT_SAMPLES 15
float batteryVoltage()
{
    static float v = -1.0f;
    if (v >= 0) return v;

    uint16_t s[BATT_SAMPLES];
    for (uint8_t i = 0; i < BATT_SAMPLES; i++) {
        s[i] = analogRead(A0);
        if (i + 1 < BATT_SAMPLES) delay(1);
    }
    // сортування вставками — 15 значень
    for (uint8_t i = 1; i < BATT_SAMPLES; i++) {
        uint16_t x = s[i];
        int8_t j = i - 1;
        while (j >= 0 && s[j] > x) { s[j + 1] = s[j]; j--; }
        s[j + 1] = x;
    }
    v = s[BATT_SAMPLES / 2] / 1023.0f * BATTERY_ADC_RATIO;
    return v;
}
#endif

// Знімає живлення через DONE, коли подію підтверджено або вікно повторів минуло
void power_off()
{
    if (provisioningStarted) return;
    if (!eventDone) return;
    if (digitalRead(PROVISION_BUTTON) == LOW) return;   // тримають кнопку — йде до провізії
#ifdef VER3
    sensorEnd();   // живлення J3 — геть (і в провізії/OTA, де живлення ще тримається)
    delay(10);   // esp_now_send асинхронний: дати піти останньому повтору
    // Спершу вимкнути радіо: інакше ESP під навантаженням посадить C4 і перезапуститься
    esp_now_deinit();
    WiFi.mode(WIFI_OFF);
    WiFi.forceSleepBegin();
    uint32_t relatch = readRelatchCount();
    writePowerMark(POWER_OFF_MAGIC, relatch);
    Serial.print("Power off, BAT=");
    Serial.print(batteryVoltage(), 2);
    Serial.print(", relatch=");
    Serial.print(relatch);
    Serial.print(", quick=");
    Serial.println(quickWakes);
    Serial.flush();
    delay(POWER_SETTLE_MS);   // див. config.h: інакше DONE на тлі відскоку батареї будить модуль знову
    waitPowerLoss(relatch);
#endif
    delay(5000);
}

// Значення події: двері — стан контакту (1 — замкнений), струс — лише факт спрацювання:
// стан контакту в момент відправки випадковий
uint8_t getEventState()
{
#ifdef VER3
#if SENSOR_KIND == SENSOR_SHOCK
    return 1;
#elif SENSOR_KIND == SENSOR_LEAK
    return leakSensorState();
#elif SENSOR_KIND == SENSOR_KEYS
    return keysMask();          // біти «ключ на гачку»
#else
    // Контакт — через діод D7 (катод до schock): замкнений тягне вивід униз, розімкнений
    // лишає його внутрішній підтяжці. Резистор R26 замість діода знеструмлений ESP тягнув
    // schock униз — U1 сприймав це як подію і вмикав модуль знову (самоперезапуск)
    pinMode(CONTACT_PIN, INPUT_PULLUP);
    if (digitalRead(CONTACT_PIN) == LOW) return 1;
#endif
#endif
    return 0;
}
