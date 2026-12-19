// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// ===== Стан пам'яті контролера (спільне для provisioning.html і application.html) =====
// GET /api/system/memory → значок у шапці (🟢/🟡/🔴 + слоти) і банер на 🟡/🔴.
// Оновлюється при завантаженні сторінки та відкритті форми додавання, без опитування.

let memStatus = null;

const MEM_LEVELS = [
  { icon: '🟢', name: 'норма' },
  { icon: '🟡', name: 'мало' },
  { icon: '🔴', name: 'критично' }
];

// Переклад цілими рядками (WebPages/i18n.js); українською — як є
function memT(s) {
  return window.I18N ? I18N.t(s) : s;
}

function kb(v) {
  return Math.round((v || 0) / 1024) + ' КБ';
}

function memFreeSlots(m) {
  return Math.max(0, m.cacheMax - m.cacheReserved);
}

function memTooltip(m) {
  return [
    '🟢 норма — пам\'яті достатньо',
    '🟡 мало — за останні 30 хв найбільший суцільний блок або вільна пам\'ять типово нижче 40 КБ, або був 1 рестарт через пам\'ять за добу. Нові пристрої й застосунки можуть погіршити стан',
    '🔴 критично — найбільший блок типово нижче 25 КБ (Telegram і хмара не можуть працювати) або ≥2 рестарти через пам\'ять за добу',
    '',
    'Зараз: вільно ' + kb(m.free) + ', найбільший блок ' + kb(m.largest),
    'Типово за 30 хв: вільно ' + kb(m.medianFree) + ', блок ' + kb(m.medianLargest),
    'Мінімум від старту: ' + kb(m.minFree) + ' (короткі провали TLS — це норма)',
    'Рестартів через пам\'ять за добу: ' + m.heapRestarts24h,
    '',
    'Слоти — місця для параметрів датчиків у кеші значень:',
    'зарезервовано ' + m.cacheReserved + ' з ' + m.cacheMax +
      ' (заповнено ' + m.cacheUsed + '), вільно ' + memFreeSlots(m)
  ].map(memT).join('\n');
}

function memBannerText(m) {
  return memT(memBannerUk(m));
}

function memBannerUk(m) {
  if (m.level >= 2)
    return '🔴 Пам\'яті контролера критично мало: Telegram і хмара можуть не працювати. ' +
           'Не додавайте нових пристроїв і застосунків, краще видаліть непотрібні.';
  if (m.level === 1)
    return '🟡 Пам\'яті контролера мало. Нові пристрої й застосунки можуть погіршити ' +
           'стан — додавайте лише потрібне.';
  return '';
}

// badgeId — елемент у шапці; bannerId — банер (може бути відсутній)
async function loadMemStatus(badgeId, bannerId) {
  try {
    const r = await fetch('/api/system/memory');
    if (!r.ok) throw new Error(r.status);
    memStatus = await r.json();
  } catch (e) {
    memStatus = null;
  }

  const badge = document.getElementById(badgeId);
  const banner = bannerId ? document.getElementById(bannerId) : null;

  if (!memStatus) {
    if (badge) { badge.textContent = '⚪ Пам\'ять: н/д'; badge.title = 'Не вдалося отримати стан пам\'яті'; }
    if (banner) banner.style.display = 'none';
    return null;
  }

  const m = memStatus;
  const lv = MEM_LEVELS[m.level] || MEM_LEVELS[0];

  if (badge) {
    badge.textContent = lv.icon + ' Пам\'ять · Слоти: ' + m.cacheReserved + '/' + m.cacheMax;
    badge.title = memTooltip(m);
    badge.className = 'mem-badge mem-l' + m.level;
  }

  if (banner) {
    const text = memBannerText(m);
    banner.textContent = text;
    banner.className = 'mem-banner mem-l' + m.level;
    banner.style.display = text ? '' : 'none';
  }

  return m;
}
