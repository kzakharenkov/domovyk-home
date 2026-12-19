// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "esp_err.h"

// Консоль (USB Serial/JTAG або UART0 — за основною консоллю в sdkconfig): cmd …, status, restart
esp_err_t consoleStart(void);
