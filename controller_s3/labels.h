// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LABELS_H
#define LABELS_H
#include <Arduino.h>

// Назви параметрів, які дає користувач (з 2.1.0; перші — ключі ключниці: «Ключ 1 · Машина»).
// Окремий файл /labels.json {"labels":[{"k":<ключ параметра>,"n":"назва"}]}, а не поле в devices.json:
// запис ключниці з назвами не вміщався б у документи на 1 КБ, якими devices.json читають модулі.
// Ключ параметра — makeKey(devkey, ім'я) — не змінюється, тож назви переживають і повторне додавання
// пристрою. Файл маленький — тримаємо його весь в ОЗП; читання й запис — під замком (дві задачі).

#define LABEL_MAX      32    // скільки назв усього
#define LABEL_NAME_LEN 48    // байтів UTF-8 з нулем: 20 символів кирилицею вміщаються

bool labelGet(uint32_t key, char* out, size_t size);   // false — назви немає
bool labelsSet(const uint32_t* keys, const char* const* names, uint8_t n);   // порожня назва — прибрати
bool labelsRemove(const uint32_t* keys, uint8_t n);
void writeLabelsJson(Print& out);   // {"labels":{"<ключ>":"назва",...}} для сторінок

#endif
