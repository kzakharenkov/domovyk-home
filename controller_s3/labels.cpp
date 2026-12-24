// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Назви параметрів — див. labels.h
#include <Arduino.h>
#include <ArduinoJson.h>
#include "labels.h"
#include "core.h"
#include "server_applications.h"

struct LabelEntry {
    uint32_t key;
    char name[LABEL_NAME_LEN];
};

static LabelEntry labels[LABEL_MAX];
static uint8_t labelCount = 0;
static bool labelsLoaded = false;

// Копії рядків беремо під цим замком: /api/values/list читає з задачі AsyncTCP, а звільнення
// слоту ключниці міняє назви з циклу
static portMUX_TYPE labelMux = portMUX_INITIALIZER_UNLOCKED;

static void loadLabels()
{
    if (labelsLoaded) return;

    LabelEntry tmp[LABEL_MAX];
    uint8_t n = 0;

    bool readOk = parseJsonArrayFromFile("/labels.json", "labels",
        [&](const String& objJson)
        {
            if (n >= LABEL_MAX) return;
            StaticJsonDocument<192> doc;
            if (deserializeJson(doc, objJson)) return;
            uint32_t k = doc["k"] | 0u;
            const char* nm = doc["n"] | "";
            if (!k || !*nm) return;
            tmp[n].key = k;
            strlcpy(tmp[n].name, nm, LABEL_NAME_LEN);
            n++;
        });

    // файлу ще немає — це не помилка: назв просто немає
    (void)readOk;

    portENTER_CRITICAL(&labelMux);
    memcpy(labels, tmp, sizeof(LabelEntry) * n);
    labelCount = n;
    labelsLoaded = true;
    portEXIT_CRITICAL(&labelMux);
}

static bool saveLabels()
{
    File out = LittleFS.open("/labels_tmp.json", FILE_WRITE);
    if (!out) return false;

    out.print("{\"labels\":[");
    for (uint8_t i = 0; i < labelCount; i++)
    {
        if (i) out.print(",");
        out.print("{");
        bool f = true;
        jsonUInt(out, f, "k", labels[i].key);
        jsonString(out, f, "n", labels[i].name);
        out.print("}");
    }
    out.print("]}");
    out.close();

    return sdReplaceFile("/labels_tmp.json", "/labels.json");
}

static int findLabel(uint32_t key)
{
    for (uint8_t i = 0; i < labelCount; i++)
        if (labels[i].key == key) return i;
    return -1;
}

bool labelGet(uint32_t key, char* out, size_t size)
{
    if (!labelsLoaded)
    {
        SdLock sdGuard;
        if (!sdGuard) return false;
        loadLabels();
    }

    bool ok = false;
    portENTER_CRITICAL(&labelMux);
    int i = findLabel(key);
    if (i >= 0) { strlcpy(out, labels[i].name, size); ok = true; }
    portEXIT_CRITICAL(&labelMux);
    return ok;
}

// Змінює назви в ОЗП і переписує файл. Під SdLock: увесь цикл «змінити → записати»
static bool changeLabels(const uint32_t* keys, const char* const* names, uint8_t n)
{
    SdLock sdGuard;
    if (!sdGuard) return false;
    loadLabels();

    bool changed = false, full = false;

    for (uint8_t j = 0; j < n; j++)
    {
        if (!keys[j]) continue;
        const char* nm = names ? names[j] : "";

        portENTER_CRITICAL(&labelMux);
        int i = findLabel(keys[j]);
        if (!nm || !*nm)
        {
            if (i >= 0)
            {
                labels[i] = labels[labelCount - 1];
                labelCount--;
                changed = true;
            }
        }
        else if (i >= 0)
        {
            if (strncmp(labels[i].name, nm, LABEL_NAME_LEN - 1))
            {
                strlcpy(labels[i].name, nm, LABEL_NAME_LEN);
                changed = true;
            }
        }
        else if (labelCount < LABEL_MAX)
        {
            labels[labelCount].key = keys[j];
            strlcpy(labels[labelCount].name, nm, LABEL_NAME_LEN);
            labelCount++;
            changed = true;
        }
        else full = true;
        portEXIT_CRITICAL(&labelMux);
    }

    if (full) debugLog(LOG_PROVISION, "Назви параметрів: місця немає (%u)", LABEL_MAX);
    if (changed && !saveLabels()) return false;
    return !full;
}

bool labelsSet(const uint32_t* keys, const char* const* names, uint8_t n)
{
    return changeLabels(keys, names, n);
}

bool labelsRemove(const uint32_t* keys, uint8_t n)
{
    return changeLabels(keys, nullptr, n);
}

void writeLabelsJson(Print& out)
{
    if (!labelsLoaded)
    {
        SdLock sdGuard;
        if (sdGuard) loadLabels();
    }

    out.print("{\"labels\":{");
    char name[LABEL_NAME_LEN];
    bool first = true;

    for (uint8_t i = 0; i < LABEL_MAX; i++)
    {
        uint32_t key = 0;
        portENTER_CRITICAL(&labelMux);
        if (i < labelCount) { key = labels[i].key; strlcpy(name, labels[i].name, sizeof(name)); }
        portEXIT_CRITICAL(&labelMux);
        if (!key) break;

        char k[12];
        snprintf(k, sizeof(k), "%u", (unsigned)key);
        jsonString(out, first, k, name);
    }
    out.print("}}");
}
