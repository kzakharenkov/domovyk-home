// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "appsolar.h"
#include <Arduino.h>
#include "core.h"
#include "server_applications.h"

std::vector<solarState> solarStates;

bool solarStateDirty = true;
static bool app_enabled = true;

void ensuresolarStatesLoaded() {
    if (!solarStateDirty && !solarStates.empty()) return;

    solarStates.clear();
    loadsolarStatesKeys();

    solarStateDirty = false;
}


void loadsolarStatesKeys()
{
    solarStates.clear();

    // Стан групи — за першим застосунком модуля, що в групі (як на головній сторінці),
    // а не за останнім: інакше «змішана» група вимикала модуль непомітно для інтерфейсу.
    bool groupSeen = false;

    bool readOk = parseJsonArrayFromFile("/apps.json", "apps",
        [&](const String& objJson) {

            StaticJsonDocument<1024> app;
            if (deserializeJson(app, objJson)) return;

            const char* typeId = app["typeId"] | "";
            if (strcmp(typeId, "solar_state") != 0) return;

            JsonObject inputs = app["inputs"];

            if (inputs.isNull() || inputs.size() == 0) return;

            uint32_t tkey = inputs["temperature"].as<uint32_t>();
            uint32_t ckey = inputs["current"].as<uint32_t>();

            JsonObject preset = app["preset"].as<JsonObject>();
            if (preset.isNull()) return;
      

            JsonObject group = app["group"].as<JsonObject>();

            if (!group.isNull())
            {
                if (!groupSeen) { app_enabled = group["enabled"] | true; groupSeen = true; }
            }

            const char* id = app["id"] | "";
            bool enabled = app["enabled"] | false;

            solarState vs;
            vs.appHash = appIdHash(id);
            vs.tkey = tkey;
            vs.ckey = ckey;
            vs.max_ref_current = preset["max_ref_current"] | 0.0;
            vs.design_power = preset["design_power"] | 0.0;
            vs.enabled = app["enabled"] | false;

            debugLog(
                LOG_SOLAR,
                "appHash=%u tkey=%u ckey=%u "
                "max_ref_current=%.1f design_power=%.1f enabled=%u",
                vs.appHash,
                vs.tkey,
                vs.ckey,
                vs.max_ref_current,
                vs.design_power,
                vs.enabled
            );

            solarStates.push_back(vs);
        });

    // без групи — модуль увімкнений; файл не прочитано — стан не чіпаємо
    if (readOk && !groupSeen) app_enabled = true;
}

struct solarState* findsolarState(const char* id)
{
    uint32_t hash = appIdHash(id);

    for (auto& c : solarStates)
    {
        if (c.appHash == hash)
            return &c;
    }

    return nullptr;
}

void processsolarStateLogic()
{
    static uint32_t lastRun = 0;
    

    if (millis() < 30000) return;

    if (millis() - lastRun < SOLAR_INTERVAL) return;

    lastRun = millis();

    ensuresolarStatesLoaded();

    if (solarStates.empty()) return;
    if (!app_enabled) return;

    for (auto& vs : solarStates)
    {
        float current;
        if (!vs.enabled) continue;
        if (!getValue(vs.ckey, current)) continue;

        float power = calculatePower(current, vs);
        setValue(vs.appHash, power);
    }
}


float calculatePower(float measured_current, solarState st)
{
    float maxI = st.max_ref_current;
    if (maxI <= 0.00001f) return 0;

    float ratio = measured_current / maxI;
    if (ratio < 0) ratio = 0;
    if (ratio > 1.2f) ratio = 1.2f;
    float energy =
        st.design_power * ratio;

    return energy;
}

bool handlesolarStates(
    JsonObject app,
    Print& out,
    bool& firstField)
{
    const char* id =
        app["id"] | "";

    solarState* ps =
        findsolarState(id);

    //-------------------------------------------------
    // OFFLINE
    //-------------------------------------------------
    writeCommonFields(app,out,firstField);
    if (!ps || ps->ckey == 0)
    {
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
    // Потужність
    //-------------------------------------------------

    float power;

    bool hasValue =
        getValue(
            ps->appHash,
            power);

    ValueEntry* ve =
        getEntry(ps->ckey);

    bool online =
        ve && ve->online;

    //-------------------------------------------------
    // JSON
    //-------------------------------------------------

    jsonUInt(
        out,
        firstField,
        "key",
        ps->appHash);

    jsonBool(
        out,
        firstField,
        "online",
        online);

    if (hasValue)
    {
        jsonFloat(
            out,
            firstField,
            "value",
            power);
    }
    else
    {
        jsonString(
            out,
            firstField,
            "value",
            "--");
    }

    jsonString(
        out,
        firstField,
        "icon",
        app["icon"] | "fa-triangle-exclamation");

    jsonString(
        out,
        firstField,
        "unit",
        app["unit"] | "");

    jsonString(
        out,
        firstField,
        "status",
        online ? "OK" : "OFFLINE");

    return true;
}
