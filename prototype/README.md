# Jarvis — Этап 0: PC-прототип

Полная голосовая цепочка на одном ПК, без железа:

```
микрофон → GigaAM (STT) → Ollama (LLM, стрим) → Silero (TTS, стрим) → колонки
```

Цель этапа — убедиться, что русская речь распознаётся, ответы осмысленны,
а **ощущаемая латентность** (от «договорил» до первого звука) приемлема.
Push-to-talk: `Enter` — старт записи, `Enter` — стоп.

## Требования
- Python 3.13, NVIDIA GPU (тест на RTX 4070 SUPER 12 ГБ)
- Ollama (установлен)

> ✅ **На этой машине всё уже установлено и проверено** (зависимости, CUDA-DLL,
> модель `qwen2.5:7b-instruct`, Piper + русский голос). Достаточно запустить
> `ollama serve` (если не запущен) и `python main.py`. Раздел ниже — на случай
> переустановки или нового ПК.

## Установка

### 1. Python-зависимости
```powershell
cd C:\Work\arduino\ESP32\jarvis\prototype
python -m venv .venv
.\.venv\Scripts\Activate.ps1
pip install -r requirements.txt
```

> **STT — GigaAM v3** (`stt.provider: gigaam`). Нужен torch с CUDA (ставится
> отдельно, см. `requirements.txt`). Веса (~1 ГБ) при первом запуске качаются с
> HuggingFace `ai-sage/GigaAM-v3`, дальше — офлайн из кэша. Официальный пакет
> `gigaam` не используем: он качает с CDN Сбера, который отсюда не отвечает.
> Whisper остаётся запасным: `stt.provider: whisper`.

> **CUDA для faster-whisper.** Библиотеки ставятся из pip (`nvidia-cublas-cu12`,
> `nvidia-cudnn-cu12`), а `stt.py` сам добавляет их в `PATH` при `device: cuda`.
> Если CUDA недоступна — переключи `stt.device: cpu` в `config.yaml`
> (Whisper `small` на CPU юзабелен, ~1–2 с на фразу).

> **Python 3.13.** Если для `ctranslate2`/`faster-whisper` нет колеса под 3.13 —
> используй Python 3.11/3.12 в venv. Об этом скажу при установке.

### 2. Модель LLM
```powershell
ollama serve            # в отдельном окне, если не запущен как служба
ollama pull qwen2.5:7b-instruct
```

### 3. Silero (TTS, по умолчанию)
Файл `v5_cis_base.pt` (~92 МБ, MIT) положить в `jarvis/models/silero/`.
Официальная ссылка: https://models.silero.ai/models/tts/ru/v5_cis_base.pt — сервер
отвечает не из всех стран, при таймауте качать через VPN. Голос — `tts.silero.speaker`
(29 русских: `ru_roman`, `ru_dmitriy`, `ru_ekaterina`...; послушать все — `bench/webui/`).

### 3а. Piper (TTS, запасной: `tts.provider: piper`) — отдельный бинарь, не из pip
1. Скачать релиз Piper для Windows:
   https://github.com/rhasspy/piper/releases (файл `piper_windows_amd64.zip`)
2. Распаковать в `jarvis/models/piper/` (чтобы был `models/piper/piper.exe`)
3. Скачать русский голос (2 файла — `.onnx` и `.onnx.json`):
   https://huggingface.co/rhasspy/piper-voices/tree/main/ru/ru_RU/dmitri/medium
   положить в `models/piper/` как `ru_RU-dmitri-medium.onnx(.json)`

Итоговая раскладка:
```
jarvis/
  models/silero/v5_cis_base.pt
  models/piper/piper.exe
  models/piper/ru_RU-dmitri-medium.onnx
  models/piper/ru_RU-dmitri-medium.onnx.json
  prototype/...
```

## Запуск
```powershell
cd prototype
python main.py
```
Скажи фразу между двумя `Enter`. В консоли увидишь распознанный текст,
ответ и тайминги латентности по этапам.

## Что мерим
- **STT done** — сколько ушло на распознавание
- **LLM 1-й токен** — time-to-first-token модели
- **1-й звук** — главный показатель: когда из колонок пошёл ответ

Если «1-й звук» в районе ~1 с — цель достигнута, двигаемся на Этап 1
(WebSocket-сервер). Файлы модульные (`stt/llm/tts/audio`), поэтому на сервере
переиспользуем их почти как есть.
