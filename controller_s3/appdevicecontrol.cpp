// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later

#include <Arduino.h>
#include "measurement.h"
#include "appdevicecontrol.h"
#include "core.h"

bool handleDeviceControl(
    JsonObject app,
    Print& out,
    bool& first)
{
    const char* typeId =
        app["typeId"] | "";

    if (strcmp(typeId, "device_control") != 0)
        return false;

    //--------------------------------------------------
    // Загальні поля
    //--------------------------------------------------

    writeCommonFields(
        app,
        out,
        first);

    //--------------------------------------------------
    // Контрол
    //--------------------------------------------------

    JsonObject controls =
        app["controls"];

    if (controls.isNull() ||
        controls.size() == 0)
    {
        jsonString(
            out,
            first,
            "status",
            "OFFLINE");

        return true;
    }

    JsonPair kv =
        *controls.begin();

    uint32_t key =
        kv.value().as<uint32_t>();

    if (!key)
    {
        jsonString(
            out,
            first,
            "status",
            "OFFLINE");

        return true;
    }

    //--------------------------------------------------
    // Поточний стан
    //--------------------------------------------------
    jsonString(out, first, "icon", app["icon"] | "");
    int value = 0;

    if (!getControlValue(key, value))
    {
        jsonString(
            out,
            first,
            "status",
            "OFFLINE");

        return true;
    }

    jsonString(
        out,
        first,
        "status",
        value ? "WARN" : "OK");

    return true;
}