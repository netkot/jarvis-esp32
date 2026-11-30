"""Speech-to-text: GigaAM v3 (по умолчанию) или faster-whisper.

Провайдер выбирается в конфиге (stt.provider). Оба дают единый интерфейс
transcribe(audio) -> (текст, секунды), поэтому main.py/server.py не меняются.

GigaAM v3 (Сбер, MIT) на русском ошибается в разы реже Whisper при той же
скорости — см. bench/stt/ (WER на своих записях с C920: 1.3% против 40% у small).
"""

import glob
import os
import site
import time

import numpy as np

SAMPLE_RATE = 16000


def _enable_cuda_dlls():
    """Прокинуть CUDA-DLL из pip-пакетов nvidia-* в PATH.

    На Windows ctranslate2 грузит cublas/cudnn обычным LoadLibrary, который
    не видит add_dll_directory — поэтому добавляем папки именно в PATH.
    """
    bases: list[str] = []
    for sp in site.getsitepackages() + [site.getusersitepackages()]:
        bases += glob.glob(os.path.join(sp, "nvidia", "*", "bin"))
    if bases:
        os.environ["PATH"] = os.pathsep.join(bases) + os.pathsep + os.environ["PATH"]
        for b in bases:
            try:
                os.add_dll_directory(b)
            except (OSError, AttributeError):
                pass


class WhisperProvider:
    """faster-whisper (CTranslate2, GPU)."""

    def __init__(self, cfg: dict):
        if cfg.get("device") == "cuda":
            _enable_cuda_dlls()
        # импорт после настройки PATH — иначе DLL не подхватятся
        from faster_whisper import WhisperModel

        self.language = cfg.get("language", "ru")
        self.beam_size = int(cfg.get("beam_size", 1))
        print(f"[STT] загрузка whisper '{cfg['model']}' на {cfg['device']}...")
        self.model = WhisperModel(
            cfg["model"], device=cfg["device"], compute_type=cfg["compute_type"]
        )

    def transcribe(self, audio: np.ndarray) -> str:
        segments, _ = self.model.transcribe(
            audio, language=self.language, beam_size=self.beam_size
        )
        return " ".join(seg.text.strip() for seg in segments).strip()


class GigaAMProvider:
    """GigaAM v3 через transformers, веса с HuggingFace (ai-sage/GigaAM-v3).

    Официальный пакет gigaam качает веса с CDN Сбера, который отсюда не
    отвечает, — поэтому HF. После первой закачки работает офлайн из кэша HF.
    """

    REPO = "ai-sage/GigaAM-v3"
    # штатный transcribe принимает до 25 с; длиннее — режем на куски
    MAX_CHUNK = 25 * SAMPLE_RATE

    def __init__(self, cfg: dict):
        import torch
        from transformers import AutoModel, dynamic_module_utils as dmu

        self.torch = torch
        self.device = cfg.get("device", "cuda")
        # modeling_gigaam.py упоминает pyannote (только для transcribe_longform),
        # и transformers без него отказывается грузить модуль — нам он не нужен
        dmu.check_imports = dmu.get_relative_imports

        revision = cfg.get("model", "e2e_rnnt")
        print(f"[STT] загрузка GigaAM-v3 '{revision}' на {self.device}...")
        model = AutoModel.from_pretrained(self.REPO, revision=revision,
                                          trust_remote_code=True)
        self.model = model.model.to(self.device).eval()  # GigaAMASR
        self.transcribe(np.zeros(SAMPLE_RATE, dtype=np.float32))  # прогрев CUDA

    def _chunk(self, audio: np.ndarray) -> str:
        torch = self.torch
        # то же, что GigaAMASR.transcribe, но из массива, а не из файла через ffmpeg
        wav = torch.from_numpy(audio).to(self.device).unsqueeze(0)
        length = torch.full([1], wav.shape[-1], device=self.device)
        enc, enc_len = self.model.forward(wav, length)
        return self.model.decoding.decode(self.model.head, enc, enc_len)[0]

    @staticmethod
    def _cut_point(audio: np.ndarray, end: int) -> int:
        """Самое тихое место (окно 100 мс) в последних 5 с перед end — чтобы
        не резать слово пополам."""
        win = SAMPLE_RATE // 10
        start = end - 5 * SAMPLE_RATE
        frames = audio[start:end][: (end - start) // win * win].reshape(-1, win)
        return start + int(np.argmin((frames ** 2).mean(axis=1))) * win + win // 2

    def transcribe(self, audio: np.ndarray) -> str:
        audio = np.ascontiguousarray(audio, dtype=np.float32)
        parts = []
        with self.torch.inference_mode():
            while len(audio) > self.MAX_CHUNK:
                cut = self._cut_point(audio, self.MAX_CHUNK)
                parts.append(self._chunk(audio[:cut]))
                audio = audio[cut:]
            parts.append(self._chunk(audio))
        return " ".join(p.strip() for p in parts if p.strip())


_PROVIDERS = {"gigaam": GigaAMProvider, "whisper": WhisperProvider}


class Stt:
    def __init__(self, cfg: dict):
        name = cfg.get("provider", "gigaam")
        if name not in _PROVIDERS:
            raise ValueError(f"Неизвестный stt.provider: {name} (есть: {list(_PROVIDERS)})")
        t = time.time()
        self.provider = _PROVIDERS[name](cfg.get(name) or {})
        print(f"[STT] готово за {time.time() - t:.1f}с")

    def transcribe(self, audio: np.ndarray) -> tuple[str, float]:
        """audio: float32 mono @16кГц. Возвращает (текст, длительность_сек)."""
        if audio.size == 0:
            return "", 0.0
        t = time.time()
        text = self.provider.transcribe(audio)
        return text, time.time() - t
