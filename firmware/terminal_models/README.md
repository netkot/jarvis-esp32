# Модель ключевого слова для терминала

`srmodels_jarvis.bin` — модель WakeNet9 **«Jarvis»** (`wn9_jarvis_tts`) из
[espressif/esp-sr](https://github.com/espressif/esp-sr/tree/master/model/wakenet_model/wn9_jarvis_tts),
плюс **VADNet** (`vadnet1_medium`, детектор речи — по нему терминал понимает, что
вы договорили), взятый из `srmodels.bin` ядра arduino-esp32. Обе упакованы штатным
`model/pack_model.py` esp-sr в один файл (2026-10-25, 579 КБ, раздел — 1 МБ).
Библиотека WakeNet в ядре arduino-esp32 3.3.10 — esp-sr 2.4.6.

Модель лежит в отдельном разделе флеша `model` (`terminal/partitions.csv`, 0x610000) и
**заливается один раз** — обычная заливка скетча её не трогает:

```
python -m esptool --chip esp32s3 -p COM4 write-flash 0x610000 firmware/terminal_models/srmodels_jarvis.bin
```

Нет модели → терминал пишет в лог `[wake] no model...` и работает только по кнопке PTT.

Сменить слово: взять другую папку из `model/wakenet_model/` esp-sr (есть, например,
`wn9_sophia_tts`, `wn9_computer_tts`, `wn10_ru_privetesp`), упаковать
`python pack_model.py -m <папка_с_моделями> -o srmodels.bin` (в папке — wakenet и `vadnet1_medium`) и залить тем же адресом.
Модели `wn10_*` требуют проверки совместимости с esp-sr 2.4.6.
