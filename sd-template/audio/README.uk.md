# Звуки сповіщень (контролер → `audio/`)

> English: [README.md](README.md)

WAV 16 кГц, моно, 16 біт. Кожен файл — синтезований сигнал уваги, потім голосова фраза.

| Сигнал | Коли | Файли |
|---|---|---|
| три тони вниз, двічі | тривога | `NOTIFY_NO_MAINS`, `NOTIFY_UZO`, `NOTIFY_BAT_LOW`, `NOTIFY_BOILER_PRESSURE_LOW`, `NOTIFY_BOILER_TEMP_HIGH`, `NOTIFY_PUMP_OVERRUN` |
| три тони вгору | повернення в норму, завершено | `MAINS_RECOVER`, `AIRING_DONE`, `car_complete`, `charge_complete`, `BOOT` |
| м'який «дінь-дон» | подія | `NOTIFY_CAT`, `carhome` |

**Походження й ліцензія.** Голос — синтез мовлення Google Gemini (голос Клавдії, `voicenode/tools/tts_wav.py`);
сигнали — згенеровані кодом `tools/audio/make_sounds.py`. Набір поширюється під CC BY-SA 4.0, як і
решта медіа проєкту. Свої звуки: будь-який WAV 16 кГц моно з тим самим ім'ям файлу; новий файл можна
обрати для застосунку в полі «Звук тривоги» / «Звук нормалізації».

Перегенерувати (тексти фраз — у `tools/audio/make_sounds.py`):

```
python voicenode/tools/tts_wav.py "Увага! Зникла напруга в мережі." voice/NOTIFY_NO_MAINS.wav …
python tools/audio/make_sounds.py voice
```
