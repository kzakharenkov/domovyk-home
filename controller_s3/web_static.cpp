// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Файли з флешу у відповідь на HTTP — по одному за раз.
//
// Браузер тягне сторінку, стилі, скрипти й іконку паралельно (до 6 з'єднань). serveStatic відкривав
// файл для кожного одразу: файлова система змонтована з обмеженим max_files (на SD-карті ESP32 — 5, кожен
// файл резервує ~4 КБ назавжди),
// тож частина відкриттів падала (404 / обірване з'єднання), а кожна відповідь тримала свій буфер —
// кілька відкриттів «Пристроїв» поспіль виснажували heap до мертвої мережі (05.12, 1.1.98).
//
// Тепер відповідь чекає своєї черги, не відкриваючи файла: заголовки ще не надіслано, з'єднання
// просто висить. Бібліотека двічі на секунду смикає _ack (onPoll) — там і перевіряємо, чи наша
// черга. Не дочекались за 30 с — 503.
//
// Відправку робимо самі, а не AsyncAbstractResponse: та на кожну порцію виділяла суцільний буфер під
// усе вікно TCP (~6 КБ), і при фрагментованому heap файл стояв, «віддано 0 з N» (05.12, після
// перевантаження). Тут — порції по одному сегменту зі спільного статичного буфера: читає його лише
// власник черги, тож відправка heap не просить і від фрагментації не залежить.
// Усе тут виконується в задачі AsyncTCP (обробники, _ack, деструктори) — замки не потрібні.
#include <Arduino.h>
#include <LittleFS.h>
#include <sys/stat.h>
#include <vector>
#include <algorithm>
#include "web_static.h"
#include "sd_manager.h"       // SD_DIR_WEB
#include "web_server.h"
#include "server_applications.h"   // jsonUInt
#include "debug_log.h"

#define STATIC_WAIT_MS    30000UL   // довше в черзі не тримаємо — 503
#define STATIC_CHUNK      1436      // порція — один сегмент TCP (MSS)
#define STATIC_STALL_MS   10000UL   // власник черги без прогресу (ні запису, ні ACK) — закриваємо з'єднання
#define STATIC_MAX_WAIT   12        // більше в черзі не тримаємо — одразу 503 (дві вкладки по 6 з'єднань)
#define GUARD_MIN_FREE    4096      // нижче — будь-який запит одразу 503 (див. LowMemGuard).
                                    // Лише вільний heap: суцільний блок падає до ~5 КБ на кожному TLS хмари; 10 КБ на основному
                                    // відбивало звичайні запити — вільне саме падає до 3–5 КБ (BLE, TLS)
#define SD_MOUNT          FS_MOUNT  // точка монтування LittleFS у VFS

class QueuedFileResponse;

static std::vector<QueuedFileResponse*> waitQ;   // хто чекає, у порядку надходження
static QueuedFileResponse* slotOwner = nullptr;  // хто зараз читає свій файл
static uint8_t sendBuf[STATIC_CHUNK];            // спільний: у нього читає лише slotOwner
static uint32_t statServed = 0, statBusy = 0, statGuard = 0, statStall = 0, statOta = 0;
extern bool otaAuthorized;   // web_server.cpp: дозволено OTA — решту запитів не обслуговуємо

static void waitQRemove(QueuedFileResponse* r)
{
  auto it = std::find(waitQ.begin(), waitQ.end(), r);
  if (it != waitQ.end()) waitQ.erase(it);
}

class QueuedFileResponse : public AsyncWebServerResponse {
  String _path;          // шлях у файловій системі
  String _etag;          // "" — без заголовків кешу
  String _head;          // заголовок відповіді, поки не відправлено
  size_t _headPos = 0;
  File _file;
  uint32_t _t0;
  uint32_t _progressTs = 0;
  bool _waiting = true;  // ще в черзі: заголовків не надсилали
  bool _openFailLogged = false;

  void releaseSlot()
  {
    if (_file) _file.close();
    if (slotOwner == this) slotOwner = nullptr;
  }

  void begin(AsyncWebServerRequest* request)
  {
    addHeader("Connection", "close");
    _head = _assembleHead(request->version());
    _state = RESPONSE_HEADERS;
    _progressTs = millis();
    pump(request);
  }

  // Наша черга — відкриваємо файл і починаємо. Інакше чекаємо наступного опитування; 30 с — 503
  void tryStart(AsyncWebServerRequest* request)
  {
    if (!waitQ.empty() && waitQ.front() == this && slotOwner == nullptr) {
      _file = LittleFS.open(_path, FILE_READ);
      if (!_file && !_openFailLogged) {   // не відкрився (зайняті дескриптори) — спробуємо ще
        _openFailLogged = true;
        debugLog(LOG_CORE, "[WEB] черга: не відкрився %s — повторюю", _path.c_str());
      }
      if (_file) {
        waitQRemove(this);
        slotOwner = this;
        _waiting = false;
        _contentLength = _file.size();    // між stat і open файл могли замінити
        if (_etag.length()) {
          addHeader("ETag", _etag);
          addHeader("Cache-Control", "no-cache");
        }
        statServed++;
        begin(request);
        return;
      }
    }
    if (millis() - _t0 >= STATIC_WAIT_MS) {
      waitQRemove(this);
      _waiting = false;
      _code = 503;
      _contentType = "text/plain";
      _contentLength = 0;
      addHeader("Cache-Control", "no-store");
      statBusy++;
      begin(request);
    }
  }

  // Заголовок, далі файл — у вікно TCP порціями зі спільного буфера
  size_t pump(AsyncWebServerRequest* request)
  {
    AsyncClient* c = request->client();
    size_t total = 0;

    while (_state == RESPONSE_HEADERS || _state == RESPONSE_CONTENT) {
      if (_state == RESPONSE_CONTENT && _sentLength >= _contentLength) {
        _state = RESPONSE_WAIT_ACK;
        releaseSlot();   // усе в сокеті — черга далі, не чекаючи ACK і закриття
        break;
      }
      size_t space = c->space();
      if (!space) break;

      if (_state == RESPONSE_HEADERS) {
        size_t n = std::min(space, _head.length() - _headPos);
        size_t a = c->add(_head.c_str() + _headPos, n);
        if (!a) break;
        _headPos += a;
        total += a;
        if (_headPos >= _head.length()) {
          _head = String();
          _state = RESPONSE_CONTENT;
        }
        continue;
      }

      size_t want = std::min(std::min(space, (size_t)STATIC_CHUNK), _contentLength - _sentLength);
      size_t got = _file.read(sendBuf, want);
      if (!got) {                         // файл коротший, ніж обіцяли, або файл не прочитався — обриваємо
        _state = RESPONSE_FAILED;
        releaseSlot();
        c->close();
        break;
      }
      size_t a = c->add((const char*)sendBuf, got);
      if (a < got) _file.seek(_file.position() - (got - a));   // не влізло — дочитаємо наступного разу
      _sentLength += a;
      total += a;
      if (a < got) break;
    }

    if (total) {
      c->send();
      _writtenLength += total;
      _progressTs = millis();
    }
    return total;
  }

public:
  QueuedFileResponse(const String& path, const String& contentType, const String& etag)
  : _path(path), _etag(etag), _t0(millis())
  {
    _code = 200;
    _contentType = contentType;
    _contentLength = 0;
    waitQ.push_back(this);
  }

  ~QueuedFileResponse()
  {
    waitQRemove(this);   // браузер пішов, не дочекавшись
    releaseSlot();
  }

  bool _sourceValid() const override { return true; }

  void _respond(AsyncWebServerRequest* request) override { tryStart(request); }

  size_t _ack(AsyncWebServerRequest* request, size_t len, uint32_t time) override
  {
    (void)time;
    if (_waiting) {
      tryStart(request);
      return 0;
    }
    _ackedLength += len;
    if (len) _progressTs = millis();

    if (_state == RESPONSE_HEADERS || _state == RESPONSE_CONTENT) {
      size_t n = pump(request);
      if (!n && slotOwner == this && millis() - _progressTs >= STATIC_STALL_MS) {
        statStall++;
        debugLog(LOG_CORE, "[WEB] черга: %s без прогресу %lu с, віддано %u з %u — закриваю",
                 _path.c_str(), STATIC_STALL_MS / 1000, (unsigned)_sentLength, (unsigned)_contentLength);
        _state = RESPONSE_FAILED;
        releaseSlot();
        request->client()->close();
      }
      return n;
    }
    if (_state == RESPONSE_WAIT_ACK && _ackedLength >= _writtenLength) _state = RESPONSE_END;
    return 0;
  }
};

static const char* contentTypeFor(const String& path)
{
  if (path.endsWith(".html") || path.endsWith(".htm")) return "text/html";
  if (path.endsWith(".css"))  return "text/css";
  if (path.endsWith(".js"))   return "application/javascript";
  if (path.endsWith(".json")) return "application/json";
  if (path.endsWith(".png"))  return "image/png";
  if (path.endsWith(".svg"))  return "image/svg+xml";
  if (path.endsWith(".woff2")) return "font/woff2";   // іконки Font Awesome з контролера (fa.css)
  if (path.endsWith(".ico"))  return "image/x-icon";
  if (path.endsWith(".jpg"))  return "image/jpeg";
  if (path.endsWith(".webmanifest")) return "application/manifest+json";
  if (path.endsWith(".wav"))  return "audio/wav";
  if (path.endsWith(".txt"))  return "text/plain";
  return "application/octet-stream";
}

// stat не відкриває файла (дескриптор не потрібен) — для розміру, мітки й «чи є»
static bool sdStat(const String& sdPath, struct stat& st)
{
  String full = String(SD_MOUNT) + sdPath;
  return stat(full.c_str(), &st) == 0 && !S_ISDIR(st.st_mode);
}

bool sendSdFile(AsyncWebServerRequest* request, const String& sdPath, const char* contentType,
                bool cacheable)
{
  struct stat st;
  if (!sdStat(sdPath, st)) return false;

  String etag;
  if (cacheable) {
    char buf[32];
    snprintf(buf, sizeof(buf), "\"%lx-%lx\"", (unsigned long)st.st_size, (unsigned long)st.st_mtime);
    etag = buf;
    // незмінений файл — 304 одразу, без черги й без відкриття
    if (request->hasHeader("If-None-Match") && request->header("If-None-Match") == etag) {
      AsyncWebServerResponse* r = request->beginResponse(304);
      r->addHeader("ETag", etag);
      r->addHeader("Cache-Control", "no-cache");
      request->send(r);
      return true;
    }
  }

  if (waitQ.capacity() < STATIC_MAX_WAIT) waitQ.reserve(STATIC_MAX_WAIT);   // без перевиділень під навалою
  if (waitQ.size() >= STATIC_MAX_WAIT) {   // черга повна — не тримаємо ще одне з'єднання
    statBusy++;
    request->send(503, "text/plain", "BUSY");
    return true;
  }

  // new без винятків (nothrow_new.cpp): нуль — бібліотека сама закриє з'єднання
  request->send(new QueuedFileResponse(sdPath, contentType ? contentType : contentTypeFor(sdPath), etag));
  return true;
}

// Тека /web як корінь сайту; конфіги з кореня статикою не віддаються (staticGuard)
class WebStaticHandler : public AsyncWebHandler {
  static String sdPathFor(const String& url)
  {
    String p = String(SD_DIR_WEB) + url;
    if (p.endsWith("/")) p += "index.html";
    return p;
  }

public:
  bool canHandle(AsyncWebServerRequest* request) override
  {
    if (request->method() != HTTP_GET) return false;
    if (!staticGuard(request)) return false;
    // бібліотека зберігає лише «цікаві» заголовки, а canHandle кличеться до їх розбору
    request->addInterestingHeader("If-None-Match");
    struct stat st;
    return sdStat(sdPathFor(request->url()), st);
  }

  void handleRequest(AsyncWebServerRequest* request) override
  {
    if (!sendSdFile(request, sdPathFor(request->url()), nullptr, true))
      request->send(404, "text/plain", "404");   // зник між canHandle і тут
  }
};

AsyncWebHandler* newWebStaticHandler() { return new WebStaticHandler(); }

// Перший у списку обробників: коли heap майже вичерпано, будь-який запит одразу отримує коротку 503,
// а не будує відповідь, на яку пам'яті вже немає. 27 одночасних з'єднань на тестовому (05.12) доводили
// мінімум до 780 Б і падіння. Не чіпаємо вхід, перезапуск і OTA — у них свої перевірки
class LowMemGuard : public AsyncWebHandler {
public:
  bool canHandle(AsyncWebServerRequest* request) override
  {
    const String& url = request->url();
    webTraceRequest(url, request->method());   // для траси Task WDT (debug_log.cpp)
    if (url.startsWith("/api/auth/") || url == "/api/restart" || url == "/update") return false;
    // Поки дозволено OTA — решту не обслуговуємо: відкриті сторінки опитували контролер під час заливки,
    // їхні відповіді (8–15 КБ) з'їдали й дробили пам'ять, і прийом прошивки ставав (06.12, «Немає даних
    // 120 с»). Сторінки самі повторюють GET на 503 (i18n.js)
    if (otaAuthorized) return true;
    return ESP.getFreeHeap() < GUARD_MIN_FREE;
  }

  void handleRequest(AsyncWebServerRequest* request) override
  {
    if (otaAuthorized) {
      statOta++;
      request->send(503, "text/plain", "OTA");
      return;
    }
    statGuard++;
    request->send(503, "text/plain", "LOW_MEMORY");
  }
};

AsyncWebHandler* newLowMemGuardHandler() { return new LowMemGuard(); }

void webStaticJson(Print& out, bool& first)
{
  jsonUInt(out, first, "staticWaiting", waitQ.size() + (slotOwner ? 1 : 0));
  jsonUInt(out, first, "staticServed",  statServed);
  jsonUInt(out, first, "staticBusy",    statBusy);
  jsonUInt(out, first, "lowMemRejects", statGuard);
  jsonUInt(out, first, "otaRejects",    statOta);
  jsonUInt(out, first, "staticStalls",  statStall);
}
