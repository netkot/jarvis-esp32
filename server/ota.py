"""Обновление прошивки терминалов по воздуху.

  python ota.py build      собрать firmware/terminal, зашифровать, подписать → firmware/ota/
  python ota.py status     что лежит в firmware/ota/

Дальше всё сам server.py: терминал при подключении называет свою версию (HELLO "fw"); если
в firmware/ota/ свежее, а терминал простаивает (нет музыки, реплики, ответа), сервер шлёт
кадр OTA {"version", "port", "path", "size", "iv", "hmac"}. Терминал качает образ по HTTP с
этого сервера (порт server.ota_port), проверяет подпись, расшифровывает и перезагружается в
него; не дошёл до сервера за 2 мин — загрузчик откатывает (ota.cpp).

Образ лежит и раздаётся только зашифрованным: в прошивке вкомпилирован OTA_KEY, и открытый
образ отдал бы ключ любому в сети, а с ним — право подписать свою прошивку.
  шифр:    AES-256-CTR, ключ SHA256(OTA_KEY + "|enc"), iv — случайный на каждую сборку
  подпись: HMAC-SHA256, ключ SHA256(OTA_KEY + "|mac"), от version + "\\n" + iv + шифротекст
Ключ OTA_KEY — один, в firmware/terminal/secrets.h (его же компилирует терминал).
Версия — FW_VERSION в firmware/terminal/config.h: поднять перед build, иначе не с чем сравнить.

  server:
    ota: auto        # auto — предлагать обновление; off — нет
    ota_port: 8766   # HTTP-раздача образов (только *.bin из firmware/ota/)
"""

import hashlib
import hmac
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

ROOT = Path(__file__).resolve().parent.parent
FW_SRC = ROOT / "firmware" / "terminal"
OTA_DIR = ROOT / "firmware" / "ota"
MANIFEST = OTA_DIR / "manifest.json"
CLI = Path(r"C:\Work\arduino\tools\arduino-cli.exe")
FQBN = "esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,CDCOnBoot=cdc"
MAX_TRIES = 3          # столько раз предлагать одну версию одному терминалу (откат → снова старая)
RETRY_S = 600          # между попытками


def key() -> bytes:
    m = re.search(r'#define\s+OTA_KEY\s+"([^"]+)"', (FW_SRC / "secrets.h").read_text(encoding="utf-8"))
    if not m:
        raise RuntimeError("нет OTA_KEY в firmware/terminal/secrets.h")
    return m.group(1).encode()


def source_version() -> str:
    m = re.search(r'FW_VERSION\[\]\s*=\s*"([^"]+)"', (FW_SRC / "config.h").read_text(encoding="utf-8"))
    return m.group(1)


def vtuple(v: str) -> tuple[int, ...]:
    """'terminal-0.12' → (0, 12): сравнение версий числами, а не строками."""
    return tuple(int(x) for x in re.findall(r"\d+", v))


def _subkey(purpose: str) -> bytes:
    return hashlib.sha256(key() + b"|" + purpose.encode()).digest()


def seal(version: str, image: bytes) -> tuple[bytes, bytes, str]:
    """(iv, шифротекст, подпись hex)."""
    iv = os.urandom(16)
    enc = Cipher(algorithms.AES(_subkey("enc")), modes.CTR(iv)).encryptor()
    data = enc.update(image) + enc.finalize()
    mac = hmac.new(_subkey("mac"), version.encode() + b"\n" + iv + data, hashlib.sha256).hexdigest()
    return iv, data, mac


def build() -> dict:
    version = source_version()
    old = latest()
    if old and vtuple(old["version"]) >= vtuple(version):
        print(f"⚠ в firmware/ota уже {old['version']}: подними FW_VERSION в config.h (сейчас {version}),"
              " иначе терминалы не обновятся")
    with tempfile.TemporaryDirectory() as out:
        print(f"сборка {version}…")
        r = subprocess.run([str(CLI), "compile", "--fqbn", FQBN, "--output-dir", out, str(FW_SRC)],
                           capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode:
            print(r.stdout[-3000:], r.stderr[-3000:])
            raise SystemExit("сборка не удалась")
        image = (Path(out) / "terminal.ino.bin").read_bytes()
    OTA_DIR.mkdir(parents=True, exist_ok=True)
    name = f"{version}.bin"
    iv, data, mac = seal(version, image)
    (OTA_DIR / name).write_bytes(data)
    m = {"version": version, "file": name, "size": len(data), "iv": iv.hex(), "hmac": mac,
         "built": time.strftime("%Y-%m-%d %H:%M:%S")}
    MANIFEST.write_text(json.dumps(m, ensure_ascii=False, indent=1), encoding="utf-8")
    for old_bin in OTA_DIR.glob("*.bin"):          # держим только текущий образ
        if old_bin.name != name:
            old_bin.unlink()
    print(f"готово: {name}, {len(data)} байт — терминалы обновятся, как только будут свободны")
    return m


_cache: tuple[float, dict | None] = (0.0, None)


def latest() -> dict | None:
    """Манифест firmware/ota (перечитывается, когда файл изменился)."""
    global _cache
    try:
        mt = MANIFEST.stat().st_mtime
    except FileNotFoundError:
        return None
    if mt != _cache[0]:
        try:
            m = json.loads(MANIFEST.read_text(encoding="utf-8"))
            _cache = (mt, m if (OTA_DIR / m["file"]).exists() else None)
        except (ValueError, KeyError):
            _cache = (mt, None)
    return _cache[1]


class Updater:
    """Кому и когда предложить обновление. Один на сервер (терминалы — по terminal_id)."""

    def __init__(self, srv_cfg: dict):
        self.enabled = str(srv_cfg.get("ota", "auto")).lower() != "off"
        self.port = int(srv_cfg.get("ota_port", 8766))
        self._tries: dict[str, tuple[str, int, float]] = {}   # id → (версия, попыток, когда)
        self._lock = threading.Lock()
        self._http: ThreadingHTTPServer | None = None

    def start(self):
        if not self.enabled:
            return
        try:
            key()
        except (RuntimeError, FileNotFoundError) as e:
            print(f"⚠ OTA выключен: {e}")
            self.enabled = False
            return
        OTA_DIR.mkdir(parents=True, exist_ok=True)
        handler = partial(_Files, directory=str(OTA_DIR))
        self._http = ThreadingHTTPServer(("0.0.0.0", self.port), handler)
        threading.Thread(target=self._http.serve_forever, daemon=True).start()
        m = latest()
        print(f"OTA: образы на :{self.port}, текущий {m['version'] if m else '— (python ota.py build)'}")

    def stop(self):
        if self._http:
            self._http.shutdown()

    def offer(self, terminal_id: str, fw: str) -> dict | None:
        """Кадр OTA для этого терминала или None (не нужно / уже пробовали / выключено)."""
        m = latest() if self.enabled else None
        if not m or not fw or vtuple(m["version"]) <= vtuple(fw):
            return None
        with self._lock:
            ver, n, at = self._tries.get(terminal_id, ("", 0, 0.0))
            if ver == m["version"] and (n >= MAX_TRIES or time.time() - at < RETRY_S):
                return None
            n = n + 1 if ver == m["version"] else 1
            self._tries[terminal_id] = (m["version"], n, time.time())
        if n > 1:
            print(f"  ⬆ '{terminal_id}' всё ещё на {fw}: попытка {n}/{MAX_TRIES} (откат или обрыв?)")
        return {"version": m["version"], "port": self.port, "path": "/" + m["file"],
                "size": m["size"], "iv": m["iv"], "hmac": m["hmac"]}


class _Files(SimpleHTTPRequestHandler):
    """Только *.bin из firmware/ota: без листинга каталогов и манифеста."""

    def do_GET(self):
        name = self.path.lstrip("/")
        if "/" in name or not name.endswith(".bin") or not (OTA_DIR / name).is_file():
            self.send_error(404)
            return
        print(f"  ⬆ {self.client_address[0]} качает {name}")
        super().do_GET()

    def do_HEAD(self):
        self.send_error(405)

    def list_directory(self, path):
        self.send_error(404)

    def log_message(self, fmt, *args):
        pass


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    cmd = sys.argv[1] if len(sys.argv) > 1 else "status"
    if cmd == "build":
        build()
    elif cmd == "status":
        m = latest()
        print(f"исходник: {source_version()}; в firmware/ota: " +
              (f"{m['version']} ({m['size']} байт, собран {m.get('built', '?')})" if m else "пусто"))
    else:
        raise SystemExit(__doc__)
