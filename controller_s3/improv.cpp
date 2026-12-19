// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include "improv.h"
#include "version.h"
#include "securityApi.h"
#include "sd_manager.h"
#include "opermodes.h"
#include "data.h"
#include "debug_log.h"

extern OperationMode operation_mode;
extern unsigned long wifiStartTime;

// ---- Протокол Improv Serial v1 ----
enum : uint8_t {
  IMP_CURRENT_STATE = 0x01, IMP_ERROR_STATE = 0x02, IMP_RPC = 0x03, IMP_RPC_RESULT = 0x04
};
enum : uint8_t {
  IMP_STATE_AUTHORIZED = 0x02, IMP_STATE_PROVISIONING = 0x03, IMP_STATE_PROVISIONED = 0x04
};
enum : uint8_t {
  IMP_ERR_NONE = 0x00, IMP_ERR_INVALID_RPC = 0x01, IMP_ERR_UNKNOWN_RPC = 0x02,
  IMP_ERR_UNABLE_TO_CONNECT = 0x03, IMP_ERR_UNKNOWN = 0xFF
};
enum : uint8_t {
  IMP_CMD_WIFI = 0x01, IMP_CMD_GET_STATE = 0x02, IMP_CMD_GET_INFO = 0x03, IMP_CMD_GET_NETWORKS = 0x04
};

#define IMP_CONNECT_TIMEOUT 20000   // скільки чекати з'єднання з новою мережею

static uint8_t buf[128];            // SSID ≤ 32 + пароль ≤ 64 + службові байти
static uint8_t len = 0;
static bool provisioning = false;
static unsigned long provStart = 0;
static String newSsid, newPass;

static void sendPacket(uint8_t type, const uint8_t* data, uint8_t n) {
  uint8_t head[9] = { 'I', 'M', 'P', 'R', 'O', 'V', 1, type, n };
  uint8_t sum = 0;
  for (uint8_t b : head) sum += b;
  for (uint8_t i = 0; i < n; i++) sum += data[i];
  Serial.write(head, sizeof(head));
  if (n) Serial.write(data, n);
  Serial.write(sum);
  Serial.write('\n');
}

static void sendState(uint8_t s) { sendPacket(IMP_CURRENT_STATE, &s, 1); }
static void sendError(uint8_t e) { sendPacket(IMP_ERROR_STATE, &e, 1); }

// Результат RPC: [команда, довжина решти, (довжина рядка, рядок)…]
static void sendResult(uint8_t cmd, const char* const* strs, uint8_t count) {
  uint8_t out[160];
  uint8_t n = 2;
  for (uint8_t i = 0; i < count; i++) {
    size_t l = strlen(strs[i]);
    if (l > 60 || n + 1 + l > sizeof(out)) break;
    out[n++] = (uint8_t)l;
    memcpy(out + n, strs[i], l);
    n += l;
  }
  out[0] = cmd;
  out[1] = n - 2;
  sendPacket(IMP_RPC_RESULT, out, n);
}

// IP, а не <ім'я>.local: вільне ім'я (domovyk-2…) вибирається пізніше, при старті mDNS
static void redirectUrl(char* url, size_t size) {
  snprintf(url, size, "http://%s/", WiFi.localIP().toString().c_str());
}

static void saveCreds() {
  Preferences p;
  if (p.begin("domovyk", false)) {
    p.putString("ssid", securityCfg.wifiSSID);
    p.putString("pass", securityCfg.wifiPassword);
    p.end();
  }
  SdLock sdGuard;
  saveSecuritySettings();
}

void wifiCredsFromNvs() {
  if (securityCfg.wifiSSID.length()) return;
  Preferences p;
  if (!p.begin("domovyk", true)) return;
  securityCfg.wifiSSID = p.getString("ssid", "");
  securityCfg.wifiPassword = p.getString("pass", "");
  p.end();
  if (securityCfg.wifiSSID.length()) debugLog(LOG_CORE, "[WiFi] мережа — з NVS (у security_settings.json її немає)");
}

bool wifiConfigured() { return securityCfg.wifiSSID.length() > 0; }

// Остання адреса в мережі (NVS «ip»): одразу після перезапуску Wi-Fi ще підключається, а сторінка
// прошивки питає стан у першу ж секунду — відповідаємо «налаштовано» з відомою адресою, а не
// «не налаштовано» (інакше вона пропонує задати Wi-Fi заново)
static char lastIp[16] = "";
static bool lastIpLoaded = false;

static const char* knownIp() {
  if (!lastIpLoaded) {
    lastIpLoaded = true;
    Preferences p;
    if (p.begin("domovyk", true)) {
      p.getString("ip", lastIp, sizeof(lastIp));
      p.end();
    }
  }
  return lastIp;
}

// Раз на підключення: запам'ятати адресу, якщо змінилась (запис у flash — лише при зміні)
static void noteIp() {
  static bool noted = false;
  if (WiFi.status() != WL_CONNECTED) { noted = false; return; }
  if (noted) return;
  noted = true;
  String ip = WiFi.localIP().toString();
  if (!strcmp(knownIp(), ip.c_str())) return;
  strlcpy(lastIp, ip.c_str(), sizeof(lastIp));
  Preferences p;
  if (p.begin("domovyk", false)) {
    p.putString("ip", lastIp);
    p.end();
  }
}

static void handleRpc(const uint8_t* d, uint8_t n) {
  if (n < 2 || d[1] != n - 2) { sendError(IMP_ERR_INVALID_RPC); return; }
  uint8_t cmd = d[0];
  const uint8_t* p = d + 2;
  uint8_t pl = n - 2;

  switch (cmd) {
    case IMP_CMD_GET_STATE:
      if (WiFi.status() == WL_CONNECTED || (wifiConfigured() && knownIp()[0])) {
        char url[48];
        if (WiFi.status() == WL_CONNECTED) redirectUrl(url, sizeof(url));
        else snprintf(url, sizeof(url), "http://%s/", knownIp());   // ще підключається після старту
        sendState(IMP_STATE_PROVISIONED);
        const char* s[] = { url };
        sendResult(IMP_CMD_GET_STATE, s, 1);
      } else {
        sendState(IMP_STATE_AUTHORIZED);
      }
      break;

    case IMP_CMD_GET_INFO: {
      const char* s[] = { "Domovyk", FW_VERSION, "ESP32", mdnsHostname };
      sendResult(IMP_CMD_GET_INFO, s, 4);
    } break;

    case IMP_CMD_GET_NETWORKS: {
      int found = WiFi.scanNetworks();   // ~2 с, лише на запит сторінки прошивки
      for (int i = 0; i < found && i < 20; i++) {
        String ssid = WiFi.SSID(i);
        if (!ssid.length()) continue;
        char rssi[8];
        snprintf(rssi, sizeof(rssi), "%d", WiFi.RSSI(i));
        const char* s[] = { ssid.c_str(), rssi, WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "NO" : "YES" };
        sendResult(IMP_CMD_GET_NETWORKS, s, 3);
      }
      WiFi.scanDelete();
      sendResult(IMP_CMD_GET_NETWORKS, nullptr, 0);   // кінець списку
    } break;

    case IMP_CMD_WIFI: {
      if (pl < 1 || p[0] + 1 > pl) { sendError(IMP_ERR_INVALID_RPC); return; }
      uint8_t sl = p[0];
      uint8_t pwl = (sl + 1 < pl) ? p[sl + 1] : 0;
      if (sl == 0 || sl > 32 || sl + 2 + pwl > pl || pwl > 64) { sendError(IMP_ERR_INVALID_RPC); return; }
      char tmp[65];   // рядки в пакеті без нуля в кінці
      memcpy(tmp, p + 1, sl); tmp[sl] = 0;
      newSsid = tmp;
      memcpy(tmp, p + sl + 2, pwl); tmp[pwl] = 0;
      newPass = tmp;
      memset(tmp, 0, sizeof(tmp));
      debugLog(LOG_CORE, "[Improv] нова мережа: %s", newSsid.c_str());
      sendError(IMP_ERR_NONE);
      sendState(IMP_STATE_PROVISIONING);
      WiFi.disconnect(true);
      WiFi.mode(WIFI_STA);
      WiFi.begin(newSsid.c_str(), newPass.c_str());
      provisioning = true;
      provStart = millis();
    } break;

    default:
      sendError(IMP_ERR_UNKNOWN_RPC);
  }
}

// Підключення до нової мережі: успіх — зберегти й повідомити адресу; невдача — помилка, стара мережа
static void provisionTick() {
  if (!provisioning) return;
  if (WiFi.status() == WL_CONNECTED) {
    provisioning = false;
    bool wasRunning = operation_mode == NORMAL_MODE;
    securityCfg.wifiSSID = newSsid;
    securityCfg.wifiPassword = newPass;
    newPass = String();
    saveCreds();
    sendState(IMP_STATE_PROVISIONED);
    char url[48];
    redirectUrl(url, sizeof(url));
    const char* s[] = { url };
    sendResult(IMP_CMD_WIFI, s, 1);
    debugLog(LOG_CORE, "[Improv] підключено, мережу збережено");
    if (wasRunning) {
      // Веб-сервер і mDNS уже працюють у старій мережі — чистий старт у новій
      Serial.flush();
      delay(300);
      ESP.restart();
    }
    // Свіжий контролер: далі звичайний шлях — синхронізація часу, веб-сервер
    wifiStartTime = 0;
    operation_mode = SYNC_TIME;
    return;
  }
  if (millis() - provStart > IMP_CONNECT_TIMEOUT) {
    provisioning = false;
    newPass = String();
    debugLog(LOG_CORE, "[Improv] не вдалося підключитися");
    sendError(IMP_ERR_UNABLE_TO_CONNECT);
    sendState(IMP_STATE_AUTHORIZED);
    WiFi.disconnect(true);
    wifiStartTime = 0;
    operation_mode = CONNECT_TO_WIFI;   // назад до збереженої мережі (якщо є)
  }
}

bool improvLoop() {
  while (Serial.available()) {
    uint8_t b = Serial.read();
    // Заголовок «IMPROV» — по байту; інше (сміття, ехо) — відкидаємо
    static const uint8_t magic[6] = { 'I', 'M', 'P', 'R', 'O', 'V' };
    if (len < 6) {
      if (b == magic[len]) buf[len++] = b;
      else len = (b == 'I') ? (buf[0] = b, 1) : 0;
      continue;
    }
    buf[len++] = b;
    if (len >= 9) {
      uint8_t n = buf[8];
      if (9 + n + 1 > sizeof(buf)) { len = 0; continue; }
      if (len == 9 + n + 1) {
        uint8_t sum = 0;
        for (uint8_t i = 0; i < 9 + n; i++) sum += buf[i];
        uint8_t type = buf[7];
        len = 0;
        if (buf[6] != 1) continue;
        if (sum != buf[9 + n]) { sendError(IMP_ERR_INVALID_RPC); continue; }
        if (type == IMP_RPC) handleRpc(buf + 9, n);
      }
    }
  }
  provisionTick();
  noteIp();
  return provisioning;
}
