"""Серверный TTS: озвучка одной реплики (turn) — Silero или Piper.

Оба класса реплики дают один интерфейс: feed(предложение) → sink(PCM-чанки),
finish() — дождаться, пока весь звук реплики ушёл в sink (→ TTS_END).

SileroTurn: модель одна на сервер (SileroVoice, загружена при старте), синтез
в потоке реплики, ~50 мс на предложение на CPU.

PiperTurn: один процесс Piper на реплику.

В отличие от прототипа (persistent + детект паузы), здесь на каждую реплику
поднимаем piper и по окончании закрываем stdin → piper доозвучивает очередь
и закрывает stdout (EOF). Это даёт чистую границу ответа → TTS_END без эвристик.
Загрузка голоса ~0.3с прячется за TTFT модели, т.к. процесс стартует сразу.
"""

import json
import queue
import subprocess
import threading
from collections.abc import Callable


def voice_sample_rate(voice_path: str, fallback: int = 22050) -> int:
    try:
        with open(voice_path + ".json", "r", encoding="utf-8") as f:
            return int(json.load(f)["audio"]["sample_rate"])
    except Exception:
        return fallback


_live_pipers: set[subprocess.Popen] = set()  # процессы piper текущих реплик — для close()
_live_lock = threading.Lock()


class PiperTurn:
    """Озвучка одной реплики. sink(bytes) вызывается на каждый PCM-чанк."""

    def __init__(self, exe: str, voice: str, sink: Callable[[bytes], None],
                 on_first_audio: Callable[[], None] | None = None):
        self._sink = sink
        self._on_first = on_first_audio
        self._first_sent = False
        self._proc = subprocess.Popen(
            [exe, "-m", voice, "--output-raw"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
        )
        with _live_lock:
            _live_pipers.add(self._proc)
        self._reader = threading.Thread(target=self._pump, daemon=True)
        self._reader.start()

    def _pump(self):
        assert self._proc.stdout is not None
        while True:
            data = self._proc.stdout.read(4096)
            if not data:
                break
            if not self._first_sent:
                self._first_sent = True
                if self._on_first:
                    self._on_first()
            self._sink(data)

    def feed(self, sentence: str):
        """Отдать предложение на синтез (неблокирующе)."""
        assert self._proc.stdin is not None
        self._proc.stdin.write((sentence.strip() + "\n").encode("utf-8"))
        self._proc.stdin.flush()

    def finish(self):
        """Закрыть ввод и дождаться, пока весь звук уйдёт в sink."""
        try:
            if self._proc.stdin:
                self._proc.stdin.close()
        except Exception:
            pass
        self._reader.join(timeout=60)
        self._proc.wait(timeout=5)
        with _live_lock:
            _live_pipers.discard(self._proc)


class SileroTurn:
    """Озвучка одной реплики общей моделью Silero. Интерфейс как у PiperTurn."""

    def __init__(self, voice, sink: Callable[[bytes], None],
                 on_first_audio: Callable[[], None] | None = None):
        self._voice = voice  # silero_tts.SileroVoice — общий на сервер, потокобезопасный
        self._sink = sink
        self._on_first = on_first_audio
        self._first_sent = False
        self._q: "queue.Queue[str | None]" = queue.Queue()
        self._worker = threading.Thread(target=self._run, daemon=True)
        self._worker.start()

    def _run(self):
        while (sentence := self._q.get()) is not None:
            pcm = self._voice.synth(sentence)
            if not pcm:
                continue
            if not self._first_sent:
                self._first_sent = True
                if self._on_first:
                    self._on_first()
            for i in range(0, len(pcm), 4096):  # чанки как у piper
                self._sink(pcm[i:i + 4096])

    def feed(self, sentence: str):
        """Отдать предложение на синтез (неблокирующе)."""
        self._q.put(sentence)

    def finish(self):
        """Дождаться, пока весь звук уйдёт в sink."""
        self._q.put(None)
        self._worker.join(timeout=60)


class TtsFactory:
    """По tts.provider создаёт озвучку реплики; tts_rate — частота PCM для терминала."""

    def __init__(self, cfg: dict):
        self.provider = cfg.get("provider", "piper")
        if self.provider == "silero":
            from silero_tts import SileroVoice  # из prototype/ (sys.path ставит server.py)
            self._voice = SileroVoice(cfg["silero"])
            self.tts_rate = self._voice.sample_rate
        elif self.provider == "piper":
            pc = cfg["piper"]
            self._exe, self._model = pc["piper_exe"], pc["voice"]
            self.tts_rate = voice_sample_rate(self._model, int(pc.get("sample_rate_fallback", 22050)))
            print(f"[TTS] piper @ {self.tts_rate} Гц")
        else:
            raise ValueError(f"Неизвестный tts.provider: {self.provider}")

    def turn(self, sink: Callable[[bytes], None], on_first_audio: Callable[[], None] | None = None):
        if self.provider == "silero":
            return SileroTurn(self._voice, sink, on_first_audio)
        return PiperTurn(self._exe, self._model, sink, on_first_audio)

    def close(self):
        """Выход сервера: убить недоговорившие процессы piper, отпустить модель Silero."""
        with _live_lock:
            procs = list(_live_pipers)
            _live_pipers.clear()
        for proc in procs:
            proc.kill()
        self._voice = None
