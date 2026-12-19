// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// operator new без винятків: при вичерпаному heap — nullptr, а не std::bad_alloc → abort() → рестарт.
//
// 05.12 (журнал консолі тестового): під навалою з'єднань падав саме прийом нового клієнта —
// AsyncServer::_accept (`new AsyncClient`, задача lwIP) і AsyncWebServer (`new AsyncWebServerRequest`).
// Обидві бібліотеки нуль перевіряють і просто закривають з'єднання, але GCC вважає, що звичайний
// new нуля не повертає, і такі перевірки викидає — тому в main/build_opt.h `-fcheck-new` (він іде
// і в компіляцію бібліотек): з ним конструктор на нулі не викликається, вираз new дає nullptr.
// Новий код: результат new перевіряти так само, як malloc.
#include <stdlib.h>
#include <new>

void* operator new(size_t size) { return malloc(size ? size : 1); }
void* operator new[](size_t size) { return malloc(size ? size : 1); }
