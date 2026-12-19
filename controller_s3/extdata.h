// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef EXTDATA
#define EXTDATA
#include <Arduino.h>
#include <ArduinoJson.h>
#include "measurement.h"

// Дані зовнішніх REST-пристроїв: пристрій шле будь-який JSON на POST /api/data[?addr=N],
// контролер бере з нього лише параметри, обрані користувачем на сторінці rest.html.
// Обрані параметри — /rest_map.json, останній зразок пакета — /rest_sample_<addr>.json.

#define REST_BODY_MAX      3072    // найбільший пакет, який приймаємо (статичний буфер)
#define REST_MAX_DEVICES   4
#define REST_MAX_PARAMS    24      // обраних параметрів на всі REST-пристрої разом
#define REST_NAME_LEN      24
#define REST_PATH_LEN      40
#define REST_LABEL_LEN     48      // байти UTF-8: ~23 кириличні літери
#define REST_TOKEN_LEN     33
#define REST_ADDR_LEN      9
#define REST_GENERIC_TYPE  105     // тип у device_types.json для доданих через провізію
#define REST_MAP_FILE      "/rest_map.json"

void setupRestApi();             // /api/data та /api/rest/*
void processRestData();          // з loop(): розбір прийнятого пакета
void restConfigInvalidate();     // devices.json змінено — перечитати REST-пристрої

// Підпис і тип обраного параметра (для /api/values/list); false — ключ не REST
bool restParamInfo(uint32_t key, char* label, size_t labelLen, uint8_t& type);
#endif
