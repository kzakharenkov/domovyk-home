// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "esp_err.h"

// Веб-сторінка налаштувань (порт 80): вхід за PIN, Wi-Fi, API-ключ, зміна PIN.
// Доступна в домашній мережі (http://voicenode.local) і з точки доступу (http://192.168.4.1).
esp_err_t webStart(void);
