"""Потоковый TTS прототипа: Silero (в процессе) или standalone Piper.

Провайдер — tts.provider в config.yaml. Оба отдают PCM в Player по мере синтеза,
поэтому звук начинает играть, как только готово первое предложение.

Silero: предложения синтезирует фоновый поток (~50 мс на предложение, CPU).
Piper запускается один раз с --output-raw: читает текст построчно из stdin
и пишет непрерывный поток 16-bit PCM в stdout. Фоновый поток гонит этот PCM
напрямую в Player, поэтому звук начинает играть, как только готово первое
предложение — не дожидаясь конца ответа LLM.
"""

import json
import os
import queue
import subprocess
import threading

from audio import Player


def _voice_sample_rate(voice_path: str, fallback: int) -> int:
    cfg_path = voice_path + ".json"
    try:
        with open(cfg_path, "r", encoding="utf-8") as f:
            return int(json.load(f)["audio"]["sample_rate"])
    except Exception:
        return fallback


class SileroSynth:
    """speak() ставит предложение в очередь; фоновый поток синтезирует и кормит Player."""

    def __init__(self, cfg: dict):
        from silero_tts import SileroVoice

        self.voice = SileroVoice(cfg)
        self.sample_rate = self.voice.sample_rate
        self.player = Player(self.sample_rate)
        self._q: "queue.Queue[str | None]" = queue.Queue()
        self._worker = threading.Thread(target=self._run, daemon=True)
        self._worker.start()

    def _run(self):
        while (sentence := self._q.get()) is not None:
            pcm = self.voice.synth(sentence)
            # кусками, как у piper: Player считает паузу от последнего куска,
            # и одно большое предложение выглядело бы как «реплика кончилась»
            for i in range(0, len(pcm), 4096):
                self.player.feed(pcm[i:i + 4096])
            self._q.task_done()

    def speak(self, sentence: str):
        self._q.put(sentence)

    def pending(self) -> bool:
        return self._q.unfinished_tasks > 0  # в очереди или синтезируется

    def close(self):
        self._q.put(None)
        self.player.close()


class PiperSynth:
    def __init__(self, cfg: dict):
        self.exe = cfg["piper_exe"]
        self.voice = cfg["voice"]
        self.sample_rate = _voice_sample_rate(
            self.voice, int(cfg.get("sample_rate_fallback", 22050))
        )
        if not os.path.exists(self.exe):
            raise FileNotFoundError(f"Не найден piper: {self.exe} (см. README)")
        if not os.path.exists(self.voice):
            raise FileNotFoundError(f"Не найден голос: {self.voice} (см. README)")

        self.player = Player(self.sample_rate)
        print(f"[TTS] piper @ {self.sample_rate} Гц")
        self._proc = subprocess.Popen(
            [self.exe, "-m", self.voice, "--output-raw"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
        )
        self._reader = threading.Thread(target=self._pump, daemon=True)
        self._reader.start()

    def _pump(self):
        """Непрерывно читает PCM из stdout piper и отдаёт в Player."""
        assert self._proc.stdout is not None
        while True:
            data = self._proc.stdout.read(4096)
            if not data:
                break
            self.player.feed(data)

    def speak(self, sentence: str):
        """Отправляет одно предложение на синтез (неблокирующе)."""
        assert self._proc.stdin is not None
        line = (sentence.strip() + "\n").encode("utf-8")
        self._proc.stdin.write(line)
        self._proc.stdin.flush()

    def pending(self) -> bool:
        return False  # граница реплики у piper определяется только по паузе в потоке

    def close(self):
        try:
            if self._proc.stdin:
                self._proc.stdin.close()
            self._proc.terminate()
        except Exception:
            pass
        self.player.close()


class Tts:
    """Фасад: выбирает провайдера по tts.provider (silero | piper)."""

    def __init__(self, cfg: dict):
        provider = cfg.get("provider", "piper")
        if provider == "silero":
            self.engine = SileroSynth(cfg["silero"])
        elif provider == "piper":
            self.engine = PiperSynth(cfg["piper"])
        else:
            raise ValueError(f"Неизвестный tts.provider: {provider}")
        self.player = self.engine.player
        self.sample_rate = self.engine.sample_rate

    def speak(self, sentence: str):
        """Отправляет одно предложение на синтез (неблокирующе)."""
        self.engine.speak(sentence)

    def begin_turn(self):
        self.player.reset_turn()

    def wait_turn_done(self, idle_threshold: float = 0.4, timeout: float = 60.0):
        """Блокирует, пока ответ не доозвучен (пауза в потоке + пустая очередь).

        Возвращает время первого звука (или None, если звука не было).
        """
        import time

        start = time.time()
        while time.time() - start < timeout:
            spoke = self.player.first_audio_time is not None
            if not spoke and isinstance(self.engine, SileroSynth) and not self.engine.pending():
                break  # Silero всё синтезировал, а звука нет (ответ без озвучиваемых букв)
            if (spoke and not self.engine.pending() and self.player.queue_empty()
                    and self.player.idle_seconds() > idle_threshold):
                break
            time.sleep(0.05)
        return self.player.first_audio_time

    def close(self):
        self.engine.close()
