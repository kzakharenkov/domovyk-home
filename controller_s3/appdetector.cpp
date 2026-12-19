// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include "measurement.h"
#include "appdetector.h"
#include "server_applications.h"
#include "core.h"

std::vector<DetectorState> detectorStates;
bool detectorStateDirty = true;

static uint32_t readInputKey(JsonObject app)
{
    JsonObject inputs = app["inputs"];
    if (inputs.isNull() || inputs.size() == 0) return 0;

    JsonPair kv = *inputs.begin();
    return kv.value().as<uint32_t>();
}

static uint32_t readHoldTime(JsonObject app)
{
    JsonObject preset = app["preset"].as<JsonObject>();
    uint32_t sec = preset.isNull() ? 60 : (preset["holdTime"] | 60);
    return sec * 1000;
}

// Подія триває holdTime від останнього пакета. Рахується лише з кешу,
// тож перечитування apps.json хибної події не породжує
static bool detectorActive(uint32_t key, uint32_t holdTime)
{
    ValueEntry* ve = getEntry(key);
    if (!ve || !ve->valid) return false;

    return millis() - ve->lastSuccessTs < holdTime;
}

static void loadDetectorStates()
{
    detectorStates.clear();

    parseJsonArrayFromFile("/apps.json", "apps",
        [&](const String& objJson) {

            StaticJsonDocument<1024> app;
            if (deserializeJson(app, objJson)) return;

            const char* typeId = app["typeId"] | "";
            if (strcmp(typeId, "event_detector") != 0) return;

            JsonObject obj = app.as<JsonObject>();

            uint32_t key = readInputKey(obj);
            if (!key) return;

            JsonObject alert = app["alert"];
            if (!alert.containsKey("id")) return;

            DetectorState ds;
            ds.key = key;
            ds.alertKey = alert["id"].as<uint32_t>();
            ds.enabled = app["enabled"] | false;
            ds.holdTime = readHoldTime(obj);

            JsonObject group = app["group"].as<JsonObject>();
            if (!group.isNull())
                ds.groupEnabled = group["enabled"] | true;

            ds.active = detectorActive(ds.key, ds.holdTime);

            detectorStates.push_back(ds);
        });
}

void processDetectorLogic()
{
    static uint32_t lastRun = 0;
    if (millis() - lastRun < 1000) return;
    lastRun = millis();

    if (detectorStateDirty)
    {
        loadDetectorStates();
        detectorStateDirty = false;
    }

    for (auto& ds : detectorStates)
    {
        bool active =
            ds.enabled &&
            ds.groupEnabled &&
            detectorActive(ds.key, ds.holdTime);

        if (active != ds.active)
        {
            debugLog(LOG_CTRL, "Detector key=%u: %s",
                     ds.key, active ? "подія" : "норма");
            ds.active = active;
        }

        updateNotification(ds.alertKey, active);
    }
}

bool handleDetectorStates(
    JsonObject app,
    Print& out,
    bool& firstField)
{
    const char* typeId =
        app["typeId"] | "";

    if (strcmp(typeId, "event_detector") != 0)
        return false;

    uint32_t key =
        readInputKey(app);

    writeCommonFields(app, out, firstField);

    jsonString(
        out,
        firstField,
        "icon",
        app["icon"] | "fa-bell");

    //-------------------------------------------------
    // Вхід не налаштовано
    //-------------------------------------------------

    if (!key)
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

        return true;
    }

    //-------------------------------------------------
    // Датчик подій більшість часу мовчить — це норма,
    // тому online не залежить від таймауту
    //-------------------------------------------------

    bool active =
        detectorActive(
            key,
            readHoldTime(app));

    jsonUInt(
        out,
        firstField,
        "key",
        key);

    jsonBool(
        out,
        firstField,
        "online",
        true);

    jsonUInt(
        out,
        firstField,
        "value",
        active ? 1 : 0);

    jsonString(
        out,
        firstField,
        "status",
        active ? "WARN" : "OK");

    return true;
}
