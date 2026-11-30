"""Silero TTS v5 (models/silero/v5_cis_base.pt, MIT) — синтез в процессе, на CPU.

~50 мс на предложение (RTF ~0.01) против ~0.5 с у Piper, которому на каждую
реплику нужен новый процесс и загрузка голоса. Ударения и «ё» ставит сам.

Silero молча выбрасывает цифры и латиницу, поэтому текст сначала проходит
textnorm.for_silero(). Официальный сервер models.silero.ai отсюда недоступен
(пускает не из всех стран) — файл модели скачан вручную через VPN.
"""

import threading
import time

import numpy as np

from textnorm import for_silero


class SileroVoice:
    """Одна загруженная модель; потокобезопасна (синтез под локом)."""

    def __init__(self, cfg: dict):
        import torch

        self.speaker = cfg.get("speaker", "ru_roman")
        self.sample_rate = int(cfg.get("sample_rate", 24000))
        device = cfg.get("device", "cpu")
        torch.set_num_threads(int(cfg.get("threads", 4)))
        t = time.time()
        print(f"[TTS] загрузка Silero '{self.speaker}' на {device}...")
        self.model = torch.package.PackageImporter(cfg["model"]).load_pickle("tts_models", "model")
        self.model.to(torch.device(device))
        if self.speaker not in self.model.speakers:
            raise ValueError(f"Нет голоса {self.speaker} в Silero (есть: {self.model.speakers})")
        self._lock = threading.Lock()
        self.synth("Привет.")  # прогрев: первый вызов ~1 с (TorchScript), дальше ~50 мс
        print(f"[TTS] silero @ {self.sample_rate} Гц, готово за {time.time() - t:.1f}с")

    def synth(self, sentence: str) -> bytes:
        """Предложение → PCM int16 моно. Пустая строка, если озвучивать нечего."""
        text = for_silero(sentence)
        if not any(ch.isalpha() for ch in text):
            return b""
        with self._lock:
            try:
                audio = self.model.apply_tts(text=text, speaker=self.speaker,
                                             sample_rate=self.sample_rate)
            except ValueError:  # после внутренней очистки Silero не осталось символов
                return b""
        pcm = np.clip(audio.numpy(), -1, 1) * 32767
        return pcm.astype(np.int16).tobytes()
