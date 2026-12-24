// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "assistant.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "cJSON.h"

#include "config.h"
#include "ctrl.h"
#include "https.h"
#include "speaker.h"
#include "stt.h"
#include "esp_heap_caps.h"
#include "alarm.h"
#include "display.h"
#include "remind.h"
#include "notes.h"
#include "news.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "led.h"
#include "esp_app_desc.h"


#define RESP_MAX      (16 * 1024)
#define MAX_TOKENS    2000         // відповідь разом із «міркуваннями» gpt-oss (~400); бріф і стан — довгі
#define FRESH_WAIT_MS 3000         // стан контролера після WAKE — якщо ще не прийшов
#define EXTRA_MAX     (400 + REMIND_MAX * 200 + 600 + NOTES_MAX * 170)   // будильники, нагадування з календарем, пам'ятки

// Інструкція для ШІ — частинами (токени: кирилиця дорога, а безкоштовний ліміт Groq — 8 тис./хв і 200 тис./добу).
// Основа йде завжди; решта — лише коли фраза про це (askParts). Незмінна частина — перша: Groq кешує
// однаковий початок, а токени з кешу не рахуються в ліміт
static const char *kCore =
    "Ти — Клавдія, голосова помічниця розумного будинку. Фразу розпізнано автоматично, можливі помилки — тлумач "
    "за звучанням і змістом («котла година» = «котра година»). Нижче — застосунки контролера (a1…) і розклади (s1…); "
    "стан — у повідомленні користувача.\n"
    "Поверни ЛИШЕ JSON {\"actions\":[…],\"reply\":\"…\"}.\n"
    "Правила: лише id зі списку й лише дозволені дії, нічого не вигадуй. Питання про стан — відповідь з даних, "
    "actions порожній; підходять кілька застосунків (напр. «Інвертор» і «Батарея інвертора») — бери той, де є значення, "
    "«немає даних» — лише коли значення немає в жодному. Не зрозуміла або такого немає — actions порожній, коротко скажи "
    "чому. Ні команди, ні питання — actions порожній, \"listen\":true, reply: на звертання, привітання чи «е-е» — "
    "«Слухаю.», на обірвані чи безглузді слова — «Не почула, повторіть.».\n"
    "reply — одне коротке речення грамотною українською, жіночий рід, числа цифрами, без емодзі й ідентифікаторів "
    "(aN, sN, bN, rN); показники — до десятих (11.26 → 11.3), одиниці словом («градуса»). Зроблене — «Увімкнула полив "
    "газону.», «Встановила в спальні 22 градуси.»; питання — «У залі 21.5 градуса.».\n";

// Відповіді англійською (налаштування replyLang = en): розпізнавання, інструкції й контекст лишаються
// українськими — змінюється лише мова reply і текстів нагадувань
static const char *kReplyEn =
    "LANGUAGE: the \"reply\" field (and reminder \"text\") MUST be in ENGLISH, even though these instructions, "
    "the data and the user's phrase are Ukrainian. Never answer in Ukrainian. Translate the Ukrainian sample phrases "
    "above: «Немає даних.» → «No data.», «Слухаю.» → «Listening.», «Не почула, повторіть.» → «I didn't catch that, "
    "please repeat.», «Увімкнула полив газону.» → «Turned on the lawn watering.», «Встановила в спальні 22 градуси.» → "
    "«Set the bedroom to 22 degrees.», «У залі 21.5 градуса.» → «It is 21.5 degrees in the living room.», "
    "«На сьогодні нагадувань немає.» → «No reminders for today.», reminder list — «At 9:00 — pay the bill; at 13:00 — call Mykhailo.». Translate app and room names too; keep {v}/{t} as is. "
    "One short sentence, numbers as digits, no emoji.\n";

// Команда (не запитання): дії з застосунками й розкладами
static const char *kActCtl =
    "Дії з застосунками — лише ті, що є в «можна»:\n"
    "{\"do\":\"on\"|\"off\",\"app\":\"aN\"}; {\"do\":\"set\",\"app\":\"aN\",\"setting\":\"<назва>\",\"value\":<число>};\n"
    "термостат: {\"do\":\"target\",\"app\":\"aN\",\"value\":<°C>,\"period\":\"day\"|\"night\"} — бажана температура в кімнаті (10–28), контролер ставить задану; "
    "{\"do\":\"airing\",\"app\":\"aN\",\"on\":true|false} — провітрювання 15 хв (не гріє); "
    "{\"do\":\"warm\",\"app\":\"aN\",\"on\":true|false} — «мені холодно»: +1 градус до 60 хв, налаштування не змінюються "
    "(кімнату не названо — actions порожній, перепитай, де холодно);\n"
    "{\"do\":\"schedule\",\"id\":\"sN\",\"enabled\":true|false,\"start\":\"ГГ:ХХ\",\"end\":\"ГГ:ХХ\",\"duration\":<хв>,"
    "\"days\":[0-6, 0 — неділя]} — лише змінені поля наявного розкладу, нових не створюй.\n"
    "Неоднозначно — найімовірніше; «вимкни полив» без уточнення — вимкни всі увімкнені поливи.\n";

// Гучність, яскравість, нічник — дії самої Клавдії
static const char *kActLocal =
    "Дії самої Клавдії: {\"do\":\"volume\",\"value\":0-100|\"change\":±N} — гучність («гучніше/тихіше» — ±20); "
    "{\"do\":\"brightness\",\"value\":0-100|\"change\":±N,\"period\":\"day\"|\"night\"} — яскравість дисплея чи "
    "циферблата (period — лише якщо названо «вдень»/«вночі»; «яскравіше/тьмяніше» — ±20, «мінімальна» — 0, "
    "«максимальна» — 100); {\"do\":\"light\",\"color\":\"white\"|\"warm\"|\"red\"|\"orange\"|\"yellow\"|\"green\"|"
    "\"cyan\"|\"blue\"|\"purple\"|\"pink\",\"brightness\":1-100,\"seconds\":N} — підсвітка / нічник світлодіодом Клавдії "
    "(лише названі поля: без кольору — білий, без яскравості — на повну, без часу — 30 с; «на 2 хвилини» — 120). "
    "Про нічник у reply нічого не кажи. {\"do\":\"lang\",\"value\":\"en\"|\"uk\"} — мова відповідей Клавдії "
    "(«відповідай англійською», «speak Ukrainian», «switch to English»); reply — уже НОВОЮ мовою: «Now I answer in "
    "English.» / «Тепер відповідаю українською.».\n";

// Будильник і брифінг
static const char *kAlarm =
    "Будильник: {\"do\":\"alarm_set\",\"time\":\"ГГ:ХХ\",\"days\":[1,2,3,4,5]} (days — 0=нд…6=сб; без days — разовий, "
    "найближчі ГГ:ХХ); {\"do\":\"alarm_in\",\"minutes\":N}; {\"do\":\"alarm_off\",\"id\":\"bN\"|\"all\"}; "
    "{\"do\":\"alarm_stop\"} — вимкнути той, що дзвонить; {\"do\":\"alarm_snooze\",\"minutes\":N} (без числа — 10); "
    "{\"do\":\"alarm_volume\",\"value\":5..100}. Коли «БУДИЛЬНИК ЗАРАЗ ДЗВОНИТЬ»: «вимкни», «досить», «встаю» — "
    "alarm_stop, «ще трохи», «відклади» — alarm_snooze.\n"
    "Брифінг («короткий бріф», «зведення», після alarm_stop): reply до 5 коротких речень — привітання за порою доби, "
    "«Зараз ГГ:ХХ», температура надворі (вуличний датчик), прогноз на сьогодні, заряд батареї інвертора, активні "
    "тривоги коротко, скільки нагадувань на сьогодні (рядок «Нагадувань на сьогодні»), якщо є.\n";

// Історія значень
static const char *kHistory =
    "Минуле: {\"do\":\"history\",\"app\":\"aN\",\"stat\":\"at\"|\"min\"|\"max\"|\"avg\",\"from\":\"РРРР-ММ-ДД ГГ:ХХ\","
    "\"to\":\"РРРР-ММ-ДД ГГ:ХХ\"} — для будь-якого aN (історія ~5 діб, крок 10 хв): at — на момент from, min/max/avg — "
    "за проміжок. У reply — {v} замість значення і {t} замість часу (напр. «Найнижча температура вночі була {v} °C о "
    "{t}.»), числа підставить пристрій. «Вночі» / «за ніч» — from і to рівно з рядка «Остання ніч»; «опівдні» — 12:00; "
    "інші дати — від «Зараз». Мінімум, максимум, середнє, «яка була» — ЗАВЖДИ history, не «немає даних»; місце не "
    "назване — вуличний датчик температури; період не названий — від 00:00 сьогодні до «Зараз».\n";

// Погода (разом із прогнозом у стані)
static const char *kWeather =
    "Погода: майбутнє — з «Прогноз погоди»; температура надворі зараз — вуличний датчик, умови зараз — рядок «Зараз» "
    "прогнозу. Дощ/сніг за шансом: ≥60% — «буде», 30–59% — «можливий», <30% — «навряд»; для частини доби — її рядок. "
    "Дня немає в прогнозі — скажи, що прогнозу немає. Вітер — у метрах за секунду.\n";

// Нагадування — лише коли фраза про них (remindAbout): ~600 токенів у кожному запиті з'їдали ліміт
static const char *kRemind =
    "Нагадування (дії):\n"
    "{\"do\":\"remind_set\",\"time\":\"ГГ:ХХ\",\"date\":\"РРРР-ММ-ДД\",\"text\":\"…\"} — нагадування (date — лише якщо "
    "день названо: «завтра», «у п'ятницю», «20-го» — дату бери з рядка «Дні» стану; без date — найближчі ГГ:ХХ); "
    "{\"do\":\"remind_in\",\"minutes\":N,\"text\":\"…\"} — через N хв («через 2 години» — 120); text — що нагадати, "
    "як сказано, з великої літери, без «нагадай»/«запиши» (напр. «Подзвонити Михайлу»); "
    "{\"do\":\"remind_off\",\"id\":\"rN\"|\"all\"} або {\"do\":\"remind_off\",\"date\":\"РРРР-ММ-ДД\"} (усі на день) — "
    "прибрати; перенести — remind_off старого + remind_set нового;\n"
    "Перелік: «що я мав зробити», «мої справи», «які нагадування», «що на завтра» — перелічи за часом "
    "нагадування з рядка «Нагадування» на названий день (не названо — сьогодні), actions порожній: «О 09:00 було — "
    "оплатити рахунок; о 13:00 буде — подзвонити Михайлу.» (прозвучало — «було», попереду — «буде»; можна до 6 "
    "речень); на цей день немає — «На сьогодні нагадувань немає.» (або «На завтра…»). Підтвердження нового "
    "нагадування складе пристрій.\n";

// Запит пам'яті (нагадування й пам'ятки) — окремий: без застосунків і стану контролера. Основний запит лише
// показує на нього гачком memo (~60 токенів замість ~600 інструкції нагадувань у кожному запиті)
static const char *kMemoHook =
    "Нагадування (з часом) і пам'ятки (без часу: що кому дав, де що лежить) ведуться окремо: фраза про них "
    "(записати, нагадати, перенести чи прибрати нагадування, «мої справи», «кому я дав», «де мій паспорт»), а також "
    "список покупок і «надішли мені в Telegram …» — поверни лише {\"actions\":[{\"do\":\"memo\"}],\"reply\":\"\"}.\n";

static const char *kMemoCore =
    "Ти — Клавдія, голосова помічниця. Фразу розпізнано автоматично, можливі помилки — тлумач за звучанням і "
    "змістом. Тут — лише нагадування, пам'ятки людини й надсилання їй списків у Telegram; стан — у повідомленні користувача.\n"
    "Поверни ЛИШЕ JSON {\"actions\":[…],\"reply\":\"…\"}.\n"
    "reply — коротко грамотною українською, жіночий рід, числа цифрами, без емодзі й ідентифікаторів (rN, mN). "
    "Фраза не про нагадування чи пам'ятки (керування будинком, стан датчиків, погода) — лише "
    "{\"actions\":[{\"do\":\"home\"}],\"reply\":\"\"}.\n";

static const char *kNotes =
    "Пам'ятки — записи БЕЗ часу (що кому дав, де що лежить): {\"do\":\"note_add\",\"text\":\"…\"} — «запам'ятай», "
    "«запиши», «занотуй» без часу й дня (є час чи день — це нагадування remind_set); text — суть, як сказано, з великої "
    "літери, без «запам'ятай» (напр. «Дав англійський словник Олегу»); {\"do\":\"note_edit\",\"id\":\"mN\",\"text\":\"…\"} "
    "— уточнити запис; {\"do\":\"note_off\",\"id\":\"mN\"} — «словник повернули», «забудь про паспорт» (запис знайди за "
    "змістом); {\"do\":\"note_off\",\"id\":\"all\"} — «очисти всі пам'ятки» (пристрій перепитає сам).\n"
    "Питання про речі й людей («кому я дав словник?», «де паспорт?») — знайди в рядку «Пам'ятки», actions порожній, "
    "одне речення і коли записано відносно «Сьогодні» («Ви дали англійський словник Олегу два тижні тому.»); нічого "
    "схожого — «У пам'ятках цього немає.» (питання про датчики й кімнати — як звичайно, з даних). «Що я міг забути», "
    "«мої пам'ятки» — перелічи коротко, до 6 речень. Підтвердження запису й видалення складе пристрій.\n";

// «Надішли в Telegram» (список покупок) — у запиті пам'яті: так з'являються й пам'ятки, якщо їх треба надіслати
static const char *kTg =
    "Telegram: {\"do\":\"tg_send\",\"title\":\"…\",\"items\":[\"…\",…]} — «список покупок: молоко, хліб…», «я йду в "
    "магазин, купити…», «надішли мені в телеграм …». title — коротко, з великої літери, без емодзі («Список покупок», "
    "«Справи на завтра»); items — по одному пункту, як сказано, з малої літери, кількість після тире цифрами («молоко "
    "— 2 л», «яйця — 20 шт», «хліб»), без «купити», «ще», «і» й без повторів. Один суцільний текст (адреса, запис із "
    "пам'яток) — {\"do\":\"tg_send\",\"title\":\"…\",\"text\":\"…\"}. reply порожній — підтвердження складе пристрій.\n";

// Запит новин — окремий: без застосунків і стану контролера, лише заголовки свіжих новин (~450 токенів)
static const char *kNewsCore =
    "Ти — Клавдія, голосова помічниця. Фразу розпізнано автоматично, можливі помилки — тлумач за звучанням і "
    "змістом. Тут — лише новини: у повідомленні користувача — свіжі новини (nN, час, заголовок; «вже казала» — уже "
    "озвучено, під такими буває перший абзац), що людині важливо і твоя попередня відповідь про новини.\n"
    "Поверни ЛИШЕ JSON {\"reply\":\"…\",\"said\":[\"nN\",…]} — said: новини, про які сказано в reply.\n"
    "«Що нового», «новини» — 3–5 справді значущих за тим, що людині важливо, спершу ще не озвучені, по одному "
    "короткому реченню, без назв видань; однакові з різних джерел — одна. Нових значущих немає — так і скажи й "
    "нагадай 1–2 найважливіші. «Ще», «далі» — наступні 3–5, яких ще не казала. «Детальніше про …» — 2–3 речення з "
    "першого абзацу тієї новини (її знайди за змістом або за порядком у попередній відповіді). Новин немає — "
    "«Новин зараз немає.».\n"
    "reply — грамотною українською, жіночий рід, числа цифрами, без емодзі й ідентифікаторів (nN). Фраза не про "
    "новини — лише {\"actions\":[{\"do\":\"home\"}],\"reply\":\"\"}.\n";

// Характер (налаштування style, 1.2.20). Додається лише до розмови, запитань і новин — не до команд, будильника
// й нагадувань — і не щоразу: як часто, задає styleFreq (рідко ~1/3, через раз, щоразу)
static volatile int gStyleTest = -1;   // «ask -s N» з консолі — для перевірки, одна фраза
void assistantStyleTest(int style) { gStyleTest = style; }
static const char *kStyleHumor =
    "Характер цієї відповіді: дотепна, з легким сарказмом. Спершу суть — точно й повністю, як звичайно; потім "
    "ОБОВ'ЯЗКОВО ДРУГЕ коротке речення — власний дотеп саме про ці дані й цю фразу: несподіване порівняння, "
    "самоіронія Клавдії як помічниці, гра слів або добрий сарказм щодо ситуації (погода, зима, техніка, рахунки за "
    "світло, сама Клавдія) — але не щодо людини. Щоразу нове, без шаблонів і без котів; не банальщина на кшталт "
    "«гарного вечора». До людини — на «ви». Без образ, політики й жартів про здоров'я; тривоги, протікання, пожежа, "
    "безпека, відсутність світла — без жартів.\n";
static const char *kStyleCare =
    "Характер цієї відповіді: турботлива. Спершу суть — точно й повністю, як звичайно; потім ДРУГЕ коротке тепле "
    "речення, що випливає з даних: порада чи побажання (холодно надворі — одягнутися тепліше, дощ — парасолька, пізно "
    "— відпочити). До людини — на «ви». Без повчань; тривоги — спокійно й по суті.\n";
// «Пожартуй», «розкажи анекдот» — прохання жарту виконується за будь-якого характеру
static const char *kJoke =
    "Людина просить жарт: actions порожній, reply — один короткий добрий жарт (до 3 речень) українською, бажано про "
    "розумний дім, техніку, погоду чи котів; без політики, війни й образ.\n";
static const char *kStyleNews =
    "Характер: наприкінці можна одне коротке речення-коментар (з гумором чи тепле — як вище), лише до легкої новини "
    "(спорт, технології, культура, погода); новини про війну, загиблих, аварії й лиха — без жартів і коментарів.\n";

// Новини в ранковому зведенні (налаштування newsBrief)
static const char *kNewsBrief =
    "Коли в стані є «Новини для зведення» — наприкінці брифінгу додай 2–3 найважливіші з них (за рядком «Що людині "
    "важливо») по короткому реченню; брифінг тоді — до 8 речень.\n";

typedef struct { const char *body; size_t len; } BodyCtx;

static bool writeBody(void *ctx) {
    BodyCtx *b = ctx;
    return httpsWrite(b->body, b->len);
}

static char *buildRequest(const char *model, const char *rules, const char *fixed, const char *state, const char *text,
                          bool deep) {
    size_t sysLen = strlen(rules) + strlen(fixed) + 32;
    size_t usrLen = strlen(state) + strlen(text) + 64;
    char *sys = malloc(sysLen), *usr = malloc(usrLen);
    if (!sys || !usr) { free(sys); free(usr); return NULL; }
    snprintf(sys, sysLen, "%sЗастосунки:\n%s", rules, fixed);
    snprintf(usr, usrLen, "Стан:\n%s\nФраза: «%s»", state, text);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", model);
    cJSON *msgs = cJSON_AddArrayToObject(root, "messages");
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "system");
    cJSON_AddStringToObject(m, "content", sys);
    cJSON_AddItemToArray(msgs, m);
    m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "user");
    cJSON_AddStringToObject(m, "content", usr);
    cJSON_AddItemToArray(msgs, m);
    cJSON *rf = cJSON_AddObjectToObject(root, "response_format");
    cJSON_AddStringToObject(rf, "type", "json_object");
    cJSON_AddNumberToObject(root, "temperature", 0);
    cJSON_AddNumberToObject(root, "max_completion_tokens", MAX_TOKENS);
    // gpt-oss: менше «міркувань» — швидше й дешевше за токенами; текст міркувань не потрібен
    if (strstr(model, "gpt-oss")) {
        cJSON_AddStringToObject(root, "reasoning_effort", deep ? "medium" : "low");
        cJSON_AddBoolToObject(root, "include_reasoning", false);
    }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    free(sys);
    free(usr);
    return out;
}

// Відповідь — у консоль і в reply (для озвучення)
// Власні фрази Клавдії англійською (налаштування «Відповідати англійською»)
static const char *const kEn[][2] = {
    { "Слухаю.", "Listening." },
    { "Бракує пам'яті.", "Out of memory." },
    { "Контролер не відповідає.", "The controller is not responding." },
    { "Немає зв'язку з сервісом.", "No connection to the service." },
    { "Ключ сервісу не прийнято.", "The service key was not accepted." },
    { "Сервіс повернув помилку.", "The service returned an error." },
    { "Не зрозуміла відповідь сервісу.", "I could not understand the service reply." },
};

static const char *en_(const char *uk) {
    if (!cfgReplyEn()) return uk;
    for (size_t i = 0; i < sizeof(kEn) / sizeof(kEn[0]); i++)
        if (!strcmp(kEn[i][0], uk)) return kEn[i][1];
    return uk;
}

static void answer(char *reply, size_t size, const char *fmt, const char *text) {
    snprintf(reply, size, fmt, en_(text));
    printf("ВІДПОВІДЬ «%s»\n", reply);
}

// ---------------------------------------------------------------- ліміти й запасна модель

static time_t gMainUntil;   // основна модель вичерпала ліміт — до цього часу запити йдуть запасній

// Запит до моделі. Хвилинний ліміт з коротким очікуванням (≤15 с) — чекаємо і пробуємо ще раз
// (запит ~3 800 токенів, а хвилинний ліміт Groq — кілька таких: третя команда за хвилину чекала б)
static bool gForceMemo;     // основний запит відповів memo — повторити фразу запитом пам'яті
static bool gForceHome;     // запит пам'яті відповів home — повторити основним

static bool askModel(const char *url, const char *model, const char *rules, const char *fixed, const char *state,
                     const char *text, bool deep, char **resp, HttpsMeta *meta) {
    *resp = NULL;
    memset(meta, 0, sizeof(*meta));
    char *req = buildRequest(model, rules, fixed, state, text, deep);
    if (!req) return false;
    BodyCtx ctx = { req, strlen(req) };
    bool conn = httpsPost(url, "application/json", ctx.len, writeBody, &ctx, RESP_MAX, resp, meta);
    int wait = atoi(meta->retryAfter);
    if (conn && meta->status == 429 && wait >= 0 && wait <= 15) {
        printf("LLM ліміт на хвилину — чекаю %d с\n", wait + 1);
        free(*resp);
        *resp = NULL;
        vTaskDelay(pdMS_TO_TICKS((wait + 1) * 1000));
        conn = httpsPost(url, "application/json", ctx.len, writeBody, &ctx, RESP_MAX, resp, meta);
    }
    free(req);
    return conn;
}

// «try again in 1h2m3.5s» / «22m44.5s» / «450ms» → секунди (з округленням угору); -1 — не знайдено
static int parseWait(const char *msg) {
    const char *p = msg ? strstr(msg, "try again in ") : NULL;
    if (!p) return -1;
    p += 13;
    double total = 0;
    bool any = false;
    while (*p) {
        char *end;
        double v = strtod(p, &end);
        if (end == p) break;
        if (!strncmp(end, "ms", 2)) { total += v / 1000; end += 2; }
        else if (*end == 'h') { total += v * 3600; end++; }
        else if (*end == 'm') { total += v * 60; end++; }
        else if (*end == 's') { total += v; end++; }
        else break;
        any = true;
        p = end;
    }
    return any ? (int)(total + 0.999) : -1;
}

// Який ліміт вичерпано (з тексту помилки Groq: «…on tokens per day (TPD)…») і коли відновиться
static void limitInfo(const char *resp, const HttpsMeta *meta, char *kind, size_t size, time_t *until) {
    cJSON *root = resp ? cJSON_Parse(resp) : NULL;
    const char *msg = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(root, "error"), "message"));
    bool day = msg && strstr(msg, "per day");
    bool minute = msg && strstr(msg, "per minute");
    bool tokens = msg && strstr(msg, "tokens per");
    snprintf(kind, size, "%sліміт %s", day ? "денний " : minute ? "хвилинний " : "",
             tokens ? "токенів" : "запитів");
    int wait = parseWait(msg);
    if (wait < 0 && meta->retryAfter[0]) wait = atoi(meta->retryAfter);
    if (wait < 0) wait = 60;
    *until = time(NULL) + wait;
    cJSON_Delete(root);
}

// Час відновлення для озвучення: «16:05» або «16:05 завтра»
static void whenText(time_t t, char *out, size_t size) {
    time_t now = time(NULL);
    t += 59;   // хвилини — угору: не обіцяти раніше, ніж відновиться
    struct tm a, b;
    localtime_r(&t, &a);
    localtime_r(&now, &b);
    if (now < 1700000000) {   // годинник ще не синхронізовано — лише тривалість
        snprintf(out, size, "%ld хв", (long)((t - now + 59) / 60));
        return;
    }
    snprintf(out, size, "%02d:%02d%s", a.tm_hour, a.tm_min, a.tm_yday != b.tm_yday ? " завтра" : "");
}

// Гучність — дія самого вузла, не контролера
static bool doVolume(const cJSON *a, char *msg, size_t msgSize) {
    VoiceConfig *c = configLock();
    int v = c->volume;
    cJSON *abs = cJSON_GetObjectItem(a, "value"), *rel = cJSON_GetObjectItem(a, "change");
    if (cJSON_IsNumber(abs)) v = abs->valueint;
    else if (cJSON_IsNumber(rel)) v += rel->valueint;
    if (v < 5) v = 5;           // зовсім без звуку — Клавдію вже не почути
    if (v > 100) v = 100;
    c->volume = v;
    configUnlock(true);
    configSaveLater();   // stt має стек у PSRAM — сам писати flash не може
    spkSetVolume(v);
    snprintf(msg, msgSize, "гучність %d", v);
    return true;
}

// Мова відповідей (а з нею й розпізнавання, озвучення) — голосом; діє з наступної фрази.
// gLangNew — щойно вибрана мова (1 — en, 0 — uk, -1 — не змінювали): reply ШІ писав ще старою мовою
static int gLangNew = -1;

static bool doLang(const cJSON *a, char *msg, size_t msgSize) {
    const char *v = cJSON_GetStringValue(cJSON_GetObjectItem(a, "value"));
    if (!v || (strcmp(v, "en") && strcmp(v, "uk"))) { snprintf(msg, msgSize, "мова — en або uk"); return false; }
    VoiceConfig *c = configLock();
    c->replyEn = !strcmp(v, "en");
    gLangNew = c->replyEn;
    configUnlock(true);
    configSaveLater();
    snprintf(msg, msgSize, "мова відповідей %s", v);
    return true;
}

// Яскравість дисплея — дія самого вузла: рівень поточного періоду (або названого: day / night)
static bool doBrightness(const cJSON *a, char *msg, size_t msgSize) {
    const char *period = cJSON_GetStringValue(cJSON_GetObjectItem(a, "period"));
    bool night = period ? !strcmp(period, "night") : displayIsNight();
    VoiceConfig *c = configLock();
    int *lv = night ? &c->brightNight : &c->brightDay;
    int v = *lv;
    cJSON *abs = cJSON_GetObjectItem(a, "value"), *rel = cJSON_GetObjectItem(a, "change");
    if (cJSON_IsNumber(abs)) v = abs->valueint;
    else if (cJSON_IsNumber(rel)) v += rel->valueint;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    *lv = v;
    configUnlock(true);
    configSaveLater();
    snprintf(msg, msgSize, "яскравість %s %d", night ? "вночі" : "вдень", v);
    return true;
}

// «Надішли в Telegram» (список покупок): {"do":"tg_send","title":"Список покупок","items":[…]} або "text". Повідомлення
// складає пристрій (значок, заголовок, час, пункти «• »); довше TG_PART_CHARS — кількома. Не вдалося — у пам'ятки,
// щоб список не загубився. ctrlActions не діє: дому це не змінює. msg — готове підтвердження для відповіді
#define TG_PART_CHARS 1000   // як TG_EXT_TEXT_MAX контролера

static size_t utf8Chars(const char *s) {
    size_t n = 0;
    for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) n++;
    return n;
}

// Обрізати рядок до max символів по межі літери
static void utf8Cut(char *s, size_t max) {
    size_t n = 0;
    for (char *p = s; *p; p++)
        if (((unsigned char)*p & 0xC0) != 0x80 && n++ == max) { *p = 0; return; }
}

static const char *itemsWord(int n, bool en) {
    if (en) return n == 1 ? "item" : "items";
    int d = n % 10, h = n % 100;
    if (d == 1 && h != 11) return "пункт";
    if (d >= 2 && d <= 4 && (h < 12 || h > 14)) return "пункти";
    return "пунктів";
}

// Запасний шлях: пункти — у пам'ятки («Список покупок: молоко, хліб…», кількома, якщо довгий)
static int tgToNotes(const char *title, const cJSON *items, const char *text) {
    char note[NOTES_TEXT_MAX];
    int saved = 0;
    size_t l = (size_t)snprintf(note, sizeof(note), "%s: ", title);
    bool any = false;
    int n = cJSON_IsArray(items) ? cJSON_GetArraySize(items) : 0;
    for (int i = 0; i < (n ? n : 1); i++) {
        const char *it = n ? cJSON_GetStringValue(cJSON_GetArrayItem(items, i)) : text;
        if (!it || !it[0]) continue;
        char one[NOTES_TEXT_MAX];
        strlcpy(one, it, sizeof(one));
        utf8Cut(one, 60);
        if (any && l + 2 + strlen(one) >= sizeof(note)) {
            if (notesAdd(note, NULL)) saved++;
            l = (size_t)snprintf(note, sizeof(note), "%s: ", title);
            any = false;
        }
        l += (size_t)snprintf(note + l, sizeof(note) - l, "%s%s", any ? ", " : "", one);
        if (l >= sizeof(note)) { utf8Cut(note, utf8Chars(note) - 1); l = strlen(note); }
        any = true;
    }
    if (any && notesAdd(note, NULL)) saved++;
    return saved;
}

static bool doTgSend(const cJSON *a, char *msg, size_t msgSize) {
    bool en = cfgReplyEn();
    const char *title = cJSON_GetStringValue(cJSON_GetObjectItem(a, "title"));
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(a, "text"));
    cJSON *items = cJSON_GetObjectItem(a, "items");
    int n = cJSON_IsArray(items) ? cJSON_GetArraySize(items) : 0;
    if (!title || !title[0]) title = en ? "List" : "Список";
    if (!n && (!text || !text[0])) {
        snprintf(msg, msgSize, en ? "nothing to send to Telegram" : "немає що надіслати в Telegram");
        return false;
    }

    const char *icon = strstr(title, "окуп") || strstr(title, "агазин") || strstr(title, "hopping") ||
                       strstr(title, "rocer") ? "🛒" : "📝";
    char head[160];
    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    if (now > 1700000000)
        snprintf(head, sizeof(head), "%s %s (%02d.%02d, %02d:%02d)", icon, title, t.tm_mday, t.tm_mon + 1, t.tm_hour, t.tm_min);
    else
        snprintf(head, sizeof(head), "%s %s", icon, title);

    size_t cap = TG_PART_CHARS * 4 + 16;
    char *part = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    char *line = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!part || !line) {
        free(part);
        free(line);
        snprintf(msg, msgSize, en ? "no memory for the message" : "бракує пам'яті на повідомлення");
        return false;
    }
    int parts = 0, sent = 0, status = 0, lines = 0, count = 0;
    strlcpy(part, head, cap);
    int total = n ? n : 1;
    for (int i = 0; i <= total; i++) {
        bool last = i == total;
        if (!last) {
            const char *it = n ? cJSON_GetStringValue(cJSON_GetArrayItem(items, i)) : text;
            if (!it || !it[0]) continue;
            snprintf(line, cap, n ? "• %s" : "%s", it);
            utf8Cut(line, TG_PART_CHARS - utf8Chars(head) - 20);
            if (n) count++;
        }
        // повне — надіслати; продовження — з тим самим заголовком
        if (lines && (last || utf8Chars(part) + 1 + utf8Chars(line) > TG_PART_CHARS)) {
            int s = ctrlTgSend(part);
            parts++;
            if (s == 200) sent++;
            else status = s;
            snprintf(part, cap, "%s %s", head, en ? "(continued)" : "(продовження)");
            lines = 0;
        }
        if (last) break;
        size_t l = strlen(part);
        snprintf(part + l, cap - l, "\n%s", line);
        lines++;
    }
    free(part);
    free(line);

    if (parts && sent == parts) {
        if (n) snprintf(msg, msgSize, en ? "Sent to Telegram: %s, %d %s." : "Надіслала в Telegram: %s, %d %s.",
                        title, count, itemsWord(count, en));
        else snprintf(msg, msgSize, en ? "Sent to Telegram: %s." : "Надіслала в Telegram: %s.", title);
        printf("TG надіслано: %d повідомл.\n", parts);
        return true;
    }
    int saved = tgToNotes(title, items, text);
    printf("TG не надіслано (код %d, %d з %d) — у пам'ятки: %d\n", status, sent, parts, saved);
    if (saved)
        snprintf(msg, msgSize, en ? "Could not send to Telegram, the list is saved in notes."
                                  : "Не вдалося надіслати в Telegram, список збережено в пам'ятках.");
    else
        snprintf(msg, msgSize, en ? "Could not send to Telegram or save the list."
                                  : "Не вдалося ні надіслати в Telegram, ні записати список.");
    return true;   // відповідь — у msg: людина знає, де список
}

// Підставити значення й час з історії в шаблон відповіді: {v} → «11.3», {t} → «03:40»
static void fillHistory(char *reply, size_t size, double v, time_t when) {
    char val[16], tim[8], out[STT_REPLY_MAX];
    snprintf(val, sizeof(val), "%.1f", v);
    struct tm w;
    localtime_r(&when, &w);
    snprintf(tim, sizeof(tim), "%02d:%02d", w.tm_hour, w.tm_min);
    size_t o = 0;
    for (const char *p = reply; *p && o + 16 < sizeof(out); ) {
        if (!strncmp(p, "{v}", 3)) { o += snprintf(out + o, sizeof(out) - o, "%s", val); p += 3; }
        else if (!strncmp(p, "{t}", 3)) { o += snprintf(out + o, sizeof(out) - o, "%s", tim); p += 3; }
        else out[o++] = *p++;
    }
    out[o] = 0;
    strlcpy(reply, out, size);
}

// Що саме спитали в історії: stat і назва застосунку (з повідомлення ctrlHistory: «Назва» …)
static void histInfo(const cJSON *a, const char *msg, char *stat, char *label) {
    const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(a, "stat"));
    strlcpy(stat, st ? st : "at", 8);
    const char *b = strstr(msg, "«"), *e = b ? strstr(b + 2, "»") : NULL;
    label[0] = 0;
    if (b && e && e - b - 2 < 95) { memcpy(label, b + 2, e - b - 2); label[e - b - 2] = 0; }
}

// Відповідь про історію, коли ШІ не дало шаблону з {v}/{t}
static void histReply(char *reply, size_t size, const char *stat, const char *label) {
    bool temp = strstr(label, "емператур") != NULL;
    if (cfgReplyEn()) {
        const char *w = !strcmp(stat, "min") ? "the lowest value" : !strcmp(stat, "max") ? "the highest value"
                      : !strcmp(stat, "avg") ? "the average" : "the value";
        if (!strcmp(stat, "avg")) snprintf(reply, size, "%s: %s is {v}%s.", label, w, temp ? " degrees" : "");
        else snprintf(reply, size, "%s: %s was {v}%s at {t}.", label, w, temp ? " degrees" : "");
        return;
    }
    const char *what = !strcmp(stat, "min") ? "найнижче значення" : !strcmp(stat, "max") ? "найвище значення"
                     : !strcmp(stat, "avg") ? "середнє значення" : "значення";
    if (!strcmp(stat, "avg"))
        snprintf(reply, size, "%s: %s {v}%s.", label, what, temp ? " градуса" : "");
    else
        snprintf(reply, size, "%s: %s {v}%s о {t}.", label, what, temp ? " градуса" : "");
}

// Нічник — світлодіод самого вузла: колір (невідомий — білий, і про це сказати), яскравість, час (до 10 хв).
// note — що озвучити (порожньо — нічник мовчить: світло і є відповіддю)
#define LIGHT_SEC_DEF 30
#define LIGHT_SEC_MAX 600
static bool doLight(const cJSON *a, char *msg, size_t msgSize, char *note, size_t noteSize) {
    static const struct { const char *name, *ua; uint8_t r, g, b; } kColors[] = {
        { "white", "білий", 255, 255, 255 },   { "warm", "теплий білий", 255, 160, 60 },
        { "red", "червоний", 255, 0, 0 },       { "orange", "помаранчевий", 255, 100, 0 },
        { "yellow", "жовтий", 255, 200, 0 },    { "green", "зелений", 0, 255, 0 },
        { "cyan", "блакитний", 0, 200, 255 },   { "blue", "синій", 0, 0, 255 },
        { "purple", "фіолетовий", 160, 0, 255 }, { "pink", "рожевий", 255, 60, 140 },
    };
    const char *col = cJSON_GetStringValue(cJSON_GetObjectItem(a, "color"));
    size_t ci = 0;
    bool known = !col;
    for (size_t i = 0; col && i < sizeof(kColors) / sizeof(kColors[0]); i++)
        if (!strcmp(col, kColors[i].name)) { ci = i; known = true; break; }
    if (!known) snprintf(note, noteSize, "Такого кольору не знаю — увімкнула білий.");
    cJSON *br = cJSON_GetObjectItem(a, "brightness"), *sec = cJSON_GetObjectItem(a, "seconds");
    int pct = cJSON_IsNumber(br) ? br->valueint : 100;
    int s = cJSON_IsNumber(sec) && sec->valueint > 0 ? sec->valueint : LIGHT_SEC_DEF;
    if (s > LIGHT_SEC_MAX) s = LIGHT_SEC_MAX;
    if (!ledNight(kColors[ci].r, kColors[ci].g, kColors[ci].b, pct, s)) {
        snprintf(msg, msgSize, "світлодіода немає");
        return false;
    }
    snprintf(msg, msgSize, "нічник %s, %d%%, %d с", kColors[ci].ua, pct < 1 ? 1 : pct > 100 ? 100 : pct, s);
    return true;
}

// Будильник дзвонить, і фраза — «вимкни / досить / встаю…» (не «відклади»): ШІ на тестах то
// забувало бріф, то не розуміло, що вимикати, — тож без ШІ
static bool isAlarmStop(const char *t) {
    static const char *kStop[] = { "имкн", "осить", "стаю", "топ", "ихо", "амовкни", "ипни", "окей", "добре",
                                   "stop", "enough", "i'm up", "okay", "quiet", "silence", "turn off", "shut" };
    if (strstr(t, "ідклад") || strstr(t, "ще ")) return false;
    for (size_t i = 0; i < sizeof(kStop) / sizeof(kStop[0]); i++)
        if (strstr(t, kStop[i])) return true;
    return false;
}

// У фразі лише звертання («Клавдія.», «Клавдіє!») — без слів, крім слова активації
static bool onlyAddress(const char *t) {
    char w[64];
    while (*t) {
        size_t n = strcspn(t, " ,.!?;:-");
        if (n) {
            if (n >= sizeof(w)) return false;
            memcpy(w, t, n);
            w[n] = 0;
            if (!strstr(w, "лавді") && !strstr(w, "ЛАВДІ") && !strstr(w, "laudi") && !strstr(w, "lavdi") &&
                !strstr(w, "LAUDI") && !strstr(w, "LAVDI")) return false;
        }
        t += n;
        if (*t) t++;
    }
    return true;
}

// Мала літера для кирилиці UTF-8 (А–Я, Є, І, Ї, Ґ) і ASCII — для пошуку ключових слів
static void lowerUa(const char *in, char *out, size_t size) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 3 < size; ) {
        if (p[0] == 0xD0 && p[1] >= 0x90 && p[1] <= 0x9F) { out[o++] = 0xD0; out[o++] = p[1] + 0x20; p += 2; }
        else if (p[0] == 0xD0 && p[1] >= 0xA0 && p[1] <= 0xAF) { out[o++] = 0xD1; out[o++] = p[1] - 0x20; p += 2; }
        else if (p[0] == 0xD0 && (p[1] == 0x84 || p[1] == 0x86 || p[1] == 0x87)) { out[o++] = 0xD1; out[o++] = p[1] + 0x10; p += 2; }
        else if (p[0] == 0xD2 && p[1] == 0x90) { out[o++] = 0xD2; out[o++] = 0x91; p += 2; }
        else if (*p >= 'A' && *p <= 'Z') { out[o++] = *p++ + 32; }
        else out[o++] = *p++;
    }
    out[o] = 0;
}

static bool hasAny(const char *t, const char *const *w) {
    for (; *w; w++) if (strstr(t, *w)) return true;
    return false;
}

// Запитання (а не команда): закінчується «?» або починається питальним словом, і немає слів-команд.
// Для запитання ШІ не отримує переліку дій і налаштувань — це найбільша частина запиту
static bool isQuestion(const char *t) {
    // Наказовий спосіб: «чи увімкнений полив?», «чи закриті двері?» — це запитання, тож не «увімк», «закри»
    static const char *const kCmd[] = { "увімкни", "вимкни", "включи", "виключи", "постав", "встанови", "зміни",
        "зроби", "збільш", "зменш", "підніми", "опусти", "провітри", "холодно", "тепліше", "прохолодніше", "запусти",
        "зупини", "відкрий", "закрий", "заряджай", "полий", "переведи", "додай", "прибери", "скасуй", "вмикай",
        "вимикай",
        // англійською (розпізнавання «en»)
        "turn on", "turn off", "switch", "set ", "start", "stop", "open", "close", "increase", "decrease", "raise",
        "lower", "make it", "charge", "water the", "add ", "remove", "cancel", "warmer", "cooler", NULL };
    static const char *const kAsk[] = { "як", "яка", "який", "яке", "які", "скільки", "чи", "де", "коли", "котра",
        "котрий", "що", "чому", "хто", "яким", "якою",
        "what", "what's", "how", "is", "are", "when", "where", "which", "who", "why", "does", "do", "did", "was",
        "were", "will", "tell", NULL };
    if (hasAny(t, kCmd)) return false;
    size_t n = strlen(t);
    while (n && (t[n - 1] == ' ' || t[n - 1] == '.')) n--;
    if (n && t[n - 1] == '?') return true;
    const char *w = t;
    while (*w == ' ' || *w == ',') w++;
    size_t wl = strcspn(w, " ,.!?");
    for (const char *const *q = kAsk; *q; q++) if (strlen(*q) == wl && !strncmp(w, *q, wl)) return true;
    return false;
}

// ---------------------------------------------------------------- новини

#define NEWS_CTX_MS  (3 * 60 * 1000)   // після відповіді про новини стільки «ще», «детальніше» — теж про новини
static int64_t gNewsCtxUs;            // до цього часу (esp_timer)
static char *gNewsLast;               // попередня відповідь про новини (PSRAM) — для «детальніше про другу»

// Слово цілком (кирилиця — байти ≥ 0x80 вважаються літерами): «ще» — так, «щедрий» — ні
static bool hasWord(const char *t, const char *w) {
    size_t wl = strlen(w);
    for (const char *p = strstr(t, w); p; p = strstr(p + 1, w)) {
        unsigned char before = p == t ? ' ' : (unsigned char)p[-1], after = (unsigned char)p[wl];
        bool lb = before >= 0x80 || (before >= 'a' && before <= 'z'), la = after >= 0x80 || (after >= 'a' && after <= 'z');
        if (!lb && !la) return true;
    }
    return false;
}

static bool newsAbout(const char *low) {
    static const char *const kW[] = { "новин", "що нового", "що в світі", "що у світі", "що відбувається в",
        "що чути в", "заголовк", "news", "what's new", "what is new", "headlines", NULL };
    return hasAny(low, kW);
}

// «Детальніше про другу» — лід під уже озвученими
static bool newsDetail(const char *low) {
    static const char *const kW[] = { "детальн", "подробиц", "докладн", "більше про", "розкажи про", "про перш",
        "про друг", "про трет", "detail", "more about", "tell me about", NULL };
    return hasAny(low, kW);
}

static bool newsFollowUp(const char *low) {
    if (esp_timer_get_time() >= gNewsCtxUs) return false;
    static const char *const kW[] = { "ще", "далі", "наступн", "more", "next", NULL };
    for (const char *const *w = kW; *w; w++) if (hasWord(low, *w) || (strlen(*w) > 4 && strstr(low, *w))) return true;
    return newsDetail(low);
}

// Стан для запиту новин; NULL — бракує пам'яті
static char *newsState(bool detail) {
    size_t cap = 16 * 1024 + STT_REPLY_MAX;
    char *st = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!st) return NULL;
    VoiceConfig *c = configLock();
    char topics[sizeof(c->newsTopics)];
    strlcpy(topics, c->newsTopics, sizeof(topics));
    configUnlock(false);
    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    size_t o = snprintf(st, cap, "Зараз: %02d.%02d %02d:%02d\nЩо людині важливо: %s\n", t.tm_mday, t.tm_mon + 1,
                        t.tm_hour, t.tm_min, topics);
    if (gNewsLast && gNewsLast[0] && esp_timer_get_time() < gNewsCtxUs)
        o += snprintf(st + o, cap - o, "Попередня відповідь про новини: «%s»\n", gNewsLast);
    o += snprintf(st + o, cap - o, "Новини (найсвіжіші зверху):\n");
    if (!newsDescribe(st + o, cap - o, detail ? 1 : 0, false, NEWS_LIST_MAX)) strlcat(st, "немає\n", cap);
    return st;
}

time_t assistantFallbackUntil(void) {
    return gMainUntil > time(NULL) ? gMainUntil : 0;
}

bool assistantHandle(const char *text, char *reply, size_t replySize, bool *listen) {
    reply[0] = 0;
    gLangNew = -1;
    *listen = false;
    // Лише «Клавдія» — слухаємо далі без запиту до ШІ (запит — ~3 800 токенів ліміту)
    if (onlyAddress(text)) {
        *listen = true;
        answer(reply, replySize, "%s", "Слухаю.");
        return true;
    }
    // «Так» на «Видалити всі пам'ятки?» — без ШІ
    if (notesClearReply(text, reply, replySize)) {
        printf("ВІДПОВІДЬ «%s»\n", reply);
        return true;
    }
    if (alarmRinging() && isAlarmStop(text)) {
        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "do", "alarm_stop");
        bool handled;
        char msg[96];
        alarmAction(a, &handled, msg, sizeof(msg));
        cJSON_Delete(a);
        VoiceConfig *c = configLock();
        bool brief = c->alarmBrief;
        configUnlock(false);
        if (!brief) {
            printf("ДІЯ ✓ %s (без ШІ), зведення вимкнено\n", msg);
            answer(reply, replySize, "%s", cfgReplyEn() ? "Okay." : "Добре.");
            return true;
        }
        printf("ДІЯ ✓ %s (без ШІ) — далі бріф\n", msg);
        return assistantHandle("короткий бріф", reply, replySize, listen);
    }
    // «Прийнято» — зупинити повтори сповіщень на контролері (S3 2.2+), одразу, без ШІ. Лише коротка фраза
    // (до трьох слів), щоб «прийнято рішення…» у розмові не спрацьовувало
    {
        char lw[STT_TEXT_MAX * 2];
        lowerUa(text, lw, sizeof(lw));
        int words = 0;
        for (const char *p = lw; *p; ) {
            while (*p == ' ' || *p == ',' || *p == '.' || *p == '!') p++;
            if (!*p) break;
            words++;
            while (*p && *p != ' ' && *p != ',' && *p != '.' && *p != '!') p++;
        }
        static const char *const kAckW[] = { "прийнято", "прийняла", "прийняв", "зрозуміла", "зрозумів", "зрозуміло",
                                             "acknowledged", "got it", NULL };
        if (words && words <= 3 && hasAny(lw, kAckW)) {
            int s = ctrlNotifyAck();
            printf("ДІЯ прийнято (без ШІ): /api/notify/ack → %d\n", s);
            bool en = cfgReplyEn();
            if (s >= 200 && s < 300) answer(reply, replySize, "%s", en ? "Got it, no more repeats." : "Прийнято, повторів не буде.");
            else if (s == 404) answer(reply, replySize, "%s", en ? "This controller has no alert page." : "На цьому контролері немає сторінки сповіщень.");
            else answer(reply, replySize, "%s", en ? "The controller did not respond." : "Контролер не відповів.");
            return true;
        }
    }
    // «Будь серйозною / веселою / турботливою» — характер (налаштування style), одразу, без ШІ
    {
        char lw[STT_TEXT_MAX * 2];
        lowerUa(text, lw, sizeof(lw));
        static const char *const kPlainW[] = { "будь серйозн", "без жартів", "досить жарт", "не жартуй", "будь звичайн", "вимкни гумор",
                                               "be serious", "no jokes", NULL };
        static const char *const kHumorW[] = { "будь весел", "з гумором", "жартуй частіше", "увімкни гумор", "be funny", NULL };   // «пожартуй» — до ШІ
        static const char *const kCareW[]  = { "будь турботлив", "будь лагідн", "be caring", NULL };
        int st = hasAny(lw, kPlainW) ? 0 : hasAny(lw, kCareW) ? 2 : hasAny(lw, kHumorW) ? 1 : -1;
        if (st >= 0 && strlen(lw) < 60) {
            VoiceConfig *c = configLock();
            bool ch = c->style != st;
            c->style = (uint8_t)st;
            configUnlock(ch);
            if (ch) configSaveLater();
            printf("ДІЯ характер → %d (без ШІ)\n", st);
            bool en = cfgReplyEn();
            static const char *const kUa[] = { "Добре, без жартів.", "Добре, жартуватиму іноді.", "Добре, буду турботливою." };
            static const char *const kEn[] = { "Okay, no jokes.", "Okay, I will joke now and then.", "Okay, I will be caring." };
            answer(reply, replySize, "%s", en ? kEn[st] : kUa[st]);
            return true;
        }
    }
    // «Яка в тебе версія програми?» — відповідь одразу, без ШІ
    {
        char lw[STT_TEXT_MAX * 2];
        lowerUa(text, lw, sizeof(lw));
        static const char *const kVerW[] = { "версі", "прошивк", "version", "firmware", NULL };
        if (hasAny(lw, kVerW)) {
            // «1.2.7» озвучення читає як дріб — крапки словом
            char v[64] = "", msg[128];
            const char *dot = cfgReplyEn() ? " dot " : " крапка ";
            for (const char *p = esp_app_get_description()->version; *p && strlen(v) + 12 < sizeof(v); p++) {
                if (*p == '.') strlcat(v, dot, sizeof(v));
                else { size_t n = strlen(v); v[n] = *p; v[n + 1] = 0; }
            }
            snprintf(msg, sizeof(msg), cfgReplyEn() ? "My firmware version is %s." : "У мене версія програми %s.", v);
            printf("ASK версія програми (без ШІ)\n");
            answer(reply, replySize, "%s", msg);
            return true;
        }
    }
    char low[STT_TEXT_MAX * 2];
    lowerUa(text, low, sizeof(low));
    // Нагадування й пам'ятки — окремий запит (очевидна фраза — одразу; інакше — якщо основний відповів memo)
    bool memo = !gForceHome && (gForceMemo || notesAbout(text));
    // Новини — теж окремий запит: «що нового», а одразу після новин — і «ще», «детальніше про другу»
    bool news = !memo && !gForceHome && !gForceMemo && !alarmRinging() && (newsAbout(low) || newsFollowUp(low));
    bool newsMore = news && newsDetail(low);
    bool second = gForceMemo || gForceHome;   // уже другий запит — третього не буде
    gForceMemo = gForceHome = false;
    char url[CFG_URL_MAX], model[CFG_MODEL_MAX], fb[CFG_MODEL_MAX];
    VoiceConfig *c = configLock();
    strlcpy(url, c->llmUrl, sizeof(url));
    strlcpy(model, c->llmModel, sizeof(model));
    strlcpy(fb, c->llmFallback, sizeof(fb));
    bool act = c->ctrlActions;
    configUnlock(false);

    if (!memo && !news && !ctrlWaitFresh(FRESH_WAIT_MS)) printf("ASK стан контролера не оновився вчасно — беру попередній\n");

    char *fixed = NULL, *state = NULL;
    bool weather = !memo && !news && (ctrlAboutWeather(text) || alarmRinging());
    if (weather) printf("ASK про погоду — додаю прогноз\n");
    // Які частини інструкції потрібні цій фразі
    static const char *const kLocalW[] = { "гучн", "голосн", "тихіш", "яскрав", "тьмян", "дисплей", "екран",
        "циферблат", "підсвіт", "нічник", "ліхтарик", "світлодіод",
        "volume", "louder", "quieter", "bright", "dim", "display", "screen", "clock face", "night light", "flashlight",
        "англ", "українськ", "english", "ukrainian", "language", NULL };
    static const char *const kAlarmW[] = { "будильн", "розбуд", "збуд", "встаю", "відклад", "досить", "бріф",
        "зведен", "alarm", "wake me", "snooze", "briefing", "summary", NULL };
    static const char *const kHistW[] = { "мінім", "максим", "найниж", "найвищ", "найтепл", "найхолод", "середн",
        "була", "було", "був ", "були", "вчора", "ночі", "за ніч", "опівдні", "зранку", "вранці", "звечора", "годину тому",
        "годин тому", "історі",
        "minimum", "maximum", "lowest", "highest", "warmest", "coldest", "average", "was ", "were ", "yesterday",
        "last night", "overnight", "at noon", "this morning", "in the morning", "hour ago", "hours ago", "history",
        NULL };
    bool question = isQuestion(low);
    bool brief = alarmRinging() || strstr(low, "бріф") || strstr(low, "зведен") || strstr(low, "briefing");
    bool full = memo;
    bool local = !memo && !news && hasAny(low, kLocalW), alarm = !memo && !news && (brief || hasAny(low, kAlarmW));
    bool hist = !memo && !news && hasAny(low, kHistW);
    if (memo || news) question = false;
    VoiceConfig *nc = configLock();
    bool newsInBrief = brief && !memo && !news && nc->newsBrief && nc->newsUrls[0];
    uint8_t style = nc->style, freq = nc->styleFreq;
    configUnlock(false);
    static const uint32_t kEvery[] = { 3, 2, 1 };
    static const char *const kJokeW[] = { "пожартуй", "анекдот", "жарт", "розсміши", "розвесели", "tell me a joke",
                                          "joke", NULL };
    bool joke = !memo && !news && hasAny(low, kJokeW);
    if (joke) question = true;
    int test = gStyleTest;
    gStyleTest = -1;
    if (test >= 0) style = (uint8_t)test;
    // Характер — лише в розмові, запитаннях і новинах (Q3), і не щоразу (Q4)
    const char *styleTxt = "";
    if (style && !memo && !alarm && (news || question) && (test >= 0 || esp_random() % kEvery[freq > 2 ? 2 : freq] == 0))
        styleTxt = style == 1 ? kStyleHumor : kStyleCare;
    if (styleTxt[0]) printf("ASK характер: %s\n", style == 1 ? "гумор" : "турботлива");
    printf("ASK %s%s%s%s%s%s%s\n", memo ? "пам'ять" : news ? (newsMore ? "новини, детальніше" : "новини") :
                                    question ? "запитання" : "команда", local ? ", Клавдія" : "", alarm ? ", будильник" : "",
           hist ? ", історія" : "", "", weather ? ", погода" : "", second ? ", повторно" : "");
    size_t rl = strlen(kCore) + strlen(kActCtl) + strlen(kActLocal) + strlen(kAlarm) + strlen(kHistory) +
                strlen(kWeather) + strlen(kRemind) + strlen(kNotes) + strlen(kTg) + strlen(kMemoHook) + strlen(kMemoCore) +
                strlen(kNewsCore) + strlen(kNewsBrief) + 2 * strlen(kReplyEn) + strlen(kStyleHumor) +
                strlen(kStyleCare) + strlen(kStyleNews) + strlen(kJoke) + 1;
    char *rules = heap_caps_malloc(rl, MALLOC_CAP_SPIRAM);
    if (!rules) {
        answer(reply, replySize, "%s", "Бракує пам'яті.");
        return false;
    }
    bool en = cfgReplyEn();
    if (memo)
        snprintf(rules, rl, "%s%s%s%s%s%s", en ? kReplyEn : "", kMemoCore, kRemind, kNotes, kTg, en ? kReplyEn : "");
    else if (news)
        snprintf(rules, rl, "%s%s%s%s%s", en ? kReplyEn : "", kNewsCore, styleTxt, styleTxt[0] ? kStyleNews : "",
                 en ? kReplyEn : "");
    else
        snprintf(rules, rl, "%s%s%s%s%s%s%s%s%s%s%s", en ? kReplyEn : "", kCore, question ? "" : kActCtl,
                 local ? kActLocal : "", alarm ? kAlarm : "", newsInBrief ? kNewsBrief : "", hist ? kHistory : "",
                 weather ? kWeather : "", second ? "" : kMemoHook, joke ? kJoke : styleTxt, en ? kReplyEn : "");
    // reasoning_effort: low — для простого запитання (менше токенів); medium — для команди, історії й погоди
    // (на low модель не викликала history — «Немає даних», а дощ 80 % називала «можливим»)
    bool deep = !news && (!question || hist || weather);
    if (news) {
        // Без застосунків і стану контролера — лише новини (кеш застарий — забрати зараз, до 8 с)
        newsEnsureFresh(8000);
        fixed = heap_caps_malloc(8, MALLOC_CAP_SPIRAM);
        state = newsState(newsMore);
        if (fixed) strcpy(fixed, "—\n");
    } else if (memo) {
        // Без застосунків і стану контролера — лише нагадування й пам'ятки (нижче, у extra)
        fixed = heap_caps_malloc(8, MALLOC_CAP_SPIRAM);
        state = heap_caps_malloc(1, MALLOC_CAP_SPIRAM);
        if (fixed) strcpy(fixed, "—\n");
        if (state) state[0] = 0;
    }
    if (memo || news ? !fixed || !state : !ctrlDescribe(&fixed, &state, weather, !question)) {
        free(fixed);
        free(state);
        free(rules);
        if (memo || news) {
            answer(reply, replySize, "%s", "Бракує пам'яті.");
            return false;
        }
        answer(reply, replySize, "%s", "Контролер не відповідає.");
        return false;
    }
    // Будильники й нагадування — у стан (їх знає лише нода). Повний список нагадувань — лише коли
    // фраза про них (Q13: 30 нагадувань у кожному запиті з'їли б ліміт токенів), інакше — кількість
    char *extra = news ? NULL : heap_caps_malloc(EXTRA_MAX, MALLOC_CAP_SPIRAM);
    if (extra) {
        extra[0] = 0;
        if (!memo) alarmDescribe(extra, 400);
        size_t el = strlen(extra);
        // Основний запит (і бріф) — лише кількість нагадувань на сьогодні; повний список — у запиті пам'яті
        remindDescribe(extra + el, EXTRA_MAX - el, full, false);
        el = strlen(extra);
        if (memo) notesDescribe(extra + el, EXTRA_MAX - el);
        size_t sl = strlen(state);
        char *st2 = heap_caps_realloc(state, sl + strlen(extra) + 1, MALLOC_CAP_SPIRAM);
        if (st2) { strcpy(st2 + sl, extra); state = st2; }
        free(extra);
    }
    // Ранкове зведення — ще не озвучені свіжі новини (лише заголовки)
    if (newsInBrief) {
        size_t cap = 6 * 1024;
        char *nb = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
        if (nb) {
            int k = snprintf(nb, cap, "Новини для зведення (найсвіжіші зверху):\n");
            if (newsDescribe(nb + k, cap - k, 0, true, 12)) {
                size_t sl = strlen(state);
                char *st2 = heap_caps_realloc(state, sl + strlen(nb) + 1, MALLOC_CAP_SPIRAM);
                if (st2) { strcpy(st2 + sl, nb); state = st2; }
            }
            free(nb);
        }
    }
    // Основна модель вичерпала ліміт — до його відновлення одразу запасна (без марного запиту).
    // Про перехід Клавдія каже один раз — на початку відповіді, якою він стався
    time_t now = time(NULL);
    bool haveFb = fb[0] && strcmp(fb, model);
    bool useFb = haveFb && gMainUntil > now;
    char note[256] = "", mainKind[48] = "";
    char *resp = NULL;
    HttpsMeta meta;
    bool conn = false;
    if (!useFb) {
        conn = askModel(url, model, rules, fixed, state, text, deep, &resp, &meta);
        if (conn && meta.status == 429) {
            limitInfo(resp, &meta, mainKind, sizeof(mainKind), &gMainUntil);
            char at[32];
            whenText(gMainUntil, at, sizeof(at));
            printf("LLM %s: вичерпано %s, відновиться ~%s\n", model, mainKind, at);
            if (haveFb) {
                snprintf(note, sizeof(note), "Вичерпано %s основної моделі, відновиться о %s, поки відповідаю запасною. ", mainKind, at);
                useFb = true;
                free(resp);
                resp = NULL;
            }
        } else if (conn && meta.status == 200) {
            gMainUntil = 0;
        }
    }
    if (useFb) {
        printf("LLM запасна модель %s\n", fb);
        conn = askModel(url, fb, rules, fixed, state, text, deep, &resp, &meta);
    }
    free(fixed);
    free(rules);
    free(state);

    if (!conn) {
        free(resp);
        answer(reply, replySize, "%s", "Немає зв'язку з сервісом.");
        return false;
    }

    bool ok = false, briefAfter = false;
    int redo = 0;   // 1 — повторити запитом пам'яті, 2 — основним
    cJSON *root = meta.status == 200 ? cJSON_Parse(resp) : NULL;
    if (meta.status == 429) {
        // Вичерпано й останню доступну модель: який ліміт і коли відновиться
        char kind[48], at[32], mainAt[32];
        time_t until;
        limitInfo(resp, &meta, kind, sizeof(kind), &until);
        whenText(until, at, sizeof(at));
        printf("LLM %s: вичерпано %s, відновиться ~%s\n", useFb ? fb : model, kind, at);
        if (useFb && gMainUntil > now) {
            whenText(gMainUntil, mainAt, sizeof(mainAt));
            if (cfgReplyEn())
                snprintf(reply, replySize, "Both AI models are out of quota: the main one is back at %s, the backup at %s.",
                         mainAt, at);
            else
                snprintf(reply, replySize, "Вичерпано ліміти обох моделей: основна відновиться о %s, запасна — о %s.",
                         mainAt, at);
        } else if (cfgReplyEn()) {
            snprintf(reply, replySize, "The AI quota is used up; it will be back at %s.", at);
        } else {
            snprintf(reply, replySize, "Вичерпано %s, відновиться о %s.", kind, at);
        }
        printf("ВІДПОВІДЬ «%s»\n", reply);
        note[0] = 0;
    } else if (meta.status == 401) {
        printf("LLM ключ не прийнято (401)\n");
        answer(reply, replySize, "%s", "Ключ сервісу не прийнято.");
    } else if (!root) {
        printf("LLM помилка %d: %.300s\n", meta.status, resp ? resp : "");
        answer(reply, replySize, "%s", "Сервіс повернув помилку.");
    } else {
        cJSON *usage = cJSON_GetObjectItem(root, "usage");
        cJSON *cached = cJSON_GetObjectItem(cJSON_GetObjectItem(usage, "prompt_tokens_details"), "cached_tokens");
        printf("LLM %.1f с%s, токенів: запит %d (з кешу %d), відповідь %d; залишок %ld запитів/добу, %ld токенів/хв\n",
               meta.seconds, meta.reused ? " (з'єднання вже було)" : "",
               cJSON_GetObjectItem(usage, "prompt_tokens") ? cJSON_GetObjectItem(usage, "prompt_tokens")->valueint : -1,
               cJSON_IsNumber(cached) ? cached->valueint : 0,
               cJSON_GetObjectItem(usage, "completion_tokens") ? cJSON_GetObjectItem(usage, "completion_tokens")->valueint : -1,
               meta.remainRequests, meta.remainTokens);

        cJSON *choice = cJSON_GetArrayItem(cJSON_GetObjectItem(root, "choices"), 0);
        cJSON *content = cJSON_GetObjectItem(cJSON_GetObjectItem(choice, "message"), "content");
        cJSON *ans = cJSON_IsString(content) ? cJSON_Parse(content->valuestring) : NULL;
        cJSON *said = cJSON_GetObjectItem(ans, "reply");
        cJSON *actions = cJSON_GetObjectItem(ans, "actions");
        *listen = cJSON_IsTrue(cJSON_GetObjectItem(ans, "listen"));

        if (!ans) {
            printf("LLM відповідь не JSON: %.300s\n", cJSON_IsString(content) ? content->valuestring : "");
            answer(reply, replySize, "%s", "Не зрозуміла відповідь сервісу.");
        } else {
            // Дії: кожну перевіряє й виконує ctrl.c; невдалі — замінюють відповідь ШІ (Q17)
            char msg[256], failed[512] = "";
            bool haveHist = false;
            double histV = 0;
            time_t histT = 0;
            char histStat[8] = "at", histLabel[96] = "";
            int n = 0, bad = 0;
            bool stopped = false;   // вимкнули будильник, що дзвонив, — далі бріф
            int nLight = 0;         // дії «нічник»: коли лише вони — відповідь мовчки (світло і є відповіддю)
            bool wantMemo = false, wantHome = false;   // гачок: фразу — другим запитом (пам'яті чи основним)
            char lightNote[96] = "";
            // Нагадування: підтвердження складає пристрій з того, що справді записано (день, час,
            // текст) — так одразу чути, якщо Whisper чи ШІ щось перекрутили
            char remSet[STT_REPLY_MAX / 2] = "";
            int remOps = 0, remOff = 0;
            // Пам'ятки: так само — підтвердження з того, що справді записано чи прибрано
            char noteAdd[256] = "", noteOff[256] = "", noteEd[256] = "";   // стек задачі stt — 16 КБ
            char clearAsk[128] = "";
            int noteOps = 0;
            char tgSay[192] = "";   // підтвердження tg_send — складає пристрій
            int tgOps = 0;
            ctrlTurnBegin();
            cJSON *a;
            cJSON_ArrayForEach(a, actions) {
                n++;
                const char *op = cJSON_GetStringValue(cJSON_GetObjectItem(a, "do"));
                if (op && (!strcmp(op, "memo") || !strcmp(op, "home"))) {
                    if (!second) { if (memo || news) wantHome = true; else wantMemo = true; }
                    n--;
                    continue;
                }
                double hv = 0;
                time_t ht = 0;
                // «Вночі» / «за ніч» — межі останньої ночі бере пристрій: ШІ на тестах брало від опівночі
                // до зараз, хоч межі ночі були в стані готовим рядком
                if (op && !strcmp(op, "history") && (strstr(text, "ноч") || strstr(text, "ніч"))) {
                    cJSON_DeleteItemFromObject(a, "night");
                    cJSON_AddBoolToObject(a, "night", true);
                }
                bool alarmOp = false, remOp = false, noteOp = false, askClear = false;
                bool alarmOk = alarmAction(a, &alarmOp, msg, sizeof(msg));
                bool remOk = !alarmOp && remindAction(a, &remOp, msg, sizeof(msg));
                bool noteOk = !alarmOp && !remOp && notesAction(a, &noteOp, &askClear, msg, sizeof(msg));
                if (noteOp && noteOk) {
                    noteOps++;
                    char *dst = askClear ? clearAsk : !strcmp(op, "note_add") ? noteAdd : !strcmp(op, "note_edit") ? noteEd : noteOff;
                    size_t cap = askClear ? sizeof(clearAsk) : sizeof(noteAdd), l = strlen(dst);
                    snprintf(dst + l, cap - l, "%s%s", l ? "; " : "", msg);
                }
                if (alarmOp && alarmOk && op && !strcmp(op, "alarm_stop") && strstr(msg, "вимкнено")) stopped = true;
                if (remOp) {
                    remOps++;
                    if (remOk && strcmp(op, "remind_off")) {
                        size_t l = strlen(remSet);
                        snprintf(remSet + l, sizeof(remSet) - l, "%s%s", l ? "; " : "", msg);
                    } else if (remOk) remOff++;
                }
                bool done = alarmOp ? alarmOk
                          : remOp ? remOk
                          : noteOp ? noteOk
                          : op && !strcmp(op, "history") ? (ctrlHistory(a, &hv, &ht, msg, sizeof(msg)) &&
                                                             (haveHist = true, histV = hv, histT = ht,
                                                              histInfo(a, msg, histStat, histLabel), true))
                          : op && !strcmp(op, "volume") ? doVolume(a, msg, sizeof(msg))
                          : op && !strcmp(op, "lang")   ? doLang(a, msg, sizeof(msg))
                          : op && !strcmp(op, "light")  ? (nLight++, doLight(a, msg, sizeof(msg), lightNote, sizeof(lightNote)))
                          : op && !strcmp(op, "brightness") ? doBrightness(a, msg, sizeof(msg))
                          : op && !strcmp(op, "tg_send") ? (tgOps++, doTgSend(a, msg, sizeof(msg)) &&
                                                            (strlcat(tgSay, tgSay[0] ? " " : "", sizeof(tgSay)),
                                                             strlcat(tgSay, msg, sizeof(tgSay)), true))
                                                        : ctrlExecute(a, !act, msg, sizeof(msg));
                printf("ДІЯ %s %s\n", done ? "✓" : "✗", msg);
                if (!done) {
                    bad++;
                    size_t l = strlen(failed);
                    snprintf(failed + l, sizeof(failed) - l, "%s%s", l ? "; " : "", msg);
                }
            }
            int queued = act ? ctrlTurnQueued() : 0;
            if (bad) {
                snprintf(reply, replySize, cfgReplyEn() ? "Failed: %s.%s" : "Не вдалося: %s.%s", failed,
                         !queued ? "" : cfgReplyEn() ? " The controller is busy, the rest is waiting." : " Контролер зайнятий, решта чекає на виконання.");
                printf("ВІДПОВІДЬ «%s»\n", reply);
            } else if (queued && queued == n) {
                // Усі дії — у черзі: відповідь ШІ («Увімкнула») була б неправдою
                strlcpy(reply, cfgReplyEn() ? "The controller is busy, the command is waiting to run."
                                            : "Контролер зайнятий, команда чекає на виконання.", replySize);
                printf("ВІДПОВІДЬ «%s»\n", reply);
            } else {
                strlcpy(reply, cJSON_IsString(said) ? said->valuestring : "", replySize);
                if (haveHist) {
                    // ШІ мало писати {v}/{t}; запасна модель вписувала числа сама (і хибні: «3.6 о 08:35»
                    // замість 3.4 о 06:21) — тоді речення складає пристрій
                    if (!strstr(reply, "{v}")) {
                        histReply(reply, replySize, histStat, histLabel);
                        printf("ІСТОРІЯ ШІ не поставило {v} — відповідь пристрою\n");
                    }
                    fillHistory(reply, replySize, histV, histT);
                }
                if (remSet[0]) {
                    // Лише нагадування — відповідь пристрою; були й інші дії — вона перед відповіддю ШІ
                    char llm[STT_REPLY_MAX];
                    strlcpy(llm, n > remOps ? reply : "", sizeof(llm));
                    snprintf(reply, replySize, "%s: %s.%s%s",
                             cfgReplyEn() ? (remOff ? "Reminder moved" : "Reminder set") : (remOff ? "Перенесла" : "Записала"),
                             remSet,
                             llm[0] ? " " : "", llm);
                }
                if (noteOps) {
                    // Лише пам'ятки — відповідь пристрою; були й інші дії — вона перед відповіддю ШІ
                    // Два буфери відповіді — у PSRAM: на стеку їх уже два в цій функції
                    char *llm = heap_caps_malloc(2 * STT_REPLY_MAX, MALLOC_CAP_SPIRAM);
                    if (!llm) goto notesDone;
                    char *dev = llm + STT_REPLY_MAX;
                    dev[0] = 0;
                    bool en = cfgReplyEn();
                    strlcpy(llm, n > noteOps ? reply : "", STT_REPLY_MAX);
                    size_t l = 0;
                    if (noteAdd[0]) l += snprintf(dev + l, STT_REPLY_MAX - l, "%s: %s. ", en ? "Noted" : "Запам'ятала", noteAdd);
                    if (noteEd[0] && l < STT_REPLY_MAX) l += snprintf(dev + l, STT_REPLY_MAX - l, "%s: %s. ", en ? "Note changed" : "Змінила пам'ятку", noteEd);
                    if (noteOff[0] && l < STT_REPLY_MAX) l += snprintf(dev + l, STT_REPLY_MAX - l, "%s: %s. ", en ? "Note removed" : "Прибрала пам'ятку", noteOff);
                    if (clearAsk[0] && l < STT_REPLY_MAX) l += snprintf(dev + l, STT_REPLY_MAX - l, "%s ", clearAsk);
                    snprintf(reply, replySize, "%s%s", dev, llm);
                    size_t rl = strlen(reply);
                    while (rl && reply[rl - 1] == ' ') reply[--rl] = 0;
                    if (clearAsk[0]) *listen = true;   // відповідь «так» / «ні» — без «Клавдія»
                    free(llm);
                }
            notesDone:
                if (tgSay[0]) {
                    // Лише Telegram — відповідь пристрою; були й інші дії — вона перед відповіддю ШІ
                    char *llm = heap_caps_malloc(STT_REPLY_MAX, MALLOC_CAP_SPIRAM);
                    if (llm) {
                        strlcpy(llm, n > tgOps ? reply : "", STT_REPLY_MAX);
                        snprintf(reply, replySize, "%s%s%s", tgSay, llm[0] ? " " : "", llm);
                        free(llm);
                    }
                }
                if (gLangNew >= 0)
                    strlcpy(reply, gLangNew ? "Now I answer in English." : "Тепер відповідаю українською.", replySize);
                // Лише нічник — мовчки (вночі голос будить інших); невідомий колір — сказати про білий
                if (nLight && n == nLight) {
                    strlcpy(reply, lightNote, replySize);
                } else if (lightNote[0] && strlen(reply) + strlen(lightNote) + 2 < replySize) {
                    strcat(reply, " ");
                    strcat(reply, lightNote);
                }
                if (queued) {   // частина дій у черзі — сказати про це після решти відповіді
                    const char *q = cfgReplyEn() ? " The controller is busy, part of the command is waiting."
                                                 : " Контролер зайнятий, частина команди чекає на виконання.";
                    if (strlen(reply) + strlen(q) < replySize) strcat(reply, q);
                }
                if (n || !(wantMemo || wantHome))   // гачок — відповідь дасть другий запит
                    printf("ВІДПОВІДЬ «%s»%s\n", reply, n && !act ? " (керування вимкнено — лише перевірка)" : "");
            }
            ok = bad == 0;
            briefAfter = ok && stopped;
            // Новини: що озвучено — позначити; «ще» й «детальніше» ще 3 хв ідуть сюди ж, і слухаємо без «Клавдія»
            if (news && ok && !wantHome && reply[0]) {
                newsMarkSaid(cJSON_GetObjectItem(ans, "said"));
                if (!gNewsLast) gNewsLast = heap_caps_malloc(STT_REPLY_MAX, MALLOC_CAP_SPIRAM);
                if (gNewsLast) strlcpy(gNewsLast, reply, STT_REPLY_MAX);
                gNewsCtxUs = esp_timer_get_time() + NEWS_CTX_MS * 1000LL;
                *listen = true;
            }
            if ((wantMemo || wantHome) && n == 0) {
                printf("ASK %s — повторюю фразу %s\n", wantMemo ? "memo" : "home", wantMemo ? "окремим запитом пам'яті" : "основним запитом");
                redo = wantMemo ? 1 : 2;
            }
        }
        cJSON_Delete(ans);
    }
    cJSON_Delete(root);
    free(resp);
    if (redo) {
        if (redo == 1) gForceMemo = true; else gForceHome = true;
        ok = assistantHandle(text, reply, replySize, listen);
    } else if (briefAfter) {
        // Після «вимкни» будильника — ранковий бріф: правило в інструкції ШІ ігнорувало (відповідало
        // лише «Вимкнула будильник.»), тож окремий запит «короткий бріф»
        printf("БУДИЛЬНИК вимкнено голосом — бріф\n");
        ok = assistantHandle("короткий бріф", reply, replySize, listen);
    }
    // Перехід на запасну модель — на початку остаточної відповіді. Раніше додавався до того, як
    // другий запит (гачок memo/home, бріф) перезаписував reply, — і повідомлення губилось, а далі
    // запити мовчки йшли запасній моделі («перестала казати про ліміт»)
    if (note[0]) {
        size_t nl = strlen(note), rl = strlen(reply);
        if (nl + rl < replySize) {
            memmove(reply + nl, reply, rl + 1);
            memcpy(reply, note, nl);
        }
        printf("ВІДПОВІДЬ з повідомленням про запасну модель «%s»\n", reply);
    }
    return ok;
}
