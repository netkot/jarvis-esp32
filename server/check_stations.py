"""Проверка станций stations.json так, как их играет прошивка (music.cpp): HTTP/1.0, редиректы,
не плейлист и не страница, MP3 layer 3 (два заголовка подряд), данные идут не медленнее
реального времени. Каждое зеркало слушается DUR секунд, все параллельно.

  python check_stations.py          # 30 с на зеркало
  python check_stations.py 60
Мёртвые зеркала — убрать из urls (или заменить), потом firmware/tools/gen_stations.py.
"""
import json, socket, ssl, sys, time, urllib.parse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
DUR = float(sys.argv[1]) if len(sys.argv) > 1 else 30
BR = {1:[0,32,40,48,56,64,80,96,112,128,160,192,224,256,320], 2:[0,8,16,24,32,40,48,56,64,80,96,112,128,144,160]}
SR = {1:[44100,48000,32000], 2:[22050,24000,16000], 25:[11025,12000,8000]}
def hdr(b, i):
    if b[i] != 0xFF or (b[i+1] & 0xE0) != 0xE0: return None
    ver = (b[i+1] >> 3) & 3; lay = (b[i+1] >> 1) & 3
    if lay != 1 or ver == 1: return None
    v = {3:1, 2:2, 0:25}[ver]; bi = b[i+2] >> 4; si = (b[i+2] >> 2) & 3
    if bi in (0, 15) or si == 3: return None
    br = BR[1 if v == 1 else 2][bi] * 1000; sr = SR[v][si]; pad = (b[i+2] >> 1) & 1
    return (144 if v == 1 else 72) * br // sr + pad, br, sr
def mp3(buf):
    for i in range(len(buf) - 4):
        h = hdr(buf, i)
        if h and i + h[0] + 4 <= len(buf) and hdr(buf, i + h[0]): return h
    return None
def open_url(url, redirects=4):
    u = urllib.parse.urlsplit(url); sec = u.scheme == "https"
    port = u.port or (443 if sec else 80); path = (u.path or "/") + ("?" + u.query if u.query else "")
    s = socket.create_connection((u.hostname, port), timeout=5)
    if sec: s = ssl.create_default_context().wrap_socket(s, server_hostname=u.hostname)
    s.settimeout(5)
    s.sendall(f"GET {path} HTTP/1.0\r\nHost: {u.hostname}\r\nUser-Agent: Jarvis/1.0\r\nAccept: */*\r\nIcy-MetaData: 0\r\nConnection: close\r\n\r\n".encode())
    data = b""
    while b"\r\n\r\n" not in data:
        c = s.recv(4096)
        if not c: raise OSError("closed in headers")
        data += c
    head, body = data.split(b"\r\n\r\n", 1)
    lines = head.decode("latin1").split("\r\n"); code = int(lines[0].split()[1])
    h = {l.split(":",1)[0].lower(): l.split(":",1)[1].strip() for l in lines[1:] if ":" in l}
    if 300 <= code < 400 and "location" in h and redirects:
        s.close(); return open_url(urllib.parse.urljoin(url, h["location"]), redirects - 1)
    t = h.get("content-type", "").lower()
    if code != 200 or "mpegurl" in t or "scpls" in t or t.startswith("text/"): raise OSError(f"{code} {t}")
    return s, body, url
def probe(url):
    t0 = time.time()
    try:
        s, buf, final = open_url(url)
        topen = time.time() - t0
        total = len(buf); start = time.time(); info = None
        while time.time() - start < DUR:
            c = s.recv(16384)
            if not c: break
            total += len(c)
            if info is None and len(buf) < 300000:
                buf += c; info = mp3(buf)
        s.close()
        if info is None: info = mp3(buf)
        if not info: return {"ok": False, "err": "no mp3", "open": round(topen,2)}
        el = time.time() - start; need = info[1] / 8 * el
        return {"ok": total >= need * 0.95, "open": round(topen,2), "kbps": info[1]//1000, "sr": info[2], "speed": round(total/need,2), "final": final}
    except Exception as e:
        return {"ok": False, "err": str(e)[:60], "open": round(time.time()-t0,2)}

if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    stations = json.loads(Path(__file__).with_name("stations.json").read_text(encoding="utf-8"))["stations"]
    urls = [u for s in stations for u in s["urls"]]
    print(f"{len(stations)} станций, {len(urls)} зеркал, по {DUR:.0f} с...")
    with ThreadPoolExecutor(24) as ex:
        res = dict(zip(urls, ex.map(probe, urls)))
    dead = 0
    for s in stations:
        for u in s["urls"]:
            p = res[u]
            if p["ok"]:
                print(f"  ok  {s['name']:28} {p['kbps']}k {p['sr']} Гц, {p['speed']}x, открылась за {p['open']} с  {u}")
            else:
                print(f"  --  {s['name']:28} {p.get('err', 'медленнее реального времени')}  {u}")
        if not any(res[u]["ok"] for u in s["urls"]):
            dead += 1
            print(f"  !!  {s['name']}: не играет ни одно зеркало")
    print(f"Зеркал живо {sum(r['ok'] for r in res.values())}/{len(res)}, станций без звука: {dead}")
