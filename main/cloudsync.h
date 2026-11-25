// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#ifndef CLOUDSYNC
#define CLOUDSYNC

#define CLOUD_SYNC_INTERVAL 60000UL

extern bool wifiClientBusy;

void processCloudSync();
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
