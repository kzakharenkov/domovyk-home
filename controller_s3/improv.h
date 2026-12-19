// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef IMPROV_H
#define IMPROV_H

// Improv Wi-Fi через USB (Serial): сторінка «Прошити» (ESP Web Tools) одразу після прошивки питає
// мережу й пароль і передає їх контролеру. Протокол: https://www.improv-wifi.com/serial/
// Wi-Fi зберігається в security_settings.json і в NVS (після повного стирання флешу файлів немає — береться з NVS).

bool improvLoop();                // на початку кожного loop(); true — триває підключення до нової мережі
void wifiCredsFromNvs();          // після loadSecuritySettings(): немає Wi-Fi у файлі — взяти з NVS
bool wifiConfigured();            // чи задано мережу

#endif
