"""Захват микрофона (push-to-talk по Enter) и потоковое воспроизведение PCM."""

import queue
import sys
import threading
import time

import numpy as np
import sounddevice as sd


def resolve_input_device(name: str | None) -> int | None:
    """Индекс устройства ввода по подстроке имени (None = по умолчанию)."""
    if not name:
        return None
    for i, d in enumerate(sd.query_devices()):
        if name in d["name"] and d["max_input_channels"] > 0:
            return i
    raise ValueError(f"Устройство ввода с именем ~'{name}' не найдено")


def record_until_enter(sample_rate: int, device: int | None = None) -> np.ndarray:
    """Ждёт Enter, пишет с микрофона до следующего Enter.

    Возвращает float32 mono в диапазоне [-1, 1] на частоте sample_rate.
    Эмулирует будущую кнопку push-to-talk на терминале ESP32.
    """
    if device is not None:
        print(f"[mic] {sd.query_devices(device)['name']}")
    input("\n[Enter] — начать говорить...")
    frames: list[np.ndarray] = []

    def callback(indata, _frames, _time, status):
        if status:
            print(status, file=sys.stderr)
        frames.append(indata.copy())

    stream = sd.InputStream(
        samplerate=sample_rate,
        channels=1,
        dtype="float32",
        device=device,
        callback=callback,
    )
    with stream:
        print("🔴 запись... [Enter] — закончить.")
        input()
    if not frames:
        return np.zeros(0, dtype=np.float32)
    return np.concatenate(frames, axis=0).reshape(-1)


class Player:
    """Постоянный выходной поток. Принимает int16-байты PCM и проигрывает их.

    Воспроизведение идёт в фоновом потоке через блокирующий stream.write,
    что само по себе даёт backpressure. Помечает время первого реального звука.
    """

    def __init__(self, sample_rate: int):
        self.sample_rate = sample_rate
        self._q: "queue.Queue[bytes | None]" = queue.Queue()
        self._leftover = b""
        self.first_audio_time: float | None = None
        self.last_audio_time: float | None = None
        self._stream = sd.OutputStream(
            samplerate=sample_rate, channels=1, dtype="int16"
        )
        self._stream.start()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def _run(self):
        while True:
            data = self._q.get()
            if data is None:
                break
            buf = self._leftover + data
            # int16 = 2 байта; держим «хвост» нечётной длины до следующего чанка
            n = len(buf) - (len(buf) % 2)
            self._leftover = buf[n:]
            if n == 0:
                continue
            arr = np.frombuffer(buf[:n], dtype=np.int16)
            now = time.time()
            if self.first_audio_time is None:
                self.first_audio_time = now
            self.last_audio_time = now
            self._stream.write(arr)

    def feed(self, data: bytes):
        if data:
            self._q.put(data)

    def reset_turn(self):
        """Сбросить тайминги перед новой репликой."""
        self.first_audio_time = None
        self.last_audio_time = None

    def idle_seconds(self) -> float:
        """Сколько секунд не приходило новых байтов (для детекта конца ответа)."""
        if self.last_audio_time is None:
            return 0.0
        return time.time() - self.last_audio_time

    def queue_empty(self) -> bool:
        return self._q.empty()

    def close(self):
        self._q.put(None)
        self._thread.join(timeout=2)
        self._stream.stop()
        self._stream.close()
