// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov

#include <Arduino.h>
#include "measurement.h"
#include "appvaluecontrol.h"
#include "server_applications.h"
#include "core.h"

std::vector<ValueState> ValueStates;
bool ValueStateDirty = true;

static bool app_enabled = true;

void ensureValueStatesLoaded() {
    if (!ValueStateDirty && !ValueStates.empty()) return;

    loadValueStateKeys();

    ValueStateDirty = false;
}

void loadValueStateKeys()
{
    // Стан виходу переживає перечитування apps.json: інакше збереження будь-якого
    // застосунку перебивало б ручну команду на реле (вихід шлемо лише на зміну стану)
    std::vector<ValueState> prev;
    prev.swap(ValueStates);

    // Стан групи — за першим застосунком модуля, що в групі (як на головній сторінці),
    // а не за останнім: інакше «змішана» група вимикала модуль непомітно для інтерфейсу.
    bool groupSeen = false;

    bool readOk = parseJsonArrayFromFile("/apps.json", "apps",
        [&](const String& objJson) {

            StaticJsonDocument<1024> app;
            if (deserializeJson(app, objJson)) return;

            const char* typeId = app["typeId"] | "";
            if (strcmp(typeId, "value_control") != 0) return;

            JsonObject inputs = app["inputs"];

            if (inputs.isNull() || inputs.size() == 0) return;

            
            JsonPair kv = *inputs.begin();
            uint32_t key = kv.value().as<uint32_t>();

            JsonObject alert = app["alert"];
            if (!alert.containsKey("id")) return;

            uint32_t alertKey = alert["id"].as<uint32_t>();

            JsonObject preset = app["preset"].as<JsonObject>();

            if (preset.isNull()) return;
            JsonObject group = app["group"].as<JsonObject>();

          if (!group.isNull())
          {
           if (!groupSeen) { app_enabled = group["enabled"] | true; groupSeen = true; }
          }

            ValueState vs;
            vs.enabled=app["enabled"] | false;
            vs.key = key;
            vs.alertKey=alertKey;
            vs.hlimit = preset["hlimit"] | 0.0;
            vs.llimit = preset["llimit"] | 0.0;
            vs.appHash = appIdHash(app["id"] | "");
            vs.outKey = app["controls"]["output"] | 0u;
            vs.invert = (preset["invert"] | 0) != 0;

            for (const auto& p : prev)
                if (p.appHash == vs.appHash && p.outKey == vs.outKey && p.invert == vs.invert)
                {
                    vs.alarm = p.alarm;
                    break;
                }

            ValueStates.push_back(vs);
        });

    // без групи — модуль увімкнений; файл не прочитано — стан не чіпаємо
    if (readOk && !groupSeen) app_enabled = true;
}

void processValueStateLogic() {

    static uint32_t lastRun = 0;
    if (millis() < 30000) return;   //Delay on controller start
    if (millis() - lastRun < 10000) return;
    lastRun = millis();

    ensureValueStatesLoaded();

    if (ValueStates.empty()) return;
    if (!app_enabled) return;

    for (auto& vs : ValueStates) {
        float v;
        if (!vs.enabled) continue;
        if (!getValue(vs.key, v)) continue;

        bool outofrange = (v > vs.hlimit)||(v < vs.llimit);

        updateNotification(vs.alertKey, outofrange);

        // Вихід — лише на зміну «тривога ↔ норма»: ручна команда (застосунок «Керування
        // пристроєм») тримається до наступної зміни. Після старту значення ще немає
        // (getValue вище) — реле лишається, як збережене в /controls.json; перша оцінка
        // вирівнює його (setControlValue нічого не робить, якщо стан той самий)
        if (vs.outKey && (int8_t)outofrange != vs.alarm)
        {
            vs.alarm = outofrange;
            int out = (outofrange != vs.invert) ? 1 : 0;
            setControlValue(vs.outKey, out);
            debugLog(LOG_CTRL, "Value key=%u: %s → вихід %u = %d",
                     vs.key, outofrange ? "тривога" : "норма", vs.outKey, out);
        }
    }
}

// meta[] для view "card": картка показує лише його (значення — з переходом на графік, межі)
static void writeValueMeta(
    Print& out,
    bool& firstField,
    const char* val,
    uint32_t key,
    const char* unit,
    float llimit,
    float hlimit,
    uint32_t outKey)
{
    jsonField(out, firstField, "meta");
    out.print("[{");

    bool f = true;
    jsonString(out, f, "name", "Значення");
    jsonString(out, f, "val", val);
    if (key) jsonUInt(out, f, "key", key);
    jsonString(out, f, "units", unit);

    char range[32];
    snprintf(range, sizeof(range), "%.1f - %.1f", llimit, hlimit);

    out.print("},{");
    f = true;
    jsonString(out, f, "name", "Межі");
    jsonString(out, f, "val", range);
    jsonString(out, f, "units", unit);

    // рядок виходу — лише якщо вихід вибрано
    if (outKey)
    {
        int st;
        bool known = getControlValue(outKey, st);

        out.print("},{");
        f = true;
        jsonString(out, f, "name", "Вихід");
        jsonString(out, f, "val", !known ? "--" : st ? "увімкнено" : "вимкнено");
        jsonString(out, f, "units", "");
    }

    out.print("}]");
}

bool handleValueStates(
    JsonObject app,
    Print& out,
    bool& firstField)
{
    const char* typeId =
        app["typeId"] | "";

    if (strcmp(typeId, "value_control") != 0)
        return false;

    JsonObject preset =
        app["preset"].as<JsonObject>();

    if (preset.isNull())
        return false;

    JsonObject inputs =
        app["inputs"];

    if (inputs.isNull() ||
        inputs.size() == 0)
        return false;

    JsonPair kv =
        *inputs.begin();

    uint32_t key =
        kv.value().as<uint32_t>();

    //-------------------------------------------------
    // Ключ відсутній
    //-------------------------------------------------
    writeCommonFields(app,out,firstField);

    float hlimit =
        preset["hlimit"] | 0.0f;

    float llimit =
        preset["llimit"] | 0.0f;

    const char* unit =
        app["unit"] | "";

    uint32_t outKey =
        app["controls"]["output"] | 0u;

    if (!key)
    {
        writeValueMeta(out, firstField, "--", 0, unit, llimit, hlimit, outKey);

        jsonString(
            out,
            firstField,
            "value",
            "--");

        jsonString(
            out,
            firstField,
            "status",
            "OFFLINE");

        jsonString(
            out,
            firstField,
            "icon",
            app["icon"] | "fa-triangle-exclamation");

        return true;
    }

    //-------------------------------------------------
    // Читаємо значення
    //-------------------------------------------------

    float value;

    bool ok =
        getValue(
            key,
            value);

    if (!ok)
    {
        writeValueMeta(out, firstField, "--", key, unit, llimit, hlimit, outKey);

        jsonString(
            out,
            firstField,
            "status",
            "OFFLINE");

        jsonString(
            out,
            firstField,
            "value",
            "--");

        jsonString(
            out,
            firstField,
            "icon",
            app["icon"] | "fa-triangle-exclamation");

        return true;
    }

    //-------------------------------------------------
    // Аналіз стану
    //-------------------------------------------------

    ValueEntry* ve =
        getEntry(key);

    bool online =
        ve && ve->online;

    bool outOfRange =
        (value > hlimit) ||
        (value < llimit);

    // до 2 знаків без хвостових нулів: 1, 1.25, 21.5
    char valBuf[16];
    snprintf(valBuf, sizeof(valBuf), "%.2f", value);
    char* dot = strchr(valBuf, '.');
    if (dot)
    {
        char* end = valBuf + strlen(valBuf) - 1;
        while (end > dot && *end == '0') *end-- = 0;
        if (end == dot) *end = 0;
    }

    writeValueMeta(out, firstField, valBuf, key, unit, llimit, hlimit, outKey);

    //-------------------------------------------------
    // JSON
    //-------------------------------------------------

    jsonUInt(
        out,
        firstField,
        "key",
        key);

    jsonBool(
        out,
        firstField,
        "online",
        online);

    jsonFloat(
        out,
        firstField,
        "value",
        value);

    jsonString(
        out,
        firstField,
        "unit",
        app["unit"] | "");

    if (!online)
    {
        jsonString(
            out,
            firstField,
            "status",
            "OFFLINE");
    }
    else if (outOfRange)
    {
        jsonString(
            out,
            firstField,
            "status",
            "WARN");
    }
    else
    {
        jsonString(
            out,
            firstField,
            "status",
            "OK");
    }

    jsonString(
        out,
        firstField,
        "icon",
        app["icon"] | "fa-triangle-exclamation");

    return true;
}
