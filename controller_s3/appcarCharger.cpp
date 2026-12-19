// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "io.h"
#include <Arduino.h>
#include "measurement.h"
#include "appcarCharger.h"
#include "core.h"
#include "drivers.h"
#include "server_applications.h"

std::vector<chargerState> chargerStates;

bool chargerStatesDirty = true;
static bool app_enabled = true;

// forward declarations (file-local)
static void updateChargerSOC(chargerState& c, float power_watts, float temperature, bool charging);
static float getTempCoeff(float tempC);
static float getChargeCurveCoeff(float soc);

bool handleChargerSetting(
    JsonObject app,
    JsonObject settings)
{
    const char* id = app["id"] | "";

    debugLog(LOG_CHARGER,"%s ",id);

    chargerState* st =
        findChargerState(appIdHash(id));

    if (!st)
    {

        debugLog(LOG_CHARGER, "Not found");

        return false;
    }
    if (settings.containsKey("SOC"))
    {
        st->CurrentSOC =
            settings["SOC"].as<float>();
    }

    return true;
}

bool handleCharger(JsonObject app, Print& out, bool& first)
{
    const char* typeId = app["typeId"] | "";
    if (strcmp(typeId, "charger") != 0)
        return false;

    JsonObject controls = app["controls"];
    if (!controls.containsKey("pswitch"))
        return false;

    JsonObject inputs = app["inputs"].as<JsonObject>();

    bool offline = false;

    const char* id = app["id"] | "";

    chargerState* st =
        findChargerState(appIdHash(id));

    if (!inputs.containsKey("voltage")) offline = true;
    if (!inputs.containsKey("power"))   offline = true;
    if (!inputs.containsKey("temp"))    offline = true;

    uint32_t keyv = inputs["voltage"].as<uint32_t>() | 0;
    uint32_t keyp = inputs["power"].as<uint32_t>()   | 0;
    uint32_t keyt = inputs["temp"].as<uint32_t>()   | 0;

    if (keyv == 0 || keyp == 0 || keyt == 0)
        offline = true;

    JsonObject preset =
        app["preset"].as<JsonObject>();

    if (preset.isNull())
        offline = true;

    JsonArray user_defined =
        app["user_defined"].as<JsonArray>();

    if (user_defined.isNull())
        offline = true;

    float v = 0;
    float p = 0;
    float t = 0;

    if (!getValue(keyv, v)) offline = true;
    if (!getValue(keyp, p)) offline = true;
    if (!getValue(keyt, t)) offline = true;

    ValueEntry* ve =
        getEntry(keyv);

    bool online =
        (ve && ve->online);

    const char* icon =
        app["icon"] | "";

    //--------------------------------------------------
    // Загальні поля
    //--------------------------------------------------

    jsonString(out, first, "id", app["id"]);
    jsonString(out, first, "label", app["name"]);
    jsonString(out, first, "icon", icon);
    jsonBool(out, first, "enabled", app["enabled"] | false);
    jsonString(out, first, "view", app["view"] | "card");

    uint32_t ctrl =
        controls["pswitch"] | 0;

    jsonUInt(out, first, "control", ctrl);

    //--------------------------------------------------
    // ONLINE/OFFLINE
    //--------------------------------------------------

    if (offline || !online)
    {
        jsonBool(out, first, "online", false);
        jsonString(out, first, "value", "--");
        jsonString(out, first, "status", "OFFLINE");
    }
    else
    {
        p /= 1000.0f;

        int power_status = 0;
        getControlValue(ctrl, power_status);

        jsonBool(out, first, "online", true);
        jsonFloat(out, first, "value", p, 1);

        jsonString(
            out,
            first,
            "status",
            power_status ? "WARN" : "OK");
    }

    //--------------------------------------------------
    // user_defined
    //--------------------------------------------------

    jsonField(out, first, "user_defined");
    out.print("[");

    bool firstUser = true;

    for (JsonObject src : user_defined)
    {
        if (!firstUser)
            out.print(",");

        firstUser = false;

        bool fu = true;

        out.print("{");

        jsonString(out, fu, "name", src["name"]);
        jsonString(out, fu, "label", src["label"]);
        jsonFloat(out, fu, "value", src["value"] | 0.0);

        out.print("}");
    }

    out.print("]");

    //--------------------------------------------------
    // META
    //--------------------------------------------------

    jsonField(out, first, "meta");
    out.print("[");

    bool firstMeta = true;

    auto beginMeta = [&]()
    {
        if (!firstMeta)
            out.print(",");

        firstMeta = false;

        out.print("{");
    };

    {
        bool fm = true;
        beginMeta();

        jsonString(out, fm, "name", "Напруга");
        if (offline)
            jsonString(out, fm, "val", "--");
        else
            jsonFloat(out, fm, "val", v, 1);

        jsonUInt(out, fm, "key", keyv);
        jsonString(out, fm, "units", "В");

        out.print("}");
    }

    {
        bool fm = true;
        beginMeta();

        char buf[16];

        if (offline)
            strcpy(buf, "--");
        else
            snprintf(buf, sizeof(buf), "%.1f", p);

        jsonString(out, fm, "name", "Енергія");
        jsonString(out, fm, "val", buf);
        jsonUInt(out, fm, "key", keyp);
        jsonString(out, fm, "units", "кВт");

        out.print("}");
    }

    float currentSOC = 0;
    float etaHours = 0;

    if (st)
    {
        currentSOC = st->CurrentSOC;
        etaHours   = st->ForecastETAHours;
    }

    {
        bool fm = true;
        beginMeta();

        char buf[16];

        if (offline)
            strcpy(buf, "--");
        else
            snprintf(buf, sizeof(buf), "%.0f", currentSOC);

        jsonString(out, fm, "name", "SOC");
        jsonString(out, fm, "val", buf);
        jsonString(out, fm, "units", "%");

        out.print("}");
    }

    {
        bool fm = true;
        beginMeta();

        char buf[16];

        if (offline)
            strcpy(buf, "--");
        else
            snprintf(buf, sizeof(buf), "%.1f", etaHours);

        jsonString(out, fm, "name", "ETA");
        jsonString(out, fm, "val", buf);
        jsonString(out, fm, "units", "год");

        out.print("}");
    }

    out.print("]");

    return true;
}

void ensurechargerStatesLoaded() {
    if (!chargerStatesDirty && !chargerStates.empty()) return;

    chargerStates.clear();
    loadChargerKeys();

    chargerStatesDirty = false;
}

void loadChargerKeys()
{
    chargerStates.clear();

    // Стан групи — за першим застосунком модуля, що в групі (як на головній сторінці),
    // а не за останнім: інакше «змішана» група вимикала модуль непомітно для інтерфейсу.
    bool groupSeen = false;

    bool readOk = parseJsonArrayFromFile("/apps.json", "apps",
        [&](const String& objJson) {

            StaticJsonDocument<1024> app;
            if (deserializeJson(app, objJson)) return;

            const char* typeId = app["typeId"] | "";
            if (strcmp(typeId, "charger") != 0) return;


            debugLog(LOG_CHARGER, "typeId-ok");

            const char* id = app["id"] | "";
           
            JsonObject inputs = app["inputs"];
            if (!inputs.containsKey("voltage")) return;
            if (!inputs.containsKey("power")) return;
            if (!inputs.containsKey("temp")) return;

            uint32_t keyv = inputs["voltage"].as<uint32_t>();
            if (keyv == 0) return;

            uint32_t keyt = inputs["temp"].as<uint32_t>();
            if (keyt == 0) return;

            uint32_t keyp = inputs["power"].as<uint32_t>();
            if (keyp == 0) return;

            JsonObject preset = app["preset"];
            if (!preset.containsKey("battery")) return;

            JsonObject controls = app["controls"];
            if (!controls.containsKey("pswitch")) return;

            
            JsonObject alert = app["alert"];
            if (!alert.containsKey("id")) return;

            uint32_t alertKey = alert["id"].as<uint32_t>();

                  

          JsonObject group = app["group"].as<JsonObject>();

          if (!group.isNull())
          {
          if (!groupSeen) { app_enabled = group["enabled"] | true; groupSeen = true; }
          }


            chargerState cs;
            cs.appHash = appIdHash(id);
            cs.alertKey=alertKey;
            cs.enabled=app["enabled"] | false;
            cs.keyv = keyv;
            cs.keyp = keyp;
            cs.keyt = keyt;
            cs.battery_kwh = preset["battery"].as<float>();
            cs.control= controls["pswitch"].as<uint32_t>();

            strlcpy(cs.name, app["name"] | "", sizeof(cs.name));

           debugLog(LOG_CHARGER, "Hash: %u ", cs.appHash);

            chargerStates.push_back(cs);
        });

    // без групи — модуль увімкнений; файл не прочитано — стан не чіпаємо
    if (readOk && !groupSeen) app_enabled = true;
}

void startCharging(uint32_t key)
{
    setControlValue(key, 1);
}



void stopCharging(uint32_t key)
{
    setControlValue(key, 0);
}
void processChargerLogic()
{
    static uint32_t lastRun = 0;

    if (millis() - lastRun < CHARGER_PROCESS_INTERVAL)
        return;

    lastRun = millis();

    ensurechargerStatesLoaded();
    if (!app_enabled) return;
    
    if (chargerStates.empty())
        return;

debugLog(LOG_CHARGER, "Processing:");


    for (auto& c : chargerStates)
    {
       
        float v,p_watts;
        if (!c.enabled) continue;
        
        if (!getValue(c.keyv, v))
            continue;

        if (!getValue(c.keyp, p_watts))
            continue;

        ValueEntry* ve = getEntry(c.keyp);

        bool online = (ve && ve->online);

        // =====================================================
        // PREVIOUS STATE
        // =====================================================

        bool prevOnline = (c.prev_state & 0x01);
        bool prevActive = (c.prev_state & 0x02);
        bool prevCharging = (c.prev_state & 0x04);

        // =====================================================
        // CURRENT STATE
        // =====================================================

        // Якщо пристрій офлайн —
        // charging не можна довіряти,
        // залишаємо попереднє значення
        bool charging = online ? (p_watts > 0.5f) : prevCharging;
        float temp = 20.0f;
        getValue(c.keyt, temp);

        updateChargerSOC(c, p_watts, temp,charging);

            
            debugLog(LOG_CHARGER, "status by carrent: %u ", charging);
            


        // =====================================================
        // POWER RESTORE DETECT
        // =====================================================

        // Було:
        // offline + active
        //
        // Стало:
        // online + active
        //
        // Значить після blackout повернулась мережа
        // і треба дати їй стабілізуватись

        bool prevOfflineActive =
            (!prevOnline && prevActive);

        bool currentOnlineActive =
            (online && c.active);

        if (prevOfflineActive && currentOnlineActive)
        {
            // Забороняємо старт на кілька хвилин
            c.inhibitStartUntil =
                millis() + GRID_STABILIZATION_DELAY_MS;
        }

        // =====================================================
        // OFFLINE
        // =====================================================

        if (!online)
        {
            c.prev_state =
                (c.active ? 2 : 0) |
                (charging ? 4 : 0);

            continue;
        }

        // =====================================================
        // MANUAL START DETECT
        // =====================================================

        // Користувач вручну почав зарядку
        if (charging && !c.active)
        {
            c.active = true;

            c.startMs = millis();

            c.lastStartAttemptMs = millis();

            
            debugLog(LOG_CHARGER, "Activated by current");
            
        }

        // =====================================================
        // CHARGE COMPLETE DETECT
        // =====================================================

        // Було charging -> стало no charging
        if (prevCharging && !charging && c.active)
        {
            stopCharging(c.control);

            
            debugLog(LOG_CHARGER, "Stop");
            
            c.active = false;
        }

        // =====================================================
        // START / RETRY LOGIC
        // =====================================================

        bool startAllowed =
            millis() > c.inhibitStartUntil;

        bool retryTimeout =
            (millis() - c.lastStartAttemptMs) >
            START_RETRY_INTERVAL_MS;

        // Якщо сесія активна,
        // але заряд не йде
        if (c.active &&
            !charging &&
            startAllowed &&
            retryTimeout)
        {
            startCharging(c.control);
            
            
            debugLog(LOG_CHARGER, "Start charging");
            

            c.lastStartAttemptMs = millis();

            c.startMs = millis();
        }

        // =====================================================
        // SAVE STATE
        // =====================================================

        c.prev_state =
            (online ? 1 : 0) |
            (c.active ? 2 : 0) |
            (charging ? 4 : 0);

        // =====================================================
        // NOTIFICATIONS
        // =====================================================
         updateNotification(c.alertKey, charging);

    }
}



static void updateChargerSOC(
    chargerState& c,
    float power_watts,
    float temperature,
    bool charging)
{
    unsigned long now = millis();

    if (c.lastSocUpdateMs == 0)
    {
        c.lastSocUpdateMs = now;
        return;
    }

    float dtHours =
        (now - c.lastSocUpdateMs) / 3600000.0f;

    c.lastSocUpdateMs = now;

    if (dtHours <= 0.0f)
        return;

    // =====================================================
    // SOC UPDATE
    // =====================================================

    if (charging)
    {
        float power_kw =
            power_watts / 1000.0f;

        if (power_kw > 0.01f)
        {
            float addedKwh =
                power_kw * dtHours;

            // charger efficiency
            addedKwh *= 0.92f;

            float addedPercent =
                (addedKwh / c.battery_kwh) * 100.0f;

            c.CurrentSOC += addedPercent;

            if (c.CurrentSOC > 100.0f)
                c.CurrentSOC = 100.0f;

            if (c.CurrentSOC < 0.0f)
                c.CurrentSOC = 0.0f;
        }
    }

    // =====================================================
    // ETA FORECAST
    // =====================================================

    float power_kw =
        power_watts / 1000.0f;

    if (power_kw <= 0.01f)
    {
        c.ForecastETAHours = 0;
        return;
    }

    // =====================================================
    // TEMPERATURE EFFECT
    // =====================================================

    float tempCoeff =
        getTempCoeff(temperature);

    // =====================================================
    // CHARGE CURVE
    // =====================================================

    float curveCoeff =
        getChargeCurveCoeff(c.CurrentSOC);

    // =====================================================
    // FORECAST POWER
    // =====================================================

    float forecastPowerKw =
        power_kw *
        tempCoeff *
        curveCoeff;

    if (forecastPowerKw <= 0.01f)
    {
        c.ForecastETAHours = 0;
        return;
    }

    // =====================================================
    // REMAINING
    // =====================================================

    float remainingPercent =
        100.0f - c.CurrentSOC;

    float remainingKwh =
        (remainingPercent / 100.0f) *
        c.battery_kwh;

    c.ForecastETAHours =
        remainingKwh / forecastPowerKw;
}

static float getTempCoeff(float tempC)
{
    if (tempC >= 20) return 1.0;
    if (tempC >= 10) return 0.95;
    if (tempC >= 0)  return 0.90;
    if (tempC >= -10) return 0.80;
    return 0.70; // сильний мороз
}

static float getChargeCurveCoeff(float soc)
{
    if (soc < 70) return 1.0;
    if (soc < 85) return 0.85;
    if (soc < 95) return 0.65;
    return 0.50;
}
chargerState* findChargerState(uint32_t hash)
{
    for (auto& c : chargerStates)
    {
        if (c.appHash == hash)
            return &c;
    }

    return nullptr;
}
