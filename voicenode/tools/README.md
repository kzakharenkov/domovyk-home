# voicenode tools (console over USB)

> Українською: [README.uk.md](README.uk.md)

Run them with ESP-IDF's Python — it has pyserial:
`%USERPROFILE%\.espressif\python_env\idf5.5_py3.13_env\Scripts\python.exe`. The port (`COM6`) is set in the
scripts — change it to yours. For Cyrillic in the output set `PYTHONIOENCODING=utf-8`.

| Script | What it does |
|---|---|
| `vn.py <sec> [command …]` | Send console commands and listen to the log for N seconds (without resetting the board). The log is printed at the end — for background capture: `python vn.py 300 > log.txt`. |
| `ask.py <sec> "phrase" …` | Send a phrase straight to the AI (console `ask`, percent-encoded), without the microphone and Whisper. |
| `say.py <sec> "text" …` | Only speak the text (console `say`). |
| `recwav.py <sec> <out.wav>` | Record the microphone (`rec`) and build a WAV — recordings of the wake word for training, microphone checks. |
| `tts_wav.py "phrase" <out.wav>` | A controller sound in Klavdia's voice: the node speaks the phrase, the speech cache is read out over USB (~1 min), the recording → WAV 16 kHz (like `sd-template/audio/*.wav`). Needs Python with numpy/scipy. |
| `gen_font.py [--show "text"]` | The scrolling text font for the display (`main/font_ua.h`, Arial 13 px with Cyrillic; Python with Pillow). `--show` prints the text as characters. |
| `write_testpcm.py` | Write the reference recording into the `testpcm` partition (see `voicenode/README.md`). |

Wake word training is in `../training/` (`train_klavdia.py`, `stream_test.py`, `split_klavdia.py` — cutting a
recording into separate "Klavdia" samples, `fetch_false_wakes.py` — downloading false wakes from the node).

Note: when `ctrlActions` is enabled on the node, send only questions through `ask` — commands switch real
devices on the controller.
