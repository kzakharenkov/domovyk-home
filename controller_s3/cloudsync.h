// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef CLOUDSYNC
#define CLOUDSYNC

#define CLOUD_SYNC_INTERVAL 60000UL
#define CLOUD_LOWMEM_RETRY_MS 10000UL   // пропуск через пам'ять — повтор через 10 с

extern bool wifiClientBusy;

void processCloudSync();
bool cloudWaitingReply();   // знімок відправлено, Apps Script ще думає — цикл іде далі (2.1.10)
void cloudAbort();          // обрив Wi-Fi посеред обміну
void writeCloudPayload(Print& out);
void sendPostToGoogle();
bool getControllerName(char* name, size_t size);
void processGoogleCommands();
bool saveSettingsFromJson(JsonVariant payload);
void sendGoogleCommandAck();
void processForecastFetch();   // Open-Meteo по HTTP за командою fetch_forecast
bool executeGoogleRequest(
    const char* initialHost,
    const char* initialPath,
    size_t contentLength,
    void (*payloadWriter)(Print&, void*), void* context);
bool saveChunkedResponseToFile(Client& client, const char* filename);
void writeCloudPayloadCLB(Print& out, void* context);
void writeAckPayload(Print& out, void*);
size_t getAckPayloadLength();
#endif
