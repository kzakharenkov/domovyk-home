// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Ключниця на платі датчика подій (VER3, SENSOR_KIND == SENSOR_KEYS).
// Модуль прокидається від U1: гачок змінився (U6 74LVC86 → schock) або таймер раз на ~1 год. Стан гачків
// читається один раз за пробудження, ще до радіо, і йде в пакеті події: val0 — біти «ключ на гачку»,
// val1 — батарея, val2 — біти зайнятих слотів. Вузол між пробудженнями нічого не пам'ятає (крім слотів
// DS18B20-варіанта): тривалість «ключа немає» рахує контролер.
#include <Arduino.h>
#include "keys.h"
#include "ds.h"

#ifdef KEYS_DEFINED

static uint8_t mask = 0;
static uint16_t slots = 0;

uint8_t keysMask()
{
    return mask;
}

float keysSlots()
{
    return (float)slots;
}

#if KEYS_SOURCE == KEYS_GPIO
// ---------------------------------------------------------------- гачки на GPIO (плата рев. G, J4)
// Ключ на гачку замикає лінію на GND. ESP бачить її через діод (D9–D12): LOW — ключ на місці; без ключа
// підтяжка R46–R49 тримає лінію на батареї, діод закритий, вивід тягне вгору INPUT_PULLUP (GPIO13 — ще й R17).
// Гачків завжди KEY_COUNT, тож слоти 1…KEY_COUNT зайняті завжди, а CMD_KEY_FREE не потрібна
static const uint8_t keyPins[KEY_COUNT] = KEY_PINS;

void sensorBegin()
{
    pinMode(SENS_EN_PIN, OUTPUT);
    digitalWrite(SENS_EN_PIN, LOW);         // SENS_VCC — живлення R17, підтяжки GPIO13
    for (uint8_t i = 0; i < KEY_COUNT; i++) pinMode(keyPins[i], INPUT_PULLUP);
    delay(KEY_SETTLE_MS);

    uint8_t low[KEY_COUNT] = { 0 };
    for (uint8_t n = 0; n < KEY_SAMPLES; n++) {
        if (n) delay(KEY_SAMPLE_MS);
        for (uint8_t i = 0; i < KEY_COUNT; i++)
            if (digitalRead(keyPins[i]) == LOW) low[i]++;
    }

    mask = 0;
    for (uint8_t i = 0; i < KEY_COUNT; i++) {
        if (low[i] * 2 > KEY_SAMPLES) mask |= 1 << i;
        pinMode(keyPins[i], INPUT);         // підтяжки більше не потрібні
    }
    slots = (1 << KEY_COUNT) - 1;
    digitalWrite(SENS_EN_PIN, HIGH);

#ifdef DEBUG_NOW
    Serial.printf("Keys: mask 0x%02X\n", mask);
#endif
}

#else
// ---------------------------------------------------------------- DS18B20 на кожному гачку (запасний варіант)
// Свій DS18B20 на кожному гачку, усі на шині J3 (DQ — GPIO13, живлення — SENS_EN). Кнопка гачка розриває DQ
// свого датчика: ключ на гачку — його ROM видно на шині. ROM запам'ятовується в першому вільному слоті EEPROM,
// коли ключ уперше повісили; провізія слоти не скидає, звільняє їх CMD_KEY_FREE з контролера
#include <EEPROM.h>
#include <OneWire.h>

#define KEY_MAGIC 0x4B455953UL   // "KEYS"

struct KeySlots
{
    uint32_t magic;
    uint8_t rom[KEY_SLOTS][8];   // нулі — слот вільний
};

static KeySlots ks;
static volatile uint8_t freeBits = 0;   // з callback ESP-NOW; запис EEPROM — у keysLoop()

static bool slotUsed(uint8_t i)
{
    for (uint8_t b = 0; b < 8; b++)
        if (ks.rom[i][b]) return true;
    return false;
}

static void loadSlots()
{
    EEPROM.begin(EEPROM_SIZE);
    EEPROM.get(KEY_EEPROM_ADDR, ks);
    if (ks.magic != KEY_MAGIC) {
        memset(&ks, 0, sizeof(ks));
        ks.magic = KEY_MAGIC;
    }
}

static void saveSlots()
{
    EEPROM.put(KEY_EEPROM_ADDR, ks);
    EEPROM.commit();
}

static void updateSlotBits(bool noRoom)
{
    slots = noRoom ? KEY_NO_ROOM : 0;
    for (uint8_t i = 0; i < KEY_SLOTS; i++)
        if (slotUsed(i)) slots |= 1 << i;
}

void sensorBegin()
{
    loadSlots();

    pinMode(SENS_EN_PIN, OUTPUT);
    digitalWrite(SENS_EN_PIN, LOW);
    delay(20);                              // як і для одного DS18B20: клони відповідають не одразу

    OneWire ds(DS_PIN);
    uint8_t rom[8];
    bool dirty = false, noRoom = false;
    uint8_t found = 0;

    mask = 0;
    ds.reset_search();
    while (found < KEY_SEARCH_MAX && ds.search(rom)) {
        if (OneWire::crc8(rom, 7) != rom[7]) continue;   // зіпсований ROM — не вважати новим ключем
        found++;

        int8_t slot = -1;
        for (uint8_t i = 0; i < KEY_SLOTS && slot < 0; i++)
            if (memcmp(ks.rom[i], rom, 8) == 0) slot = i;

        if (slot < 0) {                     // новий ключ — у перший вільний слот
            for (uint8_t i = 0; i < KEY_SLOTS && slot < 0; i++)
                if (!slotUsed(i)) slot = i;
            if (slot < 0) { noRoom = true; continue; }
            memcpy(ks.rom[slot], rom, 8);
            dirty = true;
#ifdef DEBUG_NOW
            Serial.printf("Keys: new ROM -> slot %d\n", slot + 1);
#endif
        }
        mask |= 1 << slot;
    }
    digitalWrite(SENS_EN_PIN, HIGH);

    if (dirty) saveSlots();
    updateSlotBits(noRoom);

#ifdef DEBUG_NOW
    Serial.printf("Keys: %u on bus, mask 0x%02X, slots 0x%03X\n", found, mask, slots);
#endif
}

void keysFreeRequest(uint8_t bits)
{
    freeBits |= bits;
}

// Звільнити слоти, які позначили на контролері. Наступний STATE покаже, що їх більше немає, — і контролер
// зніме позначку. Ключ, що зараз висить, у звільненому слоті з'явиться знову (як новий) на наступному пробудженні
void keysLoop()
{
    uint8_t bits = freeBits;
    if (!bits) return;
    freeBits = 0;

    for (uint8_t i = 0; i < KEY_SLOTS; i++)
        if (bits & (1 << i)) memset(ks.rom[i], 0, 8);
    saveSlots();
    mask &= ~bits;
    updateSlotBits(slots & KEY_NO_ROOM);
#ifdef DEBUG_NOW
    Serial.printf("Keys: freed 0x%02X\n", bits);
#endif
}
#endif   // KEYS_SOURCE

float sensorTemperature()
{
    return NAN;   // ключниця температуру не міряє
}

#endif   // KEYS_DEFINED
