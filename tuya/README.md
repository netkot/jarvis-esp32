# Реле Tuya / Smart Life

Jarvis управляет реле по локальной сети через [tinytuya](https://github.com/jasonacox/tinytuya)
(`prototype/home.py`, настройка — `llm.home` в `prototype/config.yaml`). Облако Tuya нужно
только один раз — получить ключи.

Файлы здесь (секреты, не публиковать):
- `devices.json` — id, local_key, IP всех устройств аккаунта; его читает Jarvis;
- `tinytuya.json` — Access ID/Secret облачного проекта iot.tuya.com;
- `tuya-raw.json`, `snapshot.json` — сырые ответы мастера/сканера.

## Получить/обновить ключи

Нужно после пересопряжения устройства в Smart Life (ключ меняется) или для нового устройства.

1. iot.tuya.com → Cloud → проект (Data Center: Central Europe) → Devices → Link App Account
   (QR сканировать в Smart Life: «Я» → сканер справа вверху). Подписка IoT Core бесплатна,
   но истекает — продлевается там же.
2. Здесь: `python -m tinytuya wizard -yes` (берёт ключи из `tinytuya.json`, пишет `devices.json`).

Найти устройства в сети: `python -m tinytuya scan`.

## Добавить устройство голосом

В `prototype/config.yaml`, `llm.home.devices`: `names` — как называть (первое — в ответе,
«Включил <имя>.»), `id` — из `devices.json`. Реле — DPS `1` (true/false).
