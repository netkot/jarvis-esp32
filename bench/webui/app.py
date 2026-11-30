"""Веб-стенд Jarvis: прослушать все голоса TTS, сравнить STT (GigaAM / Whisper), диалог.

  python bench/webui/app.py          → http://127.0.0.1:8770

Только локально (127.0.0.1). Микрофон браузер пишет сам; сюда приходит PCM 16 кГц.
Модели грузятся лениво — при первом обращении (Whisper turbo ~2 с, GigaAM ~8 с).
При выходе (Ctrl+C) LLM выгружается из VRAM, процессы piper и локальный Ollama
убиваются, процесс завершается сразу — как в Jarvis.
"""

import base64
import glob
import io
import json
import os
import re
import subprocess
import sys
import threading
import time
import traceback
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

import numpy as np
import soundfile as sf
import yaml

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "prototype"))
from llm import Llm, kill_ollama, make_keeper  # noqa: E402
from stt import Stt  # noqa: E402
from textnorm import normalize  # noqa: E402

HOST, PORT = "127.0.0.1", 8770
CFG = yaml.safe_load((ROOT / "prototype" / "config.yaml").read_text(encoding="utf-8"))
PIPER_DIR = ROOT / "models" / "piper"
SILERO_PATH = ROOT / "models" / "silero" / "v5_cis_base.pt"
SILERO_RATE = 24000

STT_SPECS = {
    "gigaam": {"provider": "gigaam", "gigaam": {"model": "e2e_rnnt", "device": "cuda"}},
    "whisper-small": {"provider": "whisper", "whisper": {
        "model": "small", "device": "cuda", "compute_type": "float16", "language": "ru", "beam_size": 1}},
    "whisper-turbo": {"provider": "whisper", "whisper": {
        "model": "large-v3-turbo", "device": "cuda", "compute_type": "float16", "language": "ru", "beam_size": 1}},
}


class Models:
    """Ленивая загрузка; GPU-модели под одним локом — запросы сериализуются."""

    def __init__(self):
        self.gpu_lock = threading.Lock()
        self.stt: dict[str, Stt] = {}
        self.silero = None
        self.llm: Llm | None = None
        self.keeper = None

    def get_stt(self, name: str) -> tuple[Stt, float]:
        if name not in self.stt:
            t = time.perf_counter()
            self.stt[name] = Stt(STT_SPECS[name])
            return self.stt[name], time.perf_counter() - t
        return self.stt[name], 0.0

    def get_silero(self):
        if self.silero is None:
            import torch
            self.silero = torch.package.PackageImporter(str(SILERO_PATH)).load_pickle("tts_models", "model")
            # прогрев: первый apply_tts ~1 с (TorchScript), дальше ~50 мс
            self.silero.apply_tts(text="Привет.", speaker="ru_dmitriy", sample_rate=SILERO_RATE)
        return self.silero

    def get_llm(self) -> Llm:
        if self.llm is None:
            self.keeper = make_keeper(CFG["llm"])
            if self.keeper:
                self.keeper.start()
            self.llm = Llm(CFG["llm"])
        return self.llm


M = Models()


# --- TTS ---------------------------------------------------------------------

def voices() -> dict:
    silero = []
    if SILERO_PATH.exists():
        silero = sorted(s for s in M.get_silero().speakers if s.startswith("ru_"))
    piper = sorted(Path(p).name[len("ru_RU-"):-len("-medium.onnx")]
                   for p in glob.glob(str(PIPER_DIR / "ru_RU-*-medium.onnx")))
    return {"silero": silero, "piper": piper}


def _split(text: str) -> list[str]:
    # Silero не любит очень длинный текст за раз — синтезируем по предложениям
    parts = re.findall(r"[^.!?…]+[.!?…]*", text)
    return [p.strip() for p in parts if p.strip()] or [text]


_pipers: set[subprocess.Popen] = set()  # piper идущих запросов — убить при выходе
_pipers_lock = threading.Lock()


def synth(engine: str, voice: str, text: str, norm: bool) -> tuple[np.ndarray, int, float, str]:
    """→ (звук float32, частота, мс синтеза, текст после нормализации)."""
    spoken = normalize(text) if norm else text
    t = time.perf_counter()
    if engine == "silero":
        m = M.get_silero()
        try:
            chunks = [m.apply_tts(text=s, speaker=voice, sample_rate=SILERO_RATE).numpy() for s in _split(spoken)]
        except ValueError:  # Silero молча вычищает «чужие» символы; если не осталось ничего — так
            raise ValueError("Silero: после очистки текста нечего озвучивать (латиница/цифры без нормализации?)")
        audio, sr = np.concatenate(chunks), SILERO_RATE
    elif engine == "piper":
        model = PIPER_DIR / f"ru_RU-{voice}-medium.onnx"
        sr = json.load(open(str(model) + ".json", encoding="utf-8"))["audio"]["sample_rate"]
        proc = subprocess.Popen([str(PIPER_DIR / "piper.exe"), "-m", str(model), "--output-raw"],
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        with _pipers_lock:
            _pipers.add(proc)
        try:
            out, err = proc.communicate(spoken.encode("utf-8"))
        finally:
            with _pipers_lock:
                _pipers.discard(proc)
        if proc.returncode:
            raise subprocess.CalledProcessError(proc.returncode, proc.args, out, err)
        audio = np.frombuffer(out, dtype=np.int16).astype(np.float32) / 32768
    else:
        raise ValueError(f"неизвестный движок {engine}")
    return audio.astype(np.float32), sr, (time.perf_counter() - t) * 1000, spoken


def wav_bytes(audio: np.ndarray, sr: int) -> bytes:
    buf = io.BytesIO()
    sf.write(buf, audio, sr, format="WAV", subtype="PCM_16")
    return buf.getvalue()


# --- STT ---------------------------------------------------------------------

def transcribe(names: list[str], pcm: bytes) -> list[dict]:
    audio = np.frombuffer(pcm, dtype=np.int16).astype(np.float32) / 32768
    res = []
    with M.gpu_lock:
        for name in names:
            stt, load = M.get_stt(name)
            text, dur = stt.transcribe(audio)
            res.append({"engine": name, "text": text, "ms": round(dur * 1000), "load_ms": round(load * 1000)})
    return res


# --- HTTP --------------------------------------------------------------------

class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):  # без шума в консоли на каждый запрос
        pass

    def _send(self, code: int, body: bytes, ctype: str, headers: dict | None = None):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def _json(self, obj, code: int = 200):
        self._send(code, json.dumps(obj, ensure_ascii=False).encode("utf-8"), "application/json; charset=utf-8")

    def _body(self) -> bytes:
        return self.rfile.read(int(self.headers.get("Content-Length", 0)))

    def do_GET(self):
        path = urlparse(self.path).path
        if path == "/":
            html = (Path(__file__).parent / "index.html").read_bytes()
            self._send(200, html, "text/html; charset=utf-8")
        elif path == "/api/voices":
            self._json(voices())
        else:
            self._send(404, b"not found", "text/plain")

    def do_POST(self):
        url = urlparse(self.path)
        q = {k: v[0] for k, v in parse_qs(url.query).items()}
        try:
            if url.path == "/api/tts":
                req = json.loads(self._body())
                audio, sr, ms, spoken = synth(req["engine"], req["voice"], req["text"], req.get("normalize", True))
                self._send(200, wav_bytes(audio, sr), "audio/wav", {
                    "X-Synth-Ms": f"{ms:.0f}", "X-Audio-Sec": f"{len(audio) / sr:.2f}",
                    "X-Spoken": base64.b64encode(spoken.encode("utf-8")).decode()})
            elif url.path == "/api/stt":
                self._json(transcribe(q.get("engines", "gigaam").split(","), self._body()))
            elif url.path == "/api/chat":
                self._json(chat(self._body(), q))
            elif url.path == "/api/chat/reset":
                if M.llm:
                    M.llm.messages = M.llm.messages[:1]
                self._json({"ok": True})
            else:
                self._send(404, b"not found", "text/plain")
        except Exception as e:
            traceback.print_exc()
            self._json({"error": f"{type(e).__name__}: {e}"}, 500)


def chat(pcm: bytes, q: dict) -> dict:
    """Полный цикл Jarvis: речь → STT → LLM → TTS."""
    stt_res = transcribe([q.get("stt", "gigaam")], pcm)[0]
    if not stt_res["text"]:
        return {"user": "", "reply": "", "stt": stt_res}
    llm = M.get_llm()
    t = time.perf_counter()
    first = None
    reply = ""
    for delta in llm.stream_reply(stt_res["text"]):
        first = first or time.perf_counter() - t
        reply += delta
    llm_ms = (time.perf_counter() - t) * 1000
    audio, sr, tts_ms, spoken = synth(q.get("engine", "silero"), q.get("voice", "ru_dmitriy"), reply,
                                      q.get("normalize", "1") == "1")
    return {"user": stt_res["text"], "reply": reply, "spoken": spoken, "stt": stt_res,
            "llm_first_ms": round((first or 0) * 1000), "llm_ms": round(llm_ms), "tts_ms": round(tts_ms),
            "model": CFG["llm"].get(CFG["llm"]["provider"], {}).get("model"),
            "audio": base64.b64encode(wav_bytes(audio, sr)).decode()}


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    srv = ThreadingHTTPServer((HOST, PORT), Handler)
    print(f"Веб-стенд Jarvis: http://{HOST}:{PORT}   (Ctrl+C — выход)")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        shutdown(srv)
        print("Остановлен.")


def shutdown(srv: ThreadingHTTPServer):
    """Ctrl+C: выгрузить всё из памяти и погасить процессы, ничего не дожидаясь."""
    srv.server_close()
    with _pipers_lock:
        procs = list(_pipers)
    for proc in procs:  # недоговорившие piper запросов
        proc.kill()
    if M.keeper:
        # keep_alive=0; если Ollama занят генерацией — не ждём, всё равно убьём ниже
        t = threading.Thread(target=M.keeper.stop, daemon=True)
        t.start()
        t.join(timeout=3)
    kill_ollama(CFG["llm"])


if __name__ == "__main__":
    os.chdir(ROOT / "prototype")  # пути piper/silero в конфиге относительно prototype/
    main()
    sys.stdout.flush()
    # Жёсткий выход: потоки запросов (STT/LLM/TTS) не держат процесс,
    # CUDA-контекст и модели Whisper/GigaAM/Silero освобождаются ОС сразу.
    os._exit(0)
