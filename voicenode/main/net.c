// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "net.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/timers.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mbedtls/sha256.h"
#include "mdns.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "net";

#define NVS_NS          "net"
#define NET_AP_DELAY_S  30      // скільки чекати домашню мережу, перш ніж підняти точку доступу
#define PIN_MAX_FAILS   5
#define PIN_LOCK_S      60

static SemaphoreHandle_t gLock;
static char gSsid[NET_SSID_MAX];
static char gPass[NET_PASS_MAX];
static char gKey[NET_KEY_MAX];
static char gGKey[NET_KEY_MAX];   // Google AI Studio — озвучення відповідей
static uint8_t gPinHash[32], gPinSalt[16];
static bool gPinSet;

static esp_netif_t *gStaIf, *gApIf;
static volatile bool gConnected, gApOn;
static char gApSsid[NET_SSID_MAX];
static TimerHandle_t gApTimer, gRetryTimer;

#define NET_RETRY_S     5       // повтор підключення до мережі
#define NET_RETRY_AP_S  30      // те саме, поки працює точка доступу (спроба збиває її канал)

static int gFails;
static int64_t gLockUntil;

// ---------------------------------------------------------------- NVS

static void nvsGetStr(nvs_handle_t h, const char *key, char *out, size_t size) {
    size_t len = size;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) out[0] = 0;
}

static void loadSecrets(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;

    nvsGetStr(h, "ssid", gSsid, sizeof(gSsid));
    nvsGetStr(h, "pass", gPass, sizeof(gPass));
    nvsGetStr(h, "key", gKey, sizeof(gKey));
    nvsGetStr(h, "gkey", gGKey, sizeof(gGKey));

    size_t len = sizeof(gPinHash);
    size_t lenSalt = sizeof(gPinSalt);
    gPinSet = nvs_get_blob(h, "pinh", gPinHash, &len) == ESP_OK && len == sizeof(gPinHash) &&
              nvs_get_blob(h, "pins", gPinSalt, &lenSalt) == ESP_OK && lenSalt == sizeof(gPinSalt);
    nvs_close(h);
}

static esp_err_t nvsSetStr(const char *key, const char *val) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, key, val);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

// ---------------------------------------------------------------- PIN

static void pinHash(const char *pin, const uint8_t salt[16], uint8_t out[32]) {
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, salt, 16);
    mbedtls_sha256_update(&c, (const uint8_t *)pin, strlen(pin));
    mbedtls_sha256_finish(&c, out);
    mbedtls_sha256_free(&c);
}

static bool pinValid(const char *pin) {
    size_t len = pin ? strlen(pin) : 0;
    if (len < 4 || len > 12) return false;
    for (size_t i = 0; i < len; i++)
        if (pin[i] < '0' || pin[i] > '9') return false;
    return true;
}

esp_err_t netSetPin(const char *pin) {
    if (!pinValid(pin)) return ESP_ERR_INVALID_ARG;

    uint8_t salt[16], hash[32];
    esp_fill_random(salt, sizeof(salt));
    pinHash(pin, salt, hash);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, "pins", salt, sizeof(salt));
    if (err == ESP_OK) err = nvs_set_blob(h, "pinh", hash, sizeof(hash));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);

    if (err == ESP_OK) {
        xSemaphoreTake(gLock, portMAX_DELAY);
        memcpy(gPinSalt, salt, sizeof(salt));
        memcpy(gPinHash, hash, sizeof(hash));
        gPinSet = true;
        gFails = 0;
        xSemaphoreGive(gLock);
    }
    return err;
}

void netResetPin(void) {
    char pin[NET_PIN_LEN + 1];
    for (int i = 0; i < NET_PIN_LEN; i++) pin[i] = '0' + esp_random() % 10;
    pin[NET_PIN_LEN] = 0;

    if (netSetPin(pin) == ESP_OK)
        printf("PIN веб-сторінки: %s (змінити — на сторінці; новий — «pin reset» у консолі)\n", pin);
    else
        printf("PIN не збережено\n");
}

PinResult netCheckPin(const char *pin, int *lockSec) {
    int64_t now = esp_timer_get_time();
    PinResult res;

    xSemaphoreTake(gLock, portMAX_DELAY);
    if (now < gLockUntil) {
        if (lockSec) *lockSec = (int)((gLockUntil - now) / 1000000) + 1;
        res = PIN_LOCKED;
    } else {
        uint8_t hash[32];
        pinHash(pin ? pin : "", gPinSalt, hash);

        // порівняння без раннього виходу
        uint8_t diff = gPinSet ? 0 : 1;
        for (int i = 0; i < 32; i++) diff |= hash[i] ^ gPinHash[i];

        if (diff == 0) {
            gFails = 0;
            res = PIN_OK;
        } else {
            if (++gFails >= PIN_MAX_FAILS) {
                gFails = 0;
                gLockUntil = now + (int64_t)PIN_LOCK_S * 1000000;
                ESP_LOGW(TAG, "%d невдалих спроб PIN — вхід заблоковано на %d с", PIN_MAX_FAILS, PIN_LOCK_S);
            }
            res = PIN_WRONG;
        }
    }
    xSemaphoreGive(gLock);
    return res;
}

// ---------------------------------------------------------------- Wi-Fi

static void apSet(bool on) {
    if (on == gApOn) return;

    esp_wifi_set_mode(on ? WIFI_MODE_APSTA : WIFI_MODE_STA);
    gApOn = on;
    if (on) printf("NET точка доступу «%s» — http://192.168.4.1\n", gApSsid);
    else printf("NET точку доступу вимкнено\n");
}

static void apTimerCb(TimerHandle_t t) {
    if (!gConnected) apSet(true);
}

static void retryTimerCb(TimerHandle_t t) {
    if (!gConnected && gSsid[0]) esp_wifi_connect();
}

static void staConnect(void) {
    wifi_config_t wc = { 0 };

    xSemaphoreTake(gLock, portMAX_DELAY);
    strlcpy((char *)wc.sta.ssid, gSsid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, gPass, sizeof(wc.sta.password));
    bool have = gSsid[0] != 0;
    xSemaphoreGive(gLock);

    esp_wifi_disconnect();
    if (!have) {
        apSet(true);
        return;
    }

    wc.sta.threshold.authmode = gPass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_wifi_connect();
    xTimerReset(gApTimer, 0);
}

static void onWifiEvent(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (gConnected) printf("NET від'єднано від «%s»\n", gSsid);
        gConnected = false;
        if (gSsid[0]) {
            // повторна спроба — таймером (не блокуємо цикл подій); точку доступу підніме
            // gApTimer, якщо мережа так і не з'явиться
            xTimerChangePeriod(gRetryTimer, pdMS_TO_TICKS((gApOn ? NET_RETRY_AP_S : NET_RETRY_S) * 1000), 0);
            if (!xTimerIsTimerActive(gApTimer) && !gApOn) xTimerReset(gApTimer, 0);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        gConnected = true;
        xTimerStop(gApTimer, 0);
        printf("NET %s: IP " IPSTR " — http://" NET_HOSTNAME ".local\n", gSsid, IP2STR(&e->ip_info.ip));
        apSet(false);
    }
}

esp_err_t netSaveWifi(const char *ssid, const char *pass) {
    esp_err_t err = ESP_OK;

    if (ssid && ssid[0]) {
        if (strlen(ssid) >= NET_SSID_MAX) return ESP_ERR_INVALID_ARG;
        if ((err = nvsSetStr("ssid", ssid)) != ESP_OK) return err;
        xSemaphoreTake(gLock, portMAX_DELAY);
        strlcpy(gSsid, ssid, sizeof(gSsid));
        xSemaphoreGive(gLock);
    }
    if (pass && pass[0]) {
        if (strlen(pass) >= NET_PASS_MAX) return ESP_ERR_INVALID_ARG;
        if ((err = nvsSetStr("pass", pass)) != ESP_OK) return err;
        xSemaphoreTake(gLock, portMAX_DELAY);
        strlcpy(gPass, pass, sizeof(gPass));
        xSemaphoreGive(gLock);
    }

    if ((ssid && ssid[0]) || (pass && pass[0])) staConnect();
    return ESP_OK;
}

esp_err_t netSaveApiKey(const char *key) {
    if (!key || !key[0]) return ESP_OK;
    if (strlen(key) >= NET_KEY_MAX) return ESP_ERR_INVALID_ARG;

    esp_err_t err = nvsSetStr("key", key);
    if (err == ESP_OK) {
        xSemaphoreTake(gLock, portMAX_DELAY);
        strlcpy(gKey, key, sizeof(gKey));
        xSemaphoreGive(gLock);
    }
    return err;
}

void netGetSsid(char *out, size_t size) {
    xSemaphoreTake(gLock, portMAX_DELAY);
    strlcpy(out, gSsid, size);
    xSemaphoreGive(gLock);
}

bool netHasPassword(void) {
    return gPass[0] != 0;
}

bool netGetApiKey(char *out, size_t size) {
    xSemaphoreTake(gLock, portMAX_DELAY);
    strlcpy(out, gKey, size);
    bool have = gKey[0] != 0;
    xSemaphoreGive(gLock);
    return have;
}

esp_err_t netSaveGoogleKey(const char *key) {
    if (!key || !key[0]) return ESP_OK;
    if (strlen(key) >= NET_KEY_MAX) return ESP_ERR_INVALID_ARG;

    esp_err_t err = nvsSetStr("gkey", key);
    if (err == ESP_OK) {
        xSemaphoreTake(gLock, portMAX_DELAY);
        strlcpy(gGKey, key, sizeof(gGKey));
        xSemaphoreGive(gLock);
    }
    return err;
}

bool netGetGoogleKey(char *out, size_t size) {
    xSemaphoreTake(gLock, portMAX_DELAY);
    strlcpy(out, gGKey, size);
    bool have = gGKey[0] != 0;
    xSemaphoreGive(gLock);
    return have;
}

void netGetStatus(NetStatus *st) {
    memset(st, 0, sizeof(*st));
    st->staConnected = gConnected;
    st->apActive = gApOn;
    strlcpy(st->apSsid, gApSsid, sizeof(st->apSsid));

    if (gConnected) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(gStaIf, &ip) == ESP_OK)
            snprintf(st->ip, sizeof(st->ip), IPSTR, IP2STR(&ip.ip));
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) st->rssi = ap.rssi;
    }
}

esp_err_t netInit(void) {
    gLock = xSemaphoreCreateMutex();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) return err;

    loadSecrets();
    if (!gPinSet) netResetPin();   // перший старт — випадковий PIN у консоль

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    gStaIf = esp_netif_create_default_wifi_sta();
    gApIf = esp_netif_create_default_wifi_ap();
    esp_netif_set_hostname(gStaIf, NET_HOSTNAME);

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);   // налаштування Wi-Fi — наші, у просторі «net»

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(gApSsid, sizeof(gApSsid), "voicenode-%02X%02X", mac[4], mac[5]);

    wifi_config_t ap = { 0 };
    strlcpy((char *)ap.ap.ssid, gApSsid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(gApSsid);
    ap.ap.max_connection = 2;
    ap.ap.authmode = WIFI_AUTH_OPEN;   // сторінка все одно під PIN; точка — лише поки немає мережі

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, onWifiEvent, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, onWifiEvent, NULL);

    gApTimer = xTimerCreate("apdelay", pdMS_TO_TICKS(NET_AP_DELAY_S * 1000), pdFALSE, NULL, apTimerCb);
    gRetryTimer = xTimerCreate("staretry", pdMS_TO_TICKS(NET_RETRY_S * 1000), pdFALSE, NULL, retryTimerCb);

    // Конфігурацію точки доступу можна задати лише в режимі з AP — потім одразу лише клієнт;
    // точку піднімемо, якщо мережа не з'явиться
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    gApOn = false;

    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(NET_HOSTNAME);
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    }

    staConnect();
    return ESP_OK;
}
