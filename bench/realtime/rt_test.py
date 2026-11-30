"""Замер OpenAI Realtime API (речь → речь) на своих записях из bench/stt/data/mine.

Так работал бы терминал ESP32 без компьютера: звук фразы уходит прямо в облако,
ответ приходит звуком. Для каждой фразы:
  1-й звук — от конца фразы (commit) до первого аудио-чанка ответа;
  слышал   — как распознал вход отдельный транскрайбер (только для лога; модель
             слушает звук сама, это не обязательно то, что она «поняла»);
  ответ    — текст озвученного ответа.
Ответы сохраняются в out/<модель>/NNNN.wav — послушать русскую озвучку.

  python rt_test.py
  python rt_test.py --models gpt-realtime-2.1-mini --voice marin
"""

import argparse
import asyncio
import base64
import json
import statistics
import sys
import time
import wave
from pathlib import Path

import numpy as np
import websockets
import yaml
from scipy.signal import resample_poly

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "prototype"))
from llm import _api_key  # noqa: E402

DATA = ROOT / "bench" / "stt" / "data" / "mine"
OUT = Path(__file__).parent / "out"
URL = "wss://api.openai.com/v1/realtime?model={model}"
RATE = 24000  # Realtime API: PCM16 24 кГц моно


def load_pcm24(path: Path) -> bytes:
    with wave.open(str(path), "rb") as w:
        pcm16k = np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16)
    pcm = resample_poly(pcm16k.astype(np.float32), 3, 2)  # 16к → 24к
    return np.clip(pcm, -32768, 32767).astype(np.int16).tobytes()


def save_wav(path: Path, pcm: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(pcm)


async def one(model: str, key: str, instructions: str, voice: str,
              pcm: bytes) -> dict:
    t0 = time.perf_counter()
    async with websockets.connect(URL.format(model=model), max_size=None,
                                  additional_headers={"Authorization": f"Bearer {key}"}) as ws:
        t_conn = time.perf_counter() - t0
        await ws.send(json.dumps({"type": "session.update", "session": {
            "type": "realtime",
            "instructions": instructions,
            "output_modalities": ["audio"],
            "audio": {
                "input": {"format": {"type": "audio/pcm", "rate": RATE},
                          "turn_detection": None,  # конец фразы задаём сами (как PTT)
                          "transcription": {"model": "gpt-4o-mini-transcribe",
                                            "language": "ru"}},
                "output": {"format": {"type": "audio/pcm", "rate": RATE},
                           "voice": voice},
            },
        }}))
        # звук отправляем целиком заранее: терминал стримит его, пока человек говорит
        step = RATE * 2 // 5  # чанки по 200 мс
        for i in range(0, len(pcm), step):
            await ws.send(json.dumps({"type": "input_audio_buffer.append",
                                      "audio": base64.b64encode(pcm[i:i + step]).decode()}))
        t_end = time.perf_counter()  # «отпустил кнопку»
        await ws.send(json.dumps({"type": "input_audio_buffer.commit"}))
        await ws.send(json.dumps({"type": "response.create"}))

        res = {"conn": t_conn, "first": None, "heard": "", "reply": "", "audio": b"",
               "usage": None}
        heard_done = False
        resp_done = False
        while not (resp_done and heard_done):
            try:
                ev = json.loads(await asyncio.wait_for(ws.recv(), timeout=30))
            except asyncio.TimeoutError:
                break  # транскрипт входа мог не прийти — не ждём вечно
            t = ev["type"]
            if t in ("response.output_audio.delta", "response.audio.delta"):
                if res["first"] is None:
                    res["first"] = time.perf_counter() - t_end
                res["audio"] += base64.b64decode(ev["delta"])
            elif t in ("response.output_audio_transcript.delta",
                       "response.audio_transcript.delta"):
                res["reply"] += ev["delta"]
            elif t == "conversation.item.input_audio_transcription.completed":
                res["heard"] = ev.get("transcript", "").strip()
                heard_done = True
            elif t == "conversation.item.input_audio_transcription.failed":
                heard_done = True
            elif t == "response.done":
                resp_done = True
                res["usage"] = ev.get("response", {}).get("usage")
                status = ev.get("response", {}).get("status")
                if status != "completed":
                    res["reply"] += f" [status={status}: {ev['response'].get('status_details')}]"
            elif t == "error":
                raise RuntimeError(ev["error"].get("message"))
        res["total"] = time.perf_counter() - t_end
        return res


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--models", nargs="+",
                    default=["gpt-realtime-2.1-mini", "gpt-realtime-2.1"])
    ap.add_argument("--voice", default="marin")
    args = ap.parse_args()

    cfg = yaml.safe_load((ROOT / "prototype" / "config.yaml").read_text(encoding="utf-8"))
    instructions = cfg["llm"]["system"]
    key = _api_key("OPENAI_API_KEY")
    refs = [l.split("\t", 1) for l in (DATA / "refs.tsv").read_text(encoding="utf-8").splitlines() if l]

    summary = []
    for model in args.models:
        print(f"\n=== {model} (голос {args.voice})")
        firsts, usages = [], []
        for name, ref in refs:
            try:
                r = await one(model, key, instructions, args.voice, load_pcm24(DATA / name))
            except Exception as e:
                print(f"  {name}: ошибка: {e}")
                continue
            save_wav(OUT / model / name, r["audio"])
            if r["first"] is not None:
                firsts.append(r["first"])
            if r["usage"]:
                usages.append(r["usage"])
            fs = f"{r['first'] * 1000:5.0f}" if r["first"] is not None else "    —"
            print(f"  {name} 1-й звук {fs} мс (соедин. {r['conn'] * 1000:.0f})\n"
                  f"     сказано: {ref}\n     слышал:  {r['heard']}\n     ответ:   {r['reply'].strip()}")
        if firsts:
            summary.append((model, firsts, usages))

    print("\n" + "=" * 70)
    for model, firsts, usages in summary:
        srt = sorted(firsts)
        p90 = srt[max(0, int(round(0.9 * len(srt))) - 1)]
        print(f"{model:24s} 1-й звук медиана {statistics.median(firsts) * 1000:.0f} мс, "
              f"p90 {p90 * 1000:.0f} мс, мин {srt[0] * 1000:.0f}, макс {srt[-1] * 1000:.0f}")
        if usages:
            # usage: input/output_token_details с audio_tokens/text_tokens — для оценки цены
            keys = ("input_tokens", "output_tokens")
            avg = {k: statistics.mean(u.get(k, 0) for u in usages) for k in keys}
            det = usages[0].get("input_token_details"), usages[0].get("output_token_details")
            print(f"{'':24s} токенов на реплику в среднем: вход {avg['input_tokens']:.0f}, "
                  f"выход {avg['output_tokens']:.0f}; пример деталей: {det}")


if __name__ == "__main__":
    asyncio.run(main())
