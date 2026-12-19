# Contributing to Domovyk

Thank you for wanting to help. Domovyk is maintained by a very small team, so please read this first.

## Issues first

- **Bugs:** open an issue with the firmware version (shown on the Update page), what you did, what you
  expected and what happened. Logs from the Journal page help a lot.
- **Ideas and new apps:** open an issue to discuss before writing code. We keep the app set short on
  purpose, and some ideas fit better as your own Google Apps Script app.
- **Hardware:** board changes are welcome as issues with a photo or a KiCad screenshot.

## Pull requests

We accept pull requests selectively. A small, focused change with a clear reason is much more likely to be
merged than a large refactor.

- Follow the code style around your change: comments, logs and UI text are in Ukrainian (English versions
  go into the translation files), `camelCase` functions, `PascalCase` types.
- The controller has very little RAM. No large `JsonDocument`s on the stack, no `String` building in hot
  paths, no blocking calls in the main loop. See `docs/ARCHITECTURE.md`.
- Config files are written only through a temporary file and `sdReplaceFile()`.
- Test on a real device and say in the PR what you tested.

## Contributor License Agreement

Before we can merge your first pull request, the CLA Assistant check will ask you to sign our
[Contributor License Agreement](CLA.md): read it and post the comment
`I have read the CLA Document and I hereby sign the CLA` on your pull request. You sign once; later pull
requests pass automatically. You keep the copyright on your work; the CLA lets
the project distribute it under the open licences **and** under a commercial licence, which funds the
project. Without it we cannot accept code.

---

# Як долучитися

Спершу — issue: помилка (версія прошивки, що робили, що сталося, журнал), ідея чи новий застосунок
(обговоримо до коду), зміни плати (фото або знімок KiCad). Pull request приймаємо вибірково: невеликі,
зрозумілі зміни, у стилі сусіднього коду, перевірені на пристрої. Пам'яті в контролера дуже мало — див.
`docs/ARCHITECTURE.md`. Перед першим злиттям бот CLA Assistant попросить одним кліком підписати
[угоду контриб'ютора](CLA.md): авторство лишається за вами, а проєкт може поширювати внесок і під
відкритими ліцензіями, і під комерційною.
