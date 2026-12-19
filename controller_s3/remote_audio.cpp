// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "remote_audio.h"
#include <AsyncTCP.h>
#include <ArduinoJson.h>
#include "sd_manager.h"
#include "audio_notify.h"
#include "data.h"        // mdnsHostname
#include "debug_log.h"

enum : uint8_t { RA_FREE = 0, RA_WAIT, RA_FLIGHT, RA_DONE_OK, RA_DONE_FAIL };

struct RemoteAudioJob
{
  char host[33];
  char file[48];
  uint8_t tries;
  uint32_t nextAt;
  volatile uint8_t state;   // RA_FLIGHT → RA_DONE_* ставить задача AsyncTCP, решту — loop()
  volatile bool ok;         // відповідь «200» прийшла
};

static RemoteAudioJob jobs[REMOTE_AUDIO_SLOTS];

// Ім'я файлу з шляху ("/audio/X.wav" → "X.wav"); лише безпечні символи — воно йде в URL як є
static bool cleanName(const char* path, char* out, size_t n)
{
  const char* name = strrchr(path, '/');
  name = name ? name + 1 : path;
  size_t len = strlen(name);
  if (len < 5 || len >= n || strcmp(name + len - 4, ".wav")) return false;
  for (const char* p = name; *p; p++)
    if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.') return false;
  strlcpy(out, name, n);
  return true;
}

void remoteAudioSend(const char* host, const char* path)
{
  if (!host || !*host || !path || !*path) return;

  char name[48];
  if (!cleanName(path, name, sizeof(name)))
  {
    debugLog(LOG_AUDIO, "Звук на %s: ім'я файлу не підходить (%s)", host, path);
    return;
  }

  // Свій контролер у списку — грати тут (вибрали себе ж серед «інших»)
  if (!strcasecmp(host, mdnsHostname))
  {
    audioEnqueue(name);
    return;
  }

  for (auto& j : jobs)
  {
    if (j.state != RA_FREE) continue;
    strlcpy(j.host, host, sizeof(j.host));
    strlcpy(j.file, name, sizeof(j.file));
    j.tries = 0;
    j.nextAt = millis();
    j.ok = false;
    j.state = RA_WAIT;
    return;
  }
  debugLog(LOG_AUDIO, "Звук на %s: черга повна, %s не надіслано", host, name);
}

// IP контролера за іменем mDNS — з /controllers.json (контролер сам оновлює там IP, див. mdnsTick)
static bool resolveHost(const char* host, IPAddress& ip)
{
  bool found = false;
  parseJsonArrayFromFile("/controllers.json", "controllers", [&](const String& objJson) {
    if (found) return;
    StaticJsonDocument<256> doc;
    if (deserializeJson(doc, objJson)) return;
    if (strcasecmp(doc["host"] | "", host)) return;
    found = ip.fromString(doc["ip"] | "");
  });
  return found;
}

static void startJob(RemoteAudioJob& j)
{
  j.tries++;
  j.ok = false;

  IPAddress ip;
  if (!resolveHost(j.host, ip))
  {
    j.state = RA_DONE_FAIL;
    return;
  }

  AsyncClient* c = new AsyncClient();   // new без винятків (nothrow_new.cpp)
  if (!c)
  {
    j.state = RA_DONE_FAIL;
    return;
  }

  RemoteAudioJob* jp = &j;
  j.state = RA_FLIGHT;   // до connect(): колбеки вже можуть прийти з іншої задачі

  c->onConnect([jp](void*, AsyncClient* cl) {
    char req[160];
    int n = snprintf(req, sizeof(req),
                     "POST /api/audio/play?file=%s HTTP/1.1\r\nHost: %s.local\r\n"
                     "Content-Length: 0\r\nConnection: close\r\n\r\n",
                     jp->file, jp->host);
    cl->write(req, n);
  });
  c->onData([jp](void*, AsyncClient* cl, void* data, size_t len) {
    // "HTTP/1.1 200 OK" — код з 9-го символу
    if (len >= 12 && !memcmp((const char*)data + 9, "200", 3)) jp->ok = true;
    cl->close();
  });
  c->onTimeout([](void*, AsyncClient* cl, uint32_t) { cl->close(); });
  // onDisconnect — і після закриття, і після помилки з'єднання (AsyncTCP: _close/_error → discard)
  c->onDisconnect([jp](void*, AsyncClient* cl) {
    jp->state = jp->ok ? RA_DONE_OK : RA_DONE_FAIL;
    delete cl;
  });
  c->setRxTimeout(8);

  if (!c->connect(ip, 80))
  {
    // з'єднання не почалось — onDisconnect не прийде (якщо прийшов — стан уже виставлено)
    if (j.state == RA_FLIGHT)
    {
      j.state = RA_DONE_FAIL;
      delete c;
    }
  }
}

void remoteAudioLoop()
{
  uint32_t now = millis();

  for (auto& j : jobs)
  {
    switch (j.state)
    {
      case RA_WAIT:
        if ((int32_t)(now - j.nextAt) >= 0) startJob(j);
        break;

      case RA_DONE_OK:
        debugLog(LOG_AUDIO, "Звук %s програно на %s", j.file, j.host);
        j.state = RA_FREE;
        break;

      case RA_DONE_FAIL:
        if (j.tries < REMOTE_AUDIO_TRIES)
        {
          j.nextAt = now + REMOTE_AUDIO_RETRY_MS;
          j.state = RA_WAIT;
        }
        else
        {
          debugLog(LOG_AUDIO, "Звук %s на %s не надіслано: контролер недоступний (%u спроби)",
                   j.file, j.host, (unsigned)j.tries);
          j.state = RA_FREE;
        }
        break;

      default:
        break;
    }
  }
}
