// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef PROVISION
#define PROVISION
#include <ArduinoJson.h>
#include "sd_manager.h"

#define PROVISION_WINDOW 180000

struct CandidateEvent {
    char interface[8];   // "ESP" | "DS" | "RS485"|BLE
    char addr[32];       // MAC або HEX або число
    uint8_t devicetype;

    // ESP only
    uint8_t mac[6];
    uint8_t lmk[16];
    uint8_t nodeId;
    int8_t rssi;
    uint8_t version;
};

template<typename T, int SIZE>
class SimpleQueue {
private:
    T buffer[SIZE];
    int head = 0;
    int tail = 0;
    int count = 0;

public:

	bool equals(const T& a, const T& b) {
        return strcmp(a.interface, b.interface) == 0 &&
               strcmp(a.addr, b.addr) == 0;
    }

    bool exists(const T& item) {
        for (int i = 0; i < count; i++) {
            int idx = (head + i) % SIZE;
            if (equals(buffer[idx], item)) {
                return true;
            }
        }
        return false;
    }


    bool push(const T& item) {
		   // 🔒 не додаємо дублікати
        if (exists(item)) return false;
        if (count >= SIZE) return false;

        buffer[tail] = item;
        tail = (tail + 1) % SIZE;
        count++;
        return true;
    }

    bool pop(T& item) {
        if (count == 0) return false;

        item = buffer[head];
        head = (head + 1) % SIZE;
        count--;
        return true;
    }

    bool isEmpty() const {
        return count == 0;
    }

    int size() const {
        return count;
    }

    void clear() {
        head = tail = count = 0;
    }
};

bool isProvisioned(const char* id);
void serializeCandidate(File& out, JsonObject obj, bool &first);
bool candidateExists(const char* id);

void buildId(const CandidateEvent& e, char* out);
void enqueueDsCandidate(const char* addr);
void enqueueEspCandidate(const uint8_t *mac, const uint8_t *lmk,
                         uint8_t nodeId, uint8_t device_type,
                         uint8_t version, int8_t rssi);
void enqueueKwsCandidate(uint8_t addr);
void enqueueRestCandidate(const char* addr);
void enqueueBleCandidate(const uint8_t *mac, const char* name, uint8_t device_type, int rssi);
void processCandidateQueue();
bool isProvisioningActive();
extern uint8_t  lastRekeyNode;   // ротація ключа відомого вузла: хто й коли (millis)
extern uint32_t lastRekeyMs;
void requestEspConfirm(uint8_t nodeId, const uint8_t* mac, const uint8_t* lmk);   // після provision/add (з AsyncTCP)
void updateProvisioning();
void startProvisioning(uint32_t durationMs);
void stopProvisioning();
void tryUpdateLmk(const CandidateEvent& e);
void buildParamsFromType(JsonObject dev, int devicetype, uint32_t deviceKey);
void buildDeviceFromType(JsonDocument& devDoc, JsonDocument& typeDoc);
bool isDeviceTypeProvisioned(int typeId);
void ensureSystemDevices();
#endif
