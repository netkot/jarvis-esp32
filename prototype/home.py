"""Умный дом: реле Tuya (Smart Life) по локальной сети через tinytuya.

Команда распознаётся по словам и выполняется до LLM — модель не вызывается, ответ
готовый («Включил свет.»). Так надёжнее и быстрее вызова функций (см. assistant_tools).
Распознаются только короткие реплики целиком: «включи свет», «погаси свет»,
«свет включён?», «горит ли свет» — «как включить свет в машине» уходит в LLM.

Ключи устройств — в tuya/devices.json (его пишет `python -m tinytuya wizard`,
см. tuya/README.md), в конфиге — голосовые имена и имя устройства в devices.json
(`device`, как в Smart Life) или его `id`:

  llm:
    home:
      devices_file: ../tuya/devices.json
      devices:
        - names: [свет]          # как называть голосом (именительный и др. формы)
          device: Switch 1
"""

import json
import re
import time
from pathlib import Path

import tinytuya

_ON = r"включи|включай|зажги|вруби"
_OFF = r"выключи|выключай|отключи|погаси|выруби"
_FILLER = re.compile(r"\b(?:джарвис|пожалуйста|а|ну|теперь|давай|тоже|обратно|снова)\b")
_CMD = re.compile(rf"^(?:(?P<on>{_ON})|(?P<off>{_OFF}))\s+(?P<dev>.+)$")
MAX_NAME_WORDS = 4      # «включи <до 4 слов>» с незнакомым именем → «Такого устройства нет.»
# «свет включён?», «горит ли свет», «включён ли свет», «свет горит»
_STATE = re.compile(r"^(?:(?P<dev1>.+?)\s+(?:включен|выключен|горит)(?:\s+ли)?"
                    r"|(?:включен|выключен|горит)\s+ли\s+(?P<dev2>.+))$")


def _norm(text: str) -> str:
    t = text.lower().replace("ё", "е")
    t = re.sub(r"[^\w\s-]", " ", t)
    t = _FILLER.sub(" ", t)
    return " ".join(t.split())


class Device:
    def __init__(self, names: list[str], info: dict):
        self.name = names[0]
        self.names = {_norm(n) for n in names}
        self.dev = tinytuya.OutletDevice(
            info["id"], info.get("ip") or "Auto", info["key"],
            version=float(info.get("version") or 3.4),
            connection_timeout=2, connection_retry_limit=2)

    def state(self) -> bool:
        s = self.dev.status()
        if "dps" not in s:
            raise RuntimeError(s.get("Error", s))
        return bool(s["dps"]["1"])

    def set(self, on: bool):
        s = self.dev.set_status(on, 1)
        if s and "Error" in s:
            raise RuntimeError(s["Error"])


class Home:
    def __init__(self, cfg: dict):
        # путь — относительно папки prototype (рядом с config.yaml), откуда бы ни запускали
        path = (Path(__file__).parent / cfg.get("devices_file", "../tuya/devices.json")).resolve()
        listed = json.loads(path.read_text(encoding="utf-8"))
        known = {d["id"]: d for d in listed} | {d.get("name"): d for d in listed if d.get("name")}
        self.devices = [Device(d["names"], known[d.get("device") or d["id"]]) for d in cfg.get("devices", [])]

    def _find(self, words: str) -> Device | None:
        for d in self.devices:
            if words in d.names:
                return d
        return None

    def has(self, name: str) -> bool:
        """Есть ли устройство с таким именем («включи свет» — дому, а не музыке)."""
        return self._find(_norm(name)) is not None

    def handle(self, user_text: str) -> str | None:
        """Ответ на команду умному дому или None, если это не команда."""
        t = _norm(user_text)
        m = _CMD.match(t)
        s = None if m else _STATE.match(t)
        d = self._find(m.group("dev") if m else (s.group("dev1") or s.group("dev2")) if s else "")
        if not d:
            # «выключи свет на кухне»: в LLM нельзя — она отвечала бы, будто выключила.
            # Длинное («включи свет и расскажи анекдот») — уже не команда, пусть решает LLM
            if m and len(m.group("dev").split()) <= MAX_NAME_WORDS:
                print(f"  🏠 нет устройства «{m.group('dev')}»")
                return "Такого устройства нет."
            return None
        t0 = time.time()
        try:
            if m:
                on = bool(m.group("on"))
                d.set(on)
                reply = f"{'Включил' if on else 'Выключил'} {d.name}."
            else:
                reply = f"{d.name.capitalize()} {'включён' if d.state() else 'выключен'}."
        except Exception as e:  # обесточено/нет Wi-Fi: честно сказать, а не делать вид
            print(f"  🏠 {d.name}: {type(e).__name__}: {e}")
            reply = f"{d.name.capitalize()} не отвечает."
        print(f"  🏠 [{(time.time() - t0) * 1000:.0f}мс] {reply}")
        return reply
