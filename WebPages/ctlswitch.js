// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// ===== Вибір контролера в шапці (application.html, logs.html, provisioning.html) =====
// Список «цей контролер + інші з /controllers.json»; вибір відкриває ту саму сторінку іншого
// контролера. Сторінки на всіх контролерах однакові, а застосунки, журнал і пристрої живуть там,
// де фізично підключені, — тож сторінка завжди працює з ресурсами свого контролера.
// Один контролер — списку немає. Телефон: список стискається (max-width), шапка переноситься (common.css).
(function () {

  function isSelf(c, selfIp) {
    const h = location.hostname.toLowerCase();
    return c.ip === selfIp || c.ip === h ||
           (!!c.host && (c.host + '.local').toLowerCase() === h);
  }

  async function getJson(url) {
    const ctl = new AbortController();
    const t = setTimeout(() => ctl.abort(), 5000);
    try {
      const r = await fetch(url, { signal: ctl.signal });
      return r.ok ? r.json() : null;
    } catch (e) {
      return null;
    } finally {
      clearTimeout(t);
    }
  }

  // Вікно PIN іншого контролера (стилі .modal-backdrop / .modal — common.css). Вхід — POST /api/auth/ui
  // на тому контролері (CORS дозволено для контролерів з /controllers.json). → токен або null (скасовано)
  function askPinAndLogin(ip, name) {
    return new Promise(resolve => {
      const bd = document.createElement('div');
      bd.className = 'modal-backdrop show';
      bd.innerHTML =
        '<div class="modal" role="dialog" aria-modal="true" style="max-width:320px">' +
        '<h3>Вхід за PIN</h3><p><span>Контролер</span> <b data-i18n-skip></b></p>' +
        '<input type="password" inputmode="numeric" autocomplete="off" ' +
        'style="width:100%;box-sizing:border-box;padding:10px;border-radius:8px;border:1px solid #ccc;font-size:16px">' +
        '<div class="ctl-pin-err" style="color:#c62828;font-size:.9em;margin-top:6px;display:none"></div>' +
        '<div class="modal-actions"><button type="button" class="btn btn-secondary">Скасувати</button>' +
        '<button type="button" class="btn btn-primary">Увійти</button></div></div>';
      bd.querySelector('b').textContent = name;
      const input = bd.querySelector('input');
      const err = bd.querySelector('.ctl-pin-err');
      const btns = bd.querySelectorAll('button');

      let done = false;
      const close = v => {
        if (done) return;
        done = true;
        bd.remove();
        resolve(v);
      };

      const submit = async () => {
        const pin = input.value.trim();
        if (!pin) return;
        err.style.display = 'none';
        try {
          const r = await fetch('http://' + ip + '/api/auth/ui', {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ pin })
          });
          const t = await r.text();
          if (r.ok) { close(t); return; }
          err.textContent = r.status === 401 ? 'Невірний PIN' : 'Помилка входу';
        } catch (e) {
          err.textContent = 'Контролер не відповідає';
        }
        err.style.display = 'block';
      };

      btns[0].onclick = () => close(null);
      btns[1].onclick = submit;
      input.addEventListener('keydown', e => {
        if (e.key === 'Enter') submit();
        if (e.key === 'Escape') close(null);
      });
      bd.addEventListener('click', e => { if (e.target === bd) close(null); });
      document.body.appendChild(bd);
      setTimeout(() => input.focus(), 50);
    });
  }

  async function init() {

    const header = document.querySelector('header');
    if (!header) return;

    const info = await getJson('/api/info');
    const selfIp = (info && info.ip) || location.hostname;

    const data = await getJson('/api/controllers');
    const list = (data && data.controllers) || [];

    const others = list.filter(c => c.ip && !isSelf(c, selfIp));
    if (!others.length) return;

    const me = list.find(c => isSelf(c, selfIp));

    const sel = document.createElement('select');
    sel.className = 'ctl-switch';
    sel.title = 'Контролер';

    const own = document.createElement('option');
    own.value = '';
    own.textContent = me && me.name ? me.name : 'Цей контролер';
    if (me && me.name) own.setAttribute('data-i18n-skip', '');
    sel.appendChild(own);

    others.forEach(c => {
      const o = document.createElement('option');
      o.value = c.ip;
      o.textContent = c.name || c.ip;
      o.setAttribute('data-i18n-skip', '');
      sel.appendChild(o);
    });

    sel.onchange = async () => {
      if (!sel.value) return;
      const ip = sel.value;
      const url = 'http://' + ip + location.pathname;

      // Сторінка під PIN (журнал: ?token=) — увійти на вибраний контролер його PIN і перейти з токеном
      if (new URLSearchParams(location.search).has('token')) {
        const name = sel.options[sel.selectedIndex].textContent;
        const token = await askPinAndLogin(ip, name);
        sel.value = '';
        if (token) location.href = url + '?token=' + encodeURIComponent(token);
        return;
      }

      location.href = url;
    };

    // одразу після заголовка: перед значком пам'яті й перемикачем мови (вони тиснуться праворуч)
    const before = header.querySelector('.mem-badge, .i18n-switch');
    header.insertBefore(sel, before);
  }

  if (document.readyState === 'loading')
    document.addEventListener('DOMContentLoaded', init);
  else
    init();
})();
