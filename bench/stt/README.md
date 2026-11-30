# Сравнение STT: Whisper vs GigaAM v3

Отдельный стенд, рабочий код Jarvis (`prototype/`, `server/`) не трогает.
Whisper вызывается через тот же `prototype/stt.py`, что и в Jarvis.

## Установка (поверх зависимостей prototype/)

```
pip install "transformers>=4.45,<5" hydra-core omegaconf sentencepiece jiwer num2words
```

Нужен уже стоящий torch с CUDA. Веса GigaAM берутся с HuggingFace
(`ai-sage/GigaAM-v3`): официальный `gigaam.load_model` качает с CDN Сбера,
который с этой машины не отвечает. После первой закачки всё работает офлайн.

## Запуск

```
set PYTHONIOENCODING=utf-8
python fetch_data.py     # по 100 фраз: golos (Сбер, команды ассистенту) + sova (бытовые устройства)
python record.py         # опционально: 15 своих фраз с микрофона из config.yaml -> data/mine
python compare.py        # WER / мс на фразу / VRAM по всем наборам
python compare.py --models whisper:small gigaam:e2e_rnnt --show 10
```

Набор `golos` — данные Сбера, на них обучался GigaAM, поэтому там его результат
завышен. Честнее смотреть на `sova` и особенно на `mine`.

Модели GigaAM: `e2e_rnnt` / `e2e_ctc` — с пунктуацией и цифрами (как удобно для LLM),
`rnnt` / `ctc` — нижний регистр без пунктуации, числа словами.
