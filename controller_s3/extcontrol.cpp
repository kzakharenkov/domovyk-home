// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "extcontrol.h"
#include <Arduino.h>
#include <HTTPClient.h>
#include "measurement.h"
#include "securityApi.h"

// Адреса й токен зовнішнього пристрою керування реле (sensorhub) — у security_settings.json
// ("sensorhub": {"host": "http://<ip>/api", "token": "..."}), не в коді: репозиторій публічний

ControlCommand pendingCommand;
bool commandPending = false;


bool QRemoteCommand(const char* device, const char* action)
{
  if (!device || !action) return false;

  pendingCommand.device = device;
  pendingCommand.action = action;
  commandPending = true;
  return true;
}




bool sendRemoteCommand(const char* device, const char* action) {

  if (!device || !action) return false;
  if (securityCfg.sensorhubHost.isEmpty()) return false;   // зовнішній пристрій не налаштовано

  HTTPClient http;

  String url = securityCfg.sensorhubHost +
               "?" + device + "=" + action +
               "&token=" + securityCfg.sensorhubToken;

  //Serial.println("➡️ API request: " + url);

  http.begin(url);
  http.setTimeout(3000);   // 🔑 не зависаємо

  int httpCode = http.GET();

  if (httpCode > 0) {
    //Serial.printf("⬅️ API response: %d\n", httpCode);
  } else {
    //Serial.printf("❌ HTTP error: %s\n", http.errorToString(httpCode).c_str());
  }

  http.end();

  return (httpCode == HTTP_CODE_OK);
}

/*
void processRemoteCommands() {
  if (!commandPending) return;

  bool ok = sendRemoteCommand(
    pendingCommand.device.c_str(),
    pendingCommand.action.c_str()
  );

  ControlState* ctrl = findControl(pendingCommand.device.c_str());
  if (!ctrl) {
    commandPending = false;
    return;
  }

  if (ok) {
    Serial.println("✅ Command executed: " +
                   pendingCommand.device + " " +
                   pendingCommand.action);

    if (pendingCommand.action == "on") {
      ctrl->value = true;
    } else if (pendingCommand.action == "off") {
      ctrl->value = false;
    }
    // якщо будуть інші дії — просто ігноруємо
  } else {
    Serial.println("❌ Command failed");
    // тут КРАЩЕ не міняти ctrl->value,
    // бо реальний стан невідомий
  }

  commandPending = false;
}
*/
/*
void processRemoteCommands() {
  if (!commandPending) return;

  bool ok = sendRemoteCommand(
    pendingCommand.device.c_str(),
    pendingCommand.action.c_str()
  );

  ControlState* ctrl = findControl(pendingCommand.device.c_str());
  if (!ctrl) {
    commandPending = false;
    return;
  }

  if (ok) {
    Serial.println("✅ Command executed: " +
                   pendingCommand.device + " " +
                   pendingCommand.action);

    if (pendingCommand.action.equals("on")) {
      ctrl->value = true;
    } else if (pendingCommand.action.equals("off")) {
      ctrl->value = false;
    }
  } else {
    Serial.println("❌ Command failed");
    // стан НЕ змінюємо
  }

  commandPending = false;
}
*/
