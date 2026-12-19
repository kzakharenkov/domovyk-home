// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later

#include <Arduino.h>
#include "measurement.h"
#include "appthermostat.h"
#include "server_applications.h"

#include "core.h"

std::vector<thermoState> thermoStates;
bool thermoStateDirty = true;

static bool globalThermostatEnabled = true;
static uint32_t globalBoilerKey = 0;

void ensurethermoStatesLoaded() {
    if (!thermoStateDirty && !thermoStates.empty()) return;

    loadthermoStateKeys();
    
    thermoStateDirty = false;
}

// Робочий стан термостата (запит тепла, стан клапана) не зберігається в apps.json.
// При перечитуванні — переносимо з попередніх станів; після рестарту — відновлюємо
// запит тепла зі збереженого стану клапана (/controls.json): клапан відкритий лише
// тоді, коли кімната просила тепла. Інакше кімната всередині гістерезису «забувала»
// про нагрів, і котел лишався ввімкненим (див. BUG-19 у docs/KNOWN-BUGS.md)
static bool thermoBootRestored = false;   // відновлення з /controls.json — лише раз після старту

static void restoreRuntimeState(thermoState& vs, const std::vector<thermoState>& prev)
{
    for (const auto& p : prev)
    {
        if (p.appHash != vs.appHash) continue;

        vs.status |= p.status & LOCAL_THERMOSTAT_STATE;
        if (p.valveKey == vs.valveKey)
            vs.status |= p.status & (VALVE_OPENED | VALVE_SYNCED);
        vs.wAdd = p.wAdd;
        vs.airingUntil = p.airingUntil;   // збереження застосунку провітрювання не скасовує
        vs.warmUntil = p.warmUntil;       // і підігрів теж
        vs.warmTo = p.warmTo;
        return;
    }

    if (thermoBootRestored) return;

    int v;
    if (vs.valveKey && getControlValue(vs.valveKey, v) && v == OPEN_VALVE)
    {
        vs.status |= LOCAL_THERMOSTAT_STATE;
        debugLog(LOG_THERMOSTAT, "restore app=%u: клапан був відкритий — запит тепла", vs.appHash);
    }
    // Клапана немає — пам'ятати нічого; якщо котел до рестарту грів, вважаємо, що кімната
    // теж просила тепла: у гіршому разі догріє до верхньої межі й відпустить
    else if (!vs.valveKey && globalBoilerKey &&
             getControlValue(globalBoilerKey, v) && v == 1)
    {
        vs.status |= LOCAL_THERMOSTAT_STATE;
        debugLog(LOG_THERMOSTAT, "restore app=%u: без клапана, котел грів — запит тепла", vs.appHash);
    }
}

void loadthermoStateKeys()
{
    std::vector<thermoState> prev;
    prev.swap(thermoStates);

    // Стан групи — за першим застосунком модуля, що в групі (як на головній сторінці),
    // а не за останнім: інакше «змішана» група вимикала модуль непомітно для інтерфейсу.
    bool groupSeen = false;

    bool readOk = parseJsonArrayFromFile("/apps.json", "apps",
        [&](const String& objJson) {

            StaticJsonDocument<1536> app;   // з блоком weather — до ~900 Б
            if (deserializeJson(app, objJson)) return;

            const char* typeId = app["typeId"] | "";
            if (strcmp(typeId, "thermostat") != 0) return;

            JsonObject inputs = app["inputs"];

            if (inputs.isNull() || inputs.size() == 0) return;

            uint32_t tkey = inputs["temperature"].as<uint32_t>();

           JsonObject preset = app["preset"].as<JsonObject>();   // з 2.0.1 може бути порожнім — межі не потрібні
           JsonObject controls = app["controls"];
            if (controls.isNull()) return;

            JsonObject group = app["group"].as<JsonObject>();

            if (!group.isNull())
            {
             if (!groupSeen) { globalThermostatEnabled = group["enabled"] | true; groupSeen = true; }
            }
            
            const char* id = app["id"] | "";
            bool enabled = app["enabled"] | false;

            thermoState vs;
            vs.appHash = appIdHash(id);
            vs.tkey = tkey;
            vs.valveKey = controls["valve"].as<uint32_t>();
            globalBoilerKey = controls["boiler"].as<uint32_t>();
            vs.status = enabled ? LOCAL_THERMOSTAT_ENABLED : 0;
            vs.alertKey = app["alert"]["id"].as<uint32_t>();

            JsonObject weather = app["weather"].as<JsonObject>();
            bool weatherOn = false;
            if (!weather.isNull())
            {
                vs.outKey = weather["out"].as<uint32_t>();
                vs.wBase = weather["base"] | vs.wBase;
                // до 1.1.92 ніч задавалась зниженням night від денної — перерахунок
                float oldNight = weather["night"] | 1.5f;
                vs.wNightBase = weather["nbase"] | (vs.wBase - oldNight);
                vs.wK = weather["k"] | vs.wK;
                vs.wMax = weather["max"] | vs.wMax;
                vs.wHyst = weather["hyst"] | vs.wHyst;
                weatherOn = weather["on"] | false;
                if (weatherOn && vs.outKey)
                    vs.status |= WEATHER_ENABLED;
            }

            // Без компенсації до 2.0.1 діяли ручні межі (сторінка тепер пише їх дзеркально = задана ∓ гістерезис,
            // для ESP32 на 1.1.x). Застосунок, ще не збережений новою сторінкою, — задана з середини меж
            if (!weatherOn)
            {
                float dl = preset["dllimit"] | 0.0f, dh = preset["dhlimit"] | 0.0f;
                float nl = preset["nllimit"] | 0.0f, nh = preset["nhlimit"] | 0.0f;
                if (dh > dl && dl > 0)
                {
                    vs.wBase = (dl + dh) / 2;
                    vs.wHyst = (dh - dl) / 2;
                }
                if (nh >= 50)
                    vs.wNightBase = THERMO_NO_HEAT_SET;   // старе «вночі не гріти» (межі 0–80 тощо)
                else if (nh > nl && nl > 0)
                    vs.wNightBase = (nl + nh) / 2;
            }

            debugLog(
    LOG_THERMOSTAT,
    "appHash=%u tkey=%u valveKey=%u boilerKey=%u "
    "day=%.1f night=%.1f hyst=%.1f status=%u mem=%u",
    vs.appHash,
    vs.tkey,
    vs.valveKey,
    globalBoilerKey,
    vs.wBase,
    vs.wNightBase,
    vs.wHyst,
    vs.status,
    (unsigned)app.memoryUsage()
);
            if (vs.status & WEATHER_ENABLED)
                debugLog(LOG_THERMOSTAT,
                         "weather out=%u k=%.3f max=%.1f", vs.outKey, vs.wK, vs.wMax);
            restoreRuntimeState(vs, prev);
            thermoStates.push_back(vs);
        });

    // без групи — модуль увімкнений; файл не прочитано — стан не чіпаємо
    if (readOk && !groupSeen) globalThermostatEnabled = true;

    thermoBootRestored = true;
}

// Запит провітрювання з веб-обробника. thermoStates змінює лише loop() (перечитування
// apps.json), тож обробник тільки лишає запит у слоті, а застосовує його loop()
static volatile uint32_t airingReqHash = 0;
static volatile bool airingReqOn = false;

void requestThermoAiring(const char* appId, bool on)
{
    airingReqOn = on;
    airingReqHash = appIdHash(appId);   // останнім: слот готовий
}

uint32_t thermoAiringLeftSec(const thermoState& st)
{
    if (!st.airingUntil) return 0;

    int32_t left = (int32_t)(st.airingUntil - millis());
    return left > 0 ? ((uint32_t)left + 999) / 1000 : 0;
}

// «Мені холодно» — так само: обробник лишає запит, застосовує loop()
static volatile uint32_t warmReqHash = 0;
static volatile bool warmReqOn = false;

void requestThermoWarm(const char* appId, bool on)
{
    warmReqOn = on;
    warmReqHash = appIdHash(appId);   // останнім: слот готовий
}

uint32_t thermoWarmLeftSec(const thermoState& st)
{
    if (!st.warmUntil) return 0;

    int32_t left = (int32_t)(st.warmUntil - millis());
    return left > 0 ? ((uint32_t)left + 999) / 1000 : 0;
}

// Кінець підігріву: далі — звичайний гістерезис від поточної температури (запит тепла скинуто,
// інакше кімната догрівала б до верхньої межі)
static void stopWarm(thermoState& vs, const char* why)
{
    vs.warmUntil = 0;
    vs.status &= ~LOCAL_THERMOSTAT_STATE;
    debugLog(LOG_THERMOSTAT, "warm app=%u: кінець — %s", vs.appHash, why);
}

static void applyWarmRequest()
{
    uint32_t hash = warmReqHash;
    if (!hash) return;

    bool on = warmReqOn;
    warmReqHash = 0;

    for (auto& vs : thermoStates)
    {
        if (vs.appHash != hash) continue;

        if (!on)
        {
            if (vs.warmUntil) stopWarm(vs, "скасовано");
            return;
        }

        float t;
        if (!getValue(vs.tkey, t))
        {
            debugLog(LOG_THERMOSTAT, "warm app=%u: немає температури — не вмикаю", hash);
            return;
        }

        vs.warmTo = min(t + THERMO_WARM_DELTA, THERMO_WARM_MAX);
        if (t >= vs.warmTo)
        {
            debugLog(LOG_THERMOSTAT, "warm app=%u: уже %.1f °C — не вмикаю (стеля %.1f)", hash, t,
                     THERMO_WARM_MAX);
            return;
        }

        vs.warmUntil = (millis() + THERMO_WARM_MS) | 1;   // | 1: нуль означає «ні»
        // провітрювання скасовується мовчки
        if (vs.airingUntil)
        {
            vs.airingUntil = 0;
            if (vs.alertKey) dropNotification(vs.alertKey);
        }
        debugLog(LOG_THERMOSTAT, "warm app=%u: старт, %.1f → %.1f °C, до 60 хв", hash, t, vs.warmTo);
        return;
    }

    debugLog(LOG_THERMOSTAT, "warm app=%u: термостат не знайдено", hash);
}

static void applyAiringRequest()
{
    uint32_t hash = airingReqHash;
    if (!hash) return;

    bool on = airingReqOn;
    airingReqHash = 0;

    for (auto& vs : thermoStates)
    {
        if (vs.appHash != hash) continue;

        // | 1: нуль означає «не провітрюємо»
        vs.airingUntil = on ? ((millis() + THERMO_AIRING_MS) | 1) : 0;
        if (on && vs.warmUntil) stopWarm(vs, "почалось провітрювання");
        // Сповіщення: «тривога» — іде провітрювання, нормалізація — скінчилось само (текст і звук
        // з картки). Скасували вручну — мовчки: людина й так знає. Після рестарту провітрювання
        // немає, а відновлену подію notification.cpp прибирає сам (термостат її не оновлює)
        if (vs.alertKey)
        {
            if (on) updateNotification(vs.alertKey, true);
            else dropNotification(vs.alertKey);
        }
        debugLog(LOG_THERMOSTAT, "airing app=%u: %s", hash,
                 on ? "старт, 15 хв" : "скасовано");
        return;
    }

    debugLog(LOG_THERMOSTAT, "airing app=%u: термостат не знайдено", hash);
}

struct thermoState * findthermoState(const char* id)
{
    uint32_t hash = appIdHash(id);

    for (auto& c : thermoStates)
    {
        if (c.appHash == hash)
            return &c;
    }

    return nullptr;
}

//
// Згладжена вулична температура — окремо від thermoStates, щоб не губилась
// при перечитуванні apps.json (thermoStateDirty після кожного збереження)
//
struct OutdoorEma {
    uint32_t key = 0;
    float ema = NAN;
    uint32_t ts = 0;      // millis() останнього врахованого виміру
};

#define OUTDOOR_SLOTS 4
static OutdoorEma outdoor[OUTDOOR_SLOTS];

static OutdoorEma* findOutdoor(uint32_t key, bool create)
{
    for (auto& o : outdoor)
        if (o.key == key) return &o;

    if (!create) return nullptr;

    for (auto& o : outdoor)
    {
        if (o.key == 0)
        {
            o.key = key;
            return &o;
        }
    }
    return nullptr;
}

static void updateOutdoor(uint32_t key)
{
    OutdoorEma* o = findOutdoor(key, true);
    if (!o) return;

    ValueEntry* ve = getEntry(key);
    float t;
    if (!ve || !ve->online || !getValue(key, t)) return;
    if (t < -50 || t > 60) return;

    uint32_t now = millis();

    if (isnan(o->ema))
    {
        o->ema = t;
    }
    else
    {
        float dt = (now - o->ts) / 1000.0f;
        o->ema += (t - o->ema) * dt / (WEATHER_TAU_S + dt);
    }
    o->ts = now;
}

bool thermoOutdoor(uint32_t outKey, float& t)
{
    OutdoorEma* o = findOutdoor(outKey, false);
    if (!o || isnan(o->ema)) return false;
    if (millis() - o->ts > WEATHER_STALE_MS) return false;

    t = o->ema;
    return true;
}

bool thermoWeatherActive(const thermoState& st)
{
    float t;
    return (st.status & WEATHER_ENABLED) &&
           !isnan(st.wAdd) &&
           thermoOutdoor(st.outKey, t);
}

static void updateWeatherSetpoint(thermoState& st)
{
    float out;
    if (!thermoOutdoor(st.outKey, out)) return;

    float cold = constrain(WEATHER_REF_OUT - out, 0.0f, WEATHER_SPAN);
    float target = roundf(st.wK * cold * 10.0f) / 10.0f;

    if (isnan(st.wAdd) || fabsf(target - st.wAdd) >= WEATHER_STEP - 0.01f)
    {
        debugLog(LOG_THERMOSTAT, "weather app=%u out=%.1f add %.1f -> %.1f",
                 st.appHash, out, st.wAdd, target);
        st.wAdd = target;
    }
}

// ===== Задана з розкладу =====
// Пише loop (handleScheduler), читає й веб-обробник статусу — короткий критичний розділ
static ThermoSched thermoSched[THERMO_SCHED_SLOTS];
static uint8_t thermoSchedNum = 0;
static portMUX_TYPE thermoSchedMux = portMUX_INITIALIZER_UNLOCKED;

void thermoScheduleSet(const ThermoSched* list, uint8_t count)
{
    if (count > THERMO_SCHED_SLOTS) count = THERMO_SCHED_SLOTS;

    // у журнал — лише зміни: подія почалась, закінчилась чи змінилась задана
    for (uint8_t i = 0; i < count; i++) {
        ThermoSched was;
        if (!thermoScheduleFor(list[i].appHash, was) || was.set != list[i].set)
            debugLog(LOG_THERMOSTAT, "розклад app=%u: задана %.1f до %02d:%02d", list[i].appHash, list[i].set,
                     list[i].endMin / 60, list[i].endMin % 60);
    }
    for (uint8_t i = 0; i < thermoSchedNum; i++) {
        bool still = false;
        for (uint8_t j = 0; j < count; j++) still |= list[j].appHash == thermoSched[i].appHash;
        if (!still) debugLog(LOG_THERMOSTAT, "розклад app=%u: закінчився — знову день / ніч", thermoSched[i].appHash);
    }

    portENTER_CRITICAL(&thermoSchedMux);
    memcpy(thermoSched, list, count * sizeof(ThermoSched));
    thermoSchedNum = count;
    portEXIT_CRITICAL(&thermoSchedMux);
}

bool thermoScheduleFor(uint32_t appHash, ThermoSched& out)
{
    bool found = false;
    portENTER_CRITICAL(&thermoSchedMux);
    for (uint8_t i = 0; i < thermoSchedNum; i++)
        if (thermoSched[i].appHash == appHash) { out = thermoSched[i]; found = true; break; }
    portEXIT_CRITICAL(&thermoSchedMux);
    return found;
}

// Діючі межі: задана ∓ гістерезис; з компенсацією — плюс морозна надбавка (не вище max).
// Задана ≤ THERMO_NO_HEAT_SET — «не гріти»: надбавки немає (лише захист від замерзання).
// Діє подія розкладу — задана з неї; max обмежує лише надбавку, задану з розкладу не зрізає
void thermoLimits(const thermoState& st, bool night, float& lowLimit, float& highLimit)
{
    ThermoSched sc;
    bool sched = thermoScheduleFor(st.appHash, sc);
    float set = sched ? sc.set : (night ? st.wNightBase : st.wBase);
    float cap = sched ? max(set, st.wMax) : st.wMax;

    // морозна надбавка — і вдень, і вночі: холодні стіни відчуваються й уночі
    if (set > THERMO_NO_HEAT_SET && thermoWeatherActive(st))
        set = min(set + st.wAdd, cap);

    lowLimit = set - st.wHyst;
    highLimit = set + st.wHyst;
}

void processthermoStateLogic()
{
    static uint32_t lastRun = 0;
    static bool boilerState = false;
    static bool outputsSynced = false;   // після старту котел ще не узгоджено з кімнатами

    if (millis() < 30000) return;

    // запит провітрювання — виконати одразу, а не за 10 с
    if (!airingReqHash && !warmReqHash && millis() - lastRun < 10000) return;

    lastRun = millis();

    ensurethermoStatesLoaded();
    applyAiringRequest();
    applyWarmRequest();

    if (thermoStates.empty()) return;
   
    
    bool heatRequest = false;
    bool night = isNightHours();
    uint8_t waiting = 0;    // увімкнені термостати без даних

    //
    // Вулична температура для погодної компенсації (кожен датчик — раз за прохід)
    //
    for (auto& vs : thermoStates)
    {
        if (!(vs.status & WEATHER_ENABLED)) continue;

        bool seen = false;
        for (auto& p : thermoStates)
        {
            if (&p == &vs) break;
            if ((p.status & WEATHER_ENABLED) && p.outKey == vs.outKey) { seen = true; break; }
        }
        if (!seen) updateOutdoor(vs.outKey);

        updateWeatherSetpoint(vs);
    }

    //
    // Оновлення станів термостатів
    //
    for (auto& vs : thermoStates)
    {
        //
        // Термостат виключений з автоматизації
        //
        if (!(vs.status & LOCAL_THERMOSTAT_ENABLED))
        {
            vs.status &= ~LOCAL_THERMOSTAT_STATE;
            if (vs.warmUntil) stopWarm(vs, "термостат вимкнено");
            // провітрювання, почате до вимкнення, теж закінчується — зі сповіщенням
            if (vs.airingUntil && !thermoAiringLeftSec(vs))
            {
                vs.airingUntil = 0;
                if (vs.alertKey) updateNotification(vs.alertKey, false);
            }
            continue;
        }

        //
        // Провітрювання: кімната тепла не просить, клапан закриється нижче.
        // Після нього — звичайний гістерезис від поточної температури
        //
        if (vs.airingUntil)
        {
            if (thermoAiringLeftSec(vs) > 0)
            {
                vs.status &= ~LOCAL_THERMOSTAT_STATE;
                continue;
            }

            vs.airingUntil = 0;
            debugLog(LOG_THERMOSTAT, "airing app=%u: завершено", vs.appHash);
            if (vs.alertKey) updateNotification(vs.alertKey, false);
        }

        float t;
        bool haveT = getValue(vs.tkey, t);

        //
        // «Мені холодно»: просить тепла незалежно від меж, доки не нагріється, не вийде час
        // або датчик не замовкне
        //
        if (vs.warmUntil)
        {
            ValueEntry* ve = getEntry(vs.tkey);
            bool stale = !haveT || !ve || !ve->online || millis() - ve->lastSuccessTs > THERMO_WARM_STALE_MS;

            if (!globalThermostatEnabled) stopWarm(vs, "опалення вимкнено");
            else if (!thermoWarmLeftSec(vs)) stopWarm(vs, "60 хв минуло");
            else if (stale) stopWarm(vs, "немає свіжої температури");
            else if (t >= vs.warmTo) stopWarm(vs, "нагрілось");
            else
            {
                vs.status |= LOCAL_THERMOSTAT_STATE;
                heatRequest = true;
                continue;
            }
        }

        if (!haveT)
        {
            waiting++;
            continue;
        }

        float lowLimit;
        float highLimit;
        thermoLimits(vs, night, lowLimit, highLimit);

        bool requestHeat =
            (vs.status & LOCAL_THERMOSTAT_STATE);

        //
        // Гістерезис
        //
        if (t < lowLimit)requestHeat = true;
        else if (t > highLimit) requestHeat = false;
     

        if (requestHeat)
        {
            vs.status |= LOCAL_THERMOSTAT_STATE;
            heatRequest = true;
        }
        else
        {
            vs.status &= ~LOCAL_THERMOSTAT_STATE;
        }
    }

    //
    // Глобальне вимкнення опалення
    //
    if (!globalThermostatEnabled)
    {
        heatRequest = false;
    }

    //
    // Після старту: поки не всі кімнати прислали температуру (до THERMO_SYNC_WAIT_MS),
    // котел і клапани не чіпаємо — лишаються як були до рестарту
    //
    if (!outputsSynced)
    {
        if (waiting && millis() < THERMO_SYNC_WAIT_MS) return;

        outputsSynced = true;

        //
        // Перший прохід — стан котла надсилаємо завжди: до рестарту його могли
        // ввімкнути, а boilerState після старту — false (BUG-19). Вимкнену групу
        // не чіпаємо — котлом тоді керують вручну
        //
        if (globalThermostatEnabled)
        {
            debugLog(LOG_THERMOSTAT, "boiler sync after start: %s (без даних: %u)",
                     heatRequest ? "ON" : "OFF", waiting);
            setBoilerControl(globalBoilerKey, heatRequest);
            boilerState = heatRequest;
        }
    }

    //
    // Керування котлом тільки при зміні стану
    //
    if (heatRequest != boilerState)
    {
        setBoilerControl(globalBoilerKey, heatRequest);
        boilerState = heatRequest;
    }

    //
    // Керування клапанами
    //
    if (!heatRequest)
    {
        //
        // Котел вимкнений
        // Закриваємо всі клапани: NC-головки знеструмлені — мінімальне споживання
        //
        for (auto& vs : thermoStates)
        {
            if ((vs.status & VALVE_OPENED) || !(vs.status & VALVE_SYNCED))
            {
                setValveControl(vs.valveKey, CLOSE_VALVE);
                vs.status &= ~VALVE_OPENED;
                vs.status |= VALVE_SYNCED;
            }
        }
    }
    else
    {
        //
        // Котел працює
        //
        for (auto& vs : thermoStates)
        {
            bool shouldOpen = false;

            if (vs.status & LOCAL_THERMOSTAT_ENABLED)
            {
                shouldOpen =
                    (vs.status & LOCAL_THERMOSTAT_STATE);
            }

            bool valveOpened =
                (vs.status & VALVE_OPENED);
            bool synced =
                (vs.status & VALVE_SYNCED);

            if (shouldOpen && (!valveOpened || !synced))
            {
                setValveControl(vs.valveKey, OPEN_VALVE);
                vs.status |= VALVE_OPENED | VALVE_SYNCED;
            }
            else if (!shouldOpen && (valveOpened || !synced))
            {
                setValveControl(vs.valveKey, CLOSE_VALVE);
                vs.status &= ~VALVE_OPENED;
                vs.status |= VALVE_SYNCED;
            }
        }
    }
}

void setBoilerControl(uint32_t boilerKey, bool state)
{

    if (state)setControlValue(boilerKey, 1);
    else setControlValue(boilerKey, 0);
   
}

void setValveControl(uint32_t valveKey, bool state)
{
    // клапан «Відсутній» (0): кімната лише вмикає котел
    if (!valveKey) return;

    if (state)setControlValue(valveKey, 1);
    else setControlValue(valveKey, 0);
    
}
bool handlethermoStates(
    JsonObject app,
    Print& out,
    bool& firstField)
{
    const char* typeId =
        app["typeId"] | "";

    if (strcmp(typeId, "thermostat") != 0)
        return false;

    bool offline = false;

    const char* id =
        app["id"] | "";

    thermoState* st =
        findthermoState(id);

    JsonObject inputs =
        app["inputs"].as<JsonObject>();

    if (inputs.isNull())
        offline = true;

    uint32_t keyt =
        inputs["temperature"].as<uint32_t>() | 0;

    if (keyt == 0)
        offline = true;

    JsonObject preset =
        app["preset"].as<JsonObject>();

    if (preset.isNull())
        offline = true;

    float t = 0;

    if (!getValue(keyt, t))
        offline = true;

    ValueEntry* ve =
        getEntry(keyt);

    bool online =
        ve && ve->online;

    const char* icon =
        app["icon"] | "fa-temperature-half";

    //-------------------------------------------------
    // OFFLINE
    //-------------------------------------------------
    writeCommonFields(app,out,firstField);

    // секунд до кінця провітрювання; поле є лише в термостата — за ним сторінка показує кнопку
    if (st)
    {
        jsonUInt(out, firstField, "airing", thermoAiringLeftSec(*st));
        // «Мені холодно»: секунд до кінця, до якої температури; без клапана гріє весь будинок
        jsonUInt(out, firstField, "warm", thermoWarmLeftSec(*st));
        if (st->warmUntil) jsonFloat(out, firstField, "warmTo", st->warmTo);
        if (!st->valveKey) jsonBool(out, firstField, "noValve", true);
        // задана вдень / вночі — для вікна на головній (зміна — POST /api/settings/set {id, base, nbase})
        jsonFloat(out, firstField, "base", st->wBase, 1);
        jsonFloat(out, firstField, "nbase", st->wNightBase, 1);
    }

    if (offline || !online || !st)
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
            icon);

        jsonBool(
            out,
            firstField,
            "online",
            false);

        return true;
    }

    //-------------------------------------------------
    // ONLINE
    //-------------------------------------------------

    jsonBool(
        out,
        firstField,
        "online",
        true);

    jsonString(
        out,
        firstField,
        "icon",
        icon);

    char tempBuf[16];

    snprintf(
        tempBuf,
        sizeof(tempBuf),
        "%.1f",
        t);

    jsonString(
        out,
        firstField,
        "value",
        tempBuf);

    jsonString(
        out,
        firstField,
        "status",
        (st->status & LOCAL_THERMOSTAT_STATE)
            ? "WARN"
            : "OK");

    uint32_t airingLeft =
        thermoAiringLeftSec(*st);
    uint32_t warmLeft =
        thermoWarmLeftSec(*st);

    //-------------------------------------------------
    // Межі
    //-------------------------------------------------

    bool night =
        isNightHours();

    float lowLimit;
    float highLimit;
    thermoLimits(*st, night, lowLimit, highLimit);

    //-------------------------------------------------
    // meta[]
    //-------------------------------------------------

    if (!firstField)
        out.print(",");

    firstField = false;

    out.print("\"meta\":[");

    bool firstMeta = true;

    auto beginMetaObject = [&]()
    {
        if (!firstMeta)
            out.print(",");

        firstMeta = false;

        out.print("{");
    };

    //
    // Температура
    //

    beginMetaObject();

    out.printf(
        "\"name\":\"Температура\","
        "\"val\":\"%s\","
        "\"key\":%u,"
        "\"units\":\"°C\"",
        tempBuf,
        keyt);

    out.print("}");

    //
    // Межі
    //

    char rangeBuf[32];

    snprintf(
        rangeBuf,
        sizeof(rangeBuf),
        "%.1f - %.1f",
        lowLimit,
        highLimit);

    beginMetaObject();

    out.printf(
        "\"name\":\"Межі\","
        "\"val\":\"%s\","
        "\"units\":\"°C\"",
        rangeBuf);

    out.print("}");

    //
    // Розклад: подія «задана температура» діє зараз
    //
    ThermoSched sc;
    if (thermoScheduleFor(st->appHash, sc))
    {
        beginMetaObject();
        if (sc.set <= THERMO_NO_HEAT_SET)
            out.printf("\"name\":\"Розклад\",\"val\":\"не гріти до %02d:%02d\"", sc.endMin / 60, sc.endMin % 60);
        else
            out.printf("\"name\":\"Розклад\",\"val\":\"%.1f °C до %02d:%02d\"", sc.set, sc.endMin / 60, sc.endMin % 60);
        out.print("}");
    }

    //
    // Погодна компенсація
    //

    if (st->status & WEATHER_ENABLED)
    {
        float outT;
        bool active = thermoWeatherActive(*st) && thermoOutdoor(st->outKey, outT);

        beginMetaObject();

        if (active)
            out.printf(
                "\"name\":\"Вулиця (згл.)\","
                "\"val\":\"%.1f\","
                "\"units\":\"°C\"",
                outT);
        else
            out.print(
                "\"name\":\"Погода\","
                "\"val\":\"немає даних — без надбавки\"");

        out.print("}");
    }

    //
    // Провітрювання
    //

    if (airingLeft)
    {
        beginMetaObject();

        // назва не вміщується у вузьку клітинку на телефоні — показуємо іконку
        out.printf(
            "\"name\":\"Провітрювання\","
            "\"icon\":\"fa-wind\","
            "\"val\":\"%u\","
            "\"units\":\"хв\"",
            (unsigned)((airingLeft + 59) / 60));

        out.print("}");
    }

    //
    // «Мені холодно»: до якої температури гріє
    //

    if (warmLeft)
    {
        beginMetaObject();

        out.printf(
            "\"name\":\"Підігрів\","
            "\"icon\":\"fa-fire\","
            "\"val\":\"%.1f\","
            "\"units\":\"°C\"",
            st->warmTo);

        out.print("}");
    }

    //
    // Клапан
    //

    beginMetaObject();

    out.printf(
        "\"name\":\"Клапан\","
        "\"val\":\"%s\"",
        !st->valveKey
            ? "Відсутній"
            : (st->status & VALVE_OPENED)
                ? "Відкр"
                : "Закр");

    out.print("}");

    out.print("]");

    return true;
}
