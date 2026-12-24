// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later

#include <Arduino.h>
#include "measurement.h"
#include "appvaluecontrol.h"
#include "server_applications.h"
#include "core.h"

std::vector<ValueState> ValueStates;
bool ValueStateDirty = true;

static bool app_enabled = true;

extern bool timeIsValid;

#define VC_TICK_MS      5000      // оцінка умов; затримки — з цим кроком
#define VC_NODATA_MS    300000UL  // «немає даних» — після 5 хв без значення
#define VC_EQ_TOL       0.01f     // «=» і «≠» для дробових значень — з допуском

// Стан після затримок для /api/apps/status (задача AsyncTCP): окремий масив фіксованого
// розміру, а не ValueStates — вектор цикл перебудовує, читати його з іншої задачі не можна
struct VcLive {
    uint32_t appHash;
    int8_t alarm;
};
#define VC_LIVE_MAX 16
static VcLive vcLive[VC_LIVE_MAX];
static volatile uint8_t vcLiveN = 0;

// ===== Умови =====

static uint8_t parseOp(const char* s)
{
    if (!strcmp(s, "<"))  return VC_LT;
    if (!strcmp(s, "<=")) return VC_LE;
    if (!strcmp(s, ">=")) return VC_GE;
    if (!strcmp(s, "="))  return VC_EQ;
    if (!strcmp(s, "!=")) return VC_NE;
    return VC_GT;
}

// "HH:MM" → хвилини доби; -1 — не час
static int parseHm(const char* s)
{
    int h, m;
    if (!s || sscanf(s, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return -1;
    return h * 60 + m;
}

// Умови застосунку: новий формат conds[] або старий (одне значення, межі llimit/hlimit)
static uint8_t readConds(JsonObject app, VcCond* c, bool& any, bool& legacy)
{
    uint8_t n = 0;
    JsonArray arr = app["conds"];

    legacy = arr.isNull() || arr.size() == 0;

    if (!legacy)
    {
        any = strcmp(app["mode"] | "all", "any") == 0;

        for (JsonObject o : arr)
        {
            if (n >= VC_MAX_CONDS) break;

            // «час доби»: без входу, лише межі
            if (strcmp(o["src"] | "", "time") == 0)
            {
                int f = parseHm(o["from"] | ""), t = parseHm(o["to"] | "");
                if (f < 0 || t < 0 || f == t) continue;
                c[n] = VcCond();
                c[n].time = true;
                c[n].from = f;
                c[n].to = t;
                n++;
                continue;
            }

            uint32_t key = o["key"] | 0u;
            if (!key) continue;

            c[n].key = key;
            c[n].v = o["v"] | 0.0f;
            c[n].op = parseOp(o["op"] | ">");
            c[n].ctrl = strcmp(o["src"] | "", "ctrl") == 0;
            c[n].h = fabsf(o["h"] | 0.0f);
            n++;
        }

        return n;
    }

    // старий формат: тривога, якщо значення > hlimit або < llimit
    JsonObject inputs = app["inputs"];
    if (inputs.isNull() || inputs.size() == 0) return 0;

    uint32_t key = (*inputs.begin()).value().as<uint32_t>();
    if (!key) return 0;

    JsonObject preset = app["preset"];

    any = true;
    c[0].key = key; c[0].op = VC_GT; c[0].v = preset["hlimit"] | 0.0f;
    c[1].key = key; c[1].op = VC_LT; c[1].v = preset["llimit"] | 0.0f;

    return 2;
}

// Значення входу умови: false — даних немає
static bool condInput(const VcCond& c, float& x)
{
    // «час доби»: x — хвилина доби; час не встановлено (немає NTP і RTC) — даних немає
    if (c.time)
    {
        if (!timeIsValid) return false;
        time_t now = time(nullptr);
        struct tm tm;
        localtime_r(&now, &tm);
        x = tm.tm_hour * 60 + tm.tm_min;
        return true;
    }

    if (c.ctrl)
    {
        int s;
        if (!getControlValue(c.key, s)) return false;
        x = s;
        return true;
    }

    return getValue(c.key, x);
}

static bool condTrue(const VcCond& c, float x, bool was = false)
{
    if (c.time)
        return c.from < c.to ? (x >= c.from && x < c.to) : (x >= c.from || x < c.to);

    // гістерезис: умова, що вже виконувалась, тримається в смузі h за порогом
    if (was && c.h > 0)
    {
        switch (c.op)
        {
            case VC_LT: case VC_LE: return x < c.v + c.h;
            case VC_GT: case VC_GE: return x > c.v - c.h;
            default: break;     // «=» і «≠» — без гістерезису
        }
    }

    switch (c.op)
    {
        case VC_LT: return x < c.v;
        case VC_LE: return x <= c.v;
        case VC_GE: return x >= c.v;
        case VC_EQ: return fabsf(x - c.v) < VC_EQ_TOL;
        case VC_NE: return fabsf(x - c.v) >= VC_EQ_TOL;
        default:    return x > c.v;
    }
}

// -1 — даних хоч одного входу немає (стан не змінюємо), 0 — норма, 1 — тривога.
// st — стан умов з минулої оцінки (гістерезис), оновлюється; nullptr — без гістерезису (сторінки)
static int evalConds(const VcCond* c, uint8_t n, bool any, bool* st = nullptr)
{
    if (!n) return -1;

    bool all = true, one = false;
    bool t[VC_MAX_CONDS];

    for (uint8_t i = 0; i < n; i++)
    {
        float x;
        if (!condInput(c[i], x)) return -1;

        t[i] = condTrue(c[i], x, st && st[i]);
        all = all && t[i];
        one = one || t[i];
    }

    if (st)
        for (uint8_t i = 0; i < n; i++) st[i] = t[i];

    return (any ? one : all) ? 1 : 0;
}

// ===== Завантаження =====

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

            StaticJsonDocument<1536> app;
            if (deserializeJson(app, objJson)) return;

            const char* typeId = app["typeId"] | "";
            if (strcmp(typeId, "value_control") != 0) return;

            if (app.overflowed())
                debugLog(LOG_CTRL, "Value %s: застосунок не вмістився в документ", app["id"] | "");

            JsonObject alert = app["alert"];
            if (!alert.containsKey("id")) return;

            JsonObject preset = app["preset"].as<JsonObject>();
            if (preset.isNull()) return;

            JsonObject group = app["group"].as<JsonObject>();

            if (!group.isNull())
            {
                if (!groupSeen) { app_enabled = group["enabled"] | true; groupSeen = true; }
            }

            ValueState vs;
            bool legacy;
            vs.n = readConds(app.as<JsonObject>(), vs.c, vs.any, legacy);
            if (!vs.n) return;

            vs.enabled = app["enabled"] | false;
            vs.alertKey = alert["id"].as<uint32_t>();
            vs.night = alert["night"] | true;
            vs.appHash = appIdHash(app["id"] | "");
            vs.outKey = app["controls"]["output"] | 0u;
            vs.invert = (preset["invert"] | 0) != 0;
            vs.noData = (preset["noData"] | 0) != 0;
            vs.dOn = constrain((int)(preset["dOn"] | 0), 0, 65535);
            vs.dOff = constrain((int)(preset["dOff"] | 0), 0, 65535);
            strlcpy(vs.name, app["name"] | "", sizeof(vs.name));

            for (const auto& p : prev)
                if (p.appHash == vs.appHash && p.outKey == vs.outKey && p.invert == vs.invert)
                {
                    vs.alarm = p.alarm;
                    vs.pendSince = p.pendSince;
                    vs.lostSince = p.lostSince;
                    vs.lostSent = p.lostSent;
                    memcpy(vs.ct, p.ct, sizeof(vs.ct));
                    break;
                }

            ValueStates.push_back(vs);
        });

    // без групи — модуль увімкнений; файл не прочитано — стан не чіпаємо
    if (readOk && !groupSeen) app_enabled = true;
}

// ===== Логіка =====

// «Немає даних» — системне сповіщення sys:nodata (не через тривогу застосунку: у неї свої тексти й звуки);
// ніч і канали — у сповіщенні на сторінці сповіщень (з 2.2.0)
static void noDataNotify(ValueState& vs, bool lost)
{
    bool en = strcmp(uiLang, "en") == 0;
    char msg[128];

    if (lost)
        snprintf(msg, sizeof(msg), en ? "⚠ %s: no data from the condition sensors" : "⚠ %s: немає даних від датчиків умови", vs.name);
    else
        snprintf(msg, sizeof(msg), en ? "🆗 %s: data is coming again" : "🆗 %s: дані знову надходять", vs.name);

    notifySystem("sys:nodata", lost, vs.name, String(msg));
}

void processValueStateLogic() {

    static uint32_t lastRun = 0;
    if (millis() < 30000) return;   // після старту дані ще не встигли прийти
    if (millis() - lastRun < VC_TICK_MS) return;
    lastRun = millis();

    ensureValueStatesLoaded();

    if (ValueStates.empty() || !app_enabled) { vcLiveN = 0; return; }

    uint32_t now = millis();

    for (auto& vs : ValueStates) {
        if (!vs.enabled) continue;

        int r = evalConds(vs.c, vs.n, vs.any, vs.ct);

        // ----- даних немає: стан, тривога й вихід лишаються як були -----
        if (r < 0)
        {
            vs.pendSince = 0;
            if (vs.alarm >= 0) updateNotification(vs.alertKey, vs.alarm);

            if (vs.noData)
            {
                if (!vs.lostSince) vs.lostSince = now | 1;
                if (!vs.lostSent && now - vs.lostSince >= VC_NODATA_MS)
                {
                    noDataNotify(vs, true);
                    vs.lostSent = true;
                }
            }
            continue;
        }

        if (vs.lostSent) noDataNotify(vs, false);
        vs.lostSince = 0;
        vs.lostSent = false;

        if (vs.alarm == r)
        {
            vs.pendSince = 0;
            updateNotification(vs.alertKey, r);
            continue;
        }

        // ----- перехід: чекаємо затримку -----
        // Перша оцінка після старту: норма — одразу (вирівнює реле, як раніше); тривога, що
        // висіла до рестарту, — теж одразу, інакше вона зникла б після пільгового періоду
        // сповіщень і прийшла б у Telegram удруге
        bool immediate = vs.alarm < 0 && (r == 0 || notificationAlertActive(vs.alertKey));
        uint32_t d = (r ? vs.dOn : vs.dOff) * 1000UL;

        if (!immediate && d)
        {
            if (!vs.pendSince) vs.pendSince = now | 1;
            if (now - vs.pendSince < d)
            {
                if (vs.alarm >= 0) updateNotification(vs.alertKey, vs.alarm);
                continue;
            }
        }

        vs.pendSince = 0;
        vs.alarm = r;
        updateNotification(vs.alertKey, r);

        // Вихід — лише на зміну «тривога ↔ норма»: ручна команда (застосунок «Керування
        // пристроєм») тримається до наступної зміни. Після старту реле лишається, як збережене
        // в /controls.json; перша оцінка вирівнює його (setControlValue нічого не робить, якщо стан той самий)
        if (vs.outKey)
        {
            int out = ((bool)r != vs.invert) ? 1 : 0;
            setControlValue(vs.outKey, out);
            debugLog(LOG_CTRL, "Value %s: %s → вихід %u = %d",
                     vs.name, r ? "тривога" : "норма", vs.outKey, out);
        }
    }

    uint8_t n = 0;
    for (auto& vs : ValueStates)
    {
        if (n >= VC_LIVE_MAX) break;
        vcLive[n].appHash = vs.appHash;
        vcLive[n].alarm = vs.enabled ? vs.alarm : -1;
        n++;
    }
    vcLiveN = n;
}

// ===== Статус для сторінок =====

static int liveAlarm(uint32_t appHash)
{
    uint8_t n = vcLiveN;
    for (uint8_t i = 0; i < n; i++)
        if (vcLive[i].appHash == appHash) return vcLive[i].alarm;
    return -1;
}

// до 2 знаків без хвостових нулів: 1, 1.25, 21.5
static void fmtValue(char* buf, size_t size, float value)
{
    snprintf(buf, size, "%.2f", value);
    char* dot = strchr(buf, '.');
    if (dot)
    {
        char* end = buf + strlen(buf) - 1;
        while (end > dot && *end == '0') *end-- = 0;
        if (end == dot) *end = 0;
    }
}

static void writeOutputMeta(Print& out, uint32_t outKey)
{
    int st;
    bool known = getControlValue(outKey, st);

    out.print("},{");
    bool f = true;
    jsonString(out, f, "name", "Вихід");
    jsonString(out, f, "val", !known ? "--" : st ? "увімкнено" : "вимкнено");
    jsonString(out, f, "units", "");
}

// meta[] старого формату (одне значення й межі) — як до 1.1.110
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

    if (outKey) writeOutputMeta(out, outKey);

    out.print("}]");
}

// meta[] умов: рядок на кожен вхід (повтори ключа — один раз), одиниці застосунку — для першого
static void writeCondMeta(Print& out, bool& firstField, JsonObject app, const VcCond* c, uint8_t n, const char* unit, uint32_t outKey)
{
    jsonField(out, firstField, "meta");
    out.print("[");

    JsonArray arr = app["conds"];
    bool firstItem = true;

    for (uint8_t i = 0; i < n; i++)
    {
        if (c[i].time) continue;   // «час доби» на картці не показуємо: це не вхід

        bool dup = false;
        for (uint8_t j = 0; j < i; j++) dup = dup || (!c[j].time && c[j].key == c[i].key);
        if (dup) continue;

        float x = 0;
        char val[16] = "--";
        if (condInput(c[i], x)) fmtValue(val, sizeof(val), x);

        const char* nm = arr[i]["n"] | (c[i].ctrl ? "Вихід" : "Значення");

        if (!firstItem) out.print("},");
        out.print("{");
        firstItem = false;

        bool f = true;
        jsonString(out, f, "name", nm);
        jsonString(out, f, "val", c[i].ctrl && strcmp(val, "--") ? (x ? "увімкнено" : "вимкнено") : val);
        if (!c[i].ctrl) jsonUInt(out, f, "key", c[i].key);
        jsonString(out, f, "units", (i == 0 && !c[i].ctrl) ? unit : "");
    }

    if (outKey)
    {
        if (firstItem) { out.print("{"); bool f = true; jsonString(out, f, "name", "Вихід"); jsonString(out, f, "val", "--"); firstItem = false; }
        else writeOutputMeta(out, outKey);
    }

    out.print(firstItem ? "]" : "}]");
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

    VcCond c[VC_MAX_CONDS];
    bool any = false, legacy = true;
    uint8_t n = readConds(app, c, any, legacy);

    writeCommonFields(app, out, firstField);

    const char* unit =
        app["unit"] | "";

    uint32_t outKey =
        app["controls"]["output"] | 0u;

    const char* icon =
        app["icon"] | "fa-triangle-exclamation";

    // перший виміряний вхід — для «value» (рядок стану, графік)
    int first = -1;
    for (uint8_t i = 0; i < n && first < 0; i++)
        if (!c[i].ctrl && !c[i].time) first = i;

    float value = 0;
    bool haveValue = first >= 0 && getValue(c[first].key, value);

    char valBuf[16] = "--";
    if (haveValue) fmtValue(valBuf, sizeof(valBuf), value);

    if (legacy)
        writeValueMeta(out, firstField, valBuf, n ? c[0].key : 0, unit,
                       preset["llimit"] | 0.0f, preset["hlimit"] | 0.0f, outKey);
    else
        writeCondMeta(out, firstField, app, c, n, unit, outKey);

    // зв'язок — з усіма виміряними входами
    bool online = n > 0;
    for (uint8_t i = 0; i < n; i++)
    {
        if (c[i].ctrl || c[i].time) continue;
        ValueEntry* ve = getEntry(c[i].key);
        online = online && ve && ve->online;
    }

    // стан — після затримок (з циклу); ще не оцінено — за поточними даними
    int r = evalConds(c, n, any);
    int alarm = liveAlarm(appIdHash(app["id"] | ""));
    if (alarm < 0) alarm = r;

    if (first >= 0) jsonUInt(out, firstField, "key", c[first].key);
    jsonBool(out, firstField, "online", online);

    if (haveValue) jsonFloat(out, firstField, "value", value);
    else jsonString(out, firstField, "value", "--");

    jsonString(out, firstField, "unit", unit);

    jsonString(
        out,
        firstField,
        "status",
        (!online || r < 0) ? "OFFLINE" : alarm > 0 ? "WARN" : "OK");

    jsonString(out, firstField, "icon", icon);

    return true;
}
