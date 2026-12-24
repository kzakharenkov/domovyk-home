// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include "webhook.h"
#include "time_manager.h"
#include "notification.h"    // urlEncode

// ============================================================
// Підстановки
// ============================================================

static void appendJsonEscaped(String& out, const char* s)
{
    for (; *s; s++)
    {
        char c = *s;
        switch (c)
        {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if ((uint8_t)c < 0x20)
                {
                    char b[8];
                    snprintf(b, sizeof(b), "\\u%04x", (uint8_t)c);
                    out += b;
                }
                else out += c;
        }
    }
}

static void appendEncoded(String& out, const char* s, uint8_t enc)
{
    if (enc == 1) appendJsonEscaped(out, s);
    else if (enc == 2) out += urlEncode(String(s));
    else out += s;
}

// до 2 знаків без хвостових нулів: 1, 1.25, 211.3
static void fmtNum(char* buf, size_t size, float x)
{
    snprintf(buf, size, "%.2f", x);
    char* dot = strchr(buf, '.');
    if (!dot) return;
    char* end = buf + strlen(buf) - 1;
    while (end > dot && *end == '0') *end-- = 0;
    if (end == dot) *end = 0;
}

String webhookExpand(const char* tpl, const WebhookVars& vars, uint8_t enc)
{
    String out;
    if (!tpl) return out;
    out.reserve(strlen(tpl) + 64);

    for (const char* p = tpl; *p; )
    {
        if (*p != '{')
        {
            out += *p++;
            continue;
        }

        const char* end = strchr(p, '}');
        if (!end || end - p > 8)
        {
            out += *p++;
            continue;
        }

        char name[8];
        size_t n = end - p - 1;
        memcpy(name, p + 1, n);
        name[n] = 0;

        char num[24];
        bool known = true;

        if (!strcmp(name, "text")) appendEncoded(out, vars.text, enc);
        else if (!strcmp(name, "name")) appendEncoded(out, vars.name, enc);
        else if (!strcmp(name, "state")) appendEncoded(out, vars.state, enc);
        else if (!strcmp(name, "night")) out += isNightHours() ? "true" : "false";
        else if (!strcmp(name, "ts")) { snprintf(num, sizeof(num), "%lu", (unsigned long)vars.ts); out += num; }
        else if (name[0] == 'v' && name[1] >= '1' && name[1] < '1' + WH_VARS && !name[2])
        {
            uint8_t i = name[1] - '1';
            if (vars.vok & (1 << i)) fmtNum(num, sizeof(num), vars.v[i]);
            else strcpy(num, enc == 1 ? "null" : "--");   // у JSON — щоб вміст лишався правильним
            out += num;
        }
        else known = false;

        if (known) p = end + 1;
        else out += *p++;     // невідомі фігурні дужки (JSON-шаблон) — як є
    }

    return out;
}

// ============================================================
// Приховування секретів (сторінки бачать усі в домашній мережі)
// ============================================================

static bool secretParam(const String& name)
{
    String n = name;
    n.toLowerCase();
    return n.indexOf("key") >= 0 || n.indexOf("token") >= 0 || n.indexOf("secret") >= 0 ||
           n.indexOf("pass") >= 0 || n.indexOf("sig") >= 0;
}

// Адреса: токен бота Telegram (/bot<id>:<секрет>/) і значення параметрів key/token/secret/pass/sig
String webhookMaskUrl(const String& url)
{
    String u = url;

    int b = u.indexOf("/bot");
    if (b >= 0)
    {
        int colon = u.indexOf(':', b);
        int slash = u.indexOf('/', b + 4);
        if (colon > 0 && (slash < 0 || colon < slash))
            u = u.substring(0, colon + 1) + WH_MASK + (slash > 0 ? u.substring(slash) : String());
    }

    int q = u.indexOf('?');
    if (q < 0) return u;

    String out = u.substring(0, q + 1);
    String rest = u.substring(q + 1);
    bool first = true;

    while (rest.length())
    {
        int amp = rest.indexOf('&');
        String part = amp >= 0 ? rest.substring(0, amp) : rest;
        rest = amp >= 0 ? rest.substring(amp + 1) : String();

        int eq = part.indexOf('=');
        if (eq > 0 && secretParam(part.substring(0, eq)))
            part = part.substring(0, eq + 1) + WH_MASK;

        if (!first) out += '&';
        out += part;
        first = false;
    }

    return out;
}

// Заголовок: «Назва: •••»
String webhookMaskHeader(const String& h)
{
    int c = h.indexOf(':');
    if (c < 0 || h.substring(c + 1).length() == 0) return h;
    return h.substring(0, c + 1) + " " + WH_MASK;
}

// Поле зі сторінки: якщо це приховане збережене значення — повертаємо збережене
String webhookUnmask(const String& incoming, const String& stored, String (*mask)(const String&))
{
    if (stored.length() && incoming.indexOf(WH_MASK) >= 0 && incoming == mask(stored)) return stored;
    return incoming;
}

bool webhookSplitUrl(const String& url, bool& https, String& host, uint16_t& port, String& path)
{
    String u = url;
    if (u.startsWith("https://")) { https = true; port = 443; u = u.substring(8); }
    else if (u.startsWith("http://")) { https = false; port = 80; u = u.substring(7); }
    else return false;

    int slash = u.indexOf('/');
    String hostPort = slash >= 0 ? u.substring(0, slash) : u;
    path = slash >= 0 ? u.substring(slash) : String("/");

    int colon = hostPort.indexOf(':');
    if (colon >= 0)
    {
        port = hostPort.substring(colon + 1).toInt();
        hostPort = hostPort.substring(0, colon);
    }
    host = hostPort;
    return host.length() > 0 && port > 0;
}
