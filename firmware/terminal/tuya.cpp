#include "tuya.h"
#include <NetworkClient.h>
#include <esp_random.h>
#include <mbedtls/aes.h>
#include <mbedtls/md.h>
#include <string.h>
#include <time.h>
#include "settings.h"

// Tuya local protocol 3.4 (tinytuya core/XenonDevice.py, message_helper.py). A frame:
//   55AA prefix, seqno, cmd, length (of the rest) | [retcode, device -> us only] | payload,
//   AES-128-ECB with PKCS#7 padding | HMAC-SHA256 of everything before it | 0000AA55 suffix.
// A connection begins with a session key: we send a random nonce (cmd 3), the relay answers
// with its own nonce and the HMAC of ours (cmd 4), we send the HMAC of its nonce (cmd 5); the
// key is then AES(local key, our nonce XOR its nonce). Both use the local key until then.
// One connection per command: the relay drops idle ones, and a command is rare.

namespace {

const uint16_t PORT = 6668;
const uint32_t CONNECT_MS = 2000, REPLY_MS = 2000;
const uint32_t PREFIX = 0x000055AA, SUFFIX = 0x0000AA55;
enum : uint32_t { NEG_START = 3, NEG_RESP = 4, NEG_FINISH = 5, STATUS = 8, CONTROL_NEW = 13, DP_QUERY_NEW = 16 };
const size_t MAX_FRAME = 1024;


struct Session {
  NetworkClient tcp;
  uint8_t key[16];                           // the local key, then the session key
  uint32_t seq = 1;
};

void put32(uint8_t *p, uint32_t v) {
  p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

void hmac(const uint8_t *key, const uint8_t *data, size_t len, uint8_t out[32]) {
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, 16, data, len, out);
}

// ECB over whole blocks, in place
void aes(const uint8_t *key, uint8_t *data, size_t len, bool encrypt) {
  mbedtls_aes_context c;
  mbedtls_aes_init(&c);
  if (encrypt) mbedtls_aes_setkey_enc(&c, key, 128);
  else mbedtls_aes_setkey_dec(&c, key, 128);
  for (size_t i = 0; i + 16 <= len; i += 16)
    mbedtls_aes_crypt_ecb(&c, encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, data + i, data + i);
  mbedtls_aes_free(&c);
}

bool send(Session &s, uint32_t cmd, const uint8_t *payload, size_t len) {
  static uint8_t f[MAX_FRAME];
  size_t enc = (len / 16 + 1) * 16;          // PKCS#7 always adds 1..16 bytes
  if (16 + enc + 36 > sizeof(f)) return false;
  put32(f, PREFIX);
  put32(f + 4, s.seq++);
  put32(f + 8, cmd);
  put32(f + 12, enc + 36);
  memcpy(f + 16, payload, len);
  memset(f + 16 + len, enc - len, enc - len);
  aes(s.key, f + 16, enc, true);
  hmac(s.key, f, 16 + enc, f + 16 + enc);
  put32(f + 16 + enc + 32, SUFFIX);
  return s.tcp.write(f, 16 + enc + 36) == 16 + enc + 36;
}

bool readFull(Session &s, uint8_t *p, size_t n, uint32_t until) {
  for (size_t got = 0; got < n;) {
    if ((int32_t)(millis() - until) > 0 || !s.tcp.connected() && !s.tcp.available()) return false;
    int r = s.tcp.read(p + got, n - got);
    if (r > 0) got += r;
    else delay(2);
  }
  return true;
}

// The next frame: its cmd and the decrypted payload (padding off) in out; false on timeout,
// a broken frame or a bad HMAC (wrong key).
bool receive(Session &s, uint32_t &cmd, uint8_t *out, size_t &outLen, String &err) {
  static uint8_t f[MAX_FRAME];
  uint32_t until = millis() + REPLY_MS;
  if (!readFull(s, f, 16, until)) return err = "нет ответа", false;
  err = "";
  uint32_t len = get32(f + 12);
  if (get32(f) != PREFIX || len < 36 || 16 + len > sizeof(f)) return err = "не тот ответ", false;
  if (!readFull(s, f + 16, len, until)) return err = "ответ оборван", false;
  cmd = get32(f + 8);
  uint8_t mac[32];
  hmac(s.key, f, 16 + len - 36, mac);
  if (memcmp(mac, f + 16 + len - 36, 32)) return err = "неверный ключ", false;
  size_t body = len - 36, off = 16;
  if (body % 16) {                           // a 4-byte return code before the encrypted part
    off += 4;
    body -= 4;
  }
  if (body % 16) return err = "не тот ответ", false;
  memcpy(out, f + off, body);
  aes(s.key, out, body, false);
  size_t pad = body ? out[body - 1] : 0;
  outLen = pad >= 1 && pad <= 16 && pad <= body ? body - pad : body;
  return true;
}

bool open(Session &s, String &err) {
  if (!Tuya::configured()) return err = "реле не настроено", false;
  memcpy(s.key, Settings::tuyaKey(), 16);
  if (!s.tcp.connect(Settings::tuyaIp(), PORT, CONNECT_MS)) return err = "реле не в сети", false;
  s.tcp.setNoDelay(true);
  uint8_t local[16], buf[MAX_FRAME];
  esp_fill_random(local, sizeof(local));
  if (!send(s, NEG_START, local, 16)) return err = "реле не в сети", false;
  uint32_t cmd;
  size_t n;
  if (!receive(s, cmd, buf, n, err)) return false;
  uint8_t mac[32];
  hmac(s.key, local, 16, mac);
  if (cmd != NEG_RESP || n < 48 || memcmp(buf + 16, mac, 32)) return err = "неверный ключ", false;
  uint8_t remote[16];
  memcpy(remote, buf, 16);
  hmac(s.key, remote, 16, mac);
  if (!send(s, NEG_FINISH, mac, 32)) return err = "реле не в сети", false;
  uint8_t session[16];
  for (int i = 0; i < 16; i++) session[i] = local[i] ^ remote[i];
  aes(s.key, session, 16, true);
  memcpy(s.key, session, 16);
  return true;
}

// dps "1" (the relay) in a status: 1 / 0, or -1 when not there
// (byte search: a report starts with the "3.4" header, zero bytes and all)
int relayIn(const uint8_t *p, size_t n) {
  const uint8_t *d = (const uint8_t *)memmem(p, n, "\"dps\"", 5);
  if (!d) return -1;
  const uint8_t *k = (const uint8_t *)memmem(d, p + n - d, "\"1\":", 4);
  if (!k) return -1;
  size_t rest = p + n - (k + 4);
  if (rest >= 4 && !memcmp(k + 4, "true", 4)) return 1;
  if (rest >= 5 && !memcmp(k + 4, "false", 5)) return 0;
  return -1;
}

// Sends cmd and waits for a status with the relay in it (the relay first acks a command with
// an empty frame of the same cmd, then reports the new state, cmd 8).
int exchange(uint32_t cmd, const char *json, int want, String &err) {
  Session s;
  if (!open(s, err)) return -1;
  uint8_t buf[MAX_FRAME];
  size_t n = strlen(json);
  if (cmd == CONTROL_NEW) {                  // commands carry a "3.4" + 12 zero bytes header
    memset(buf, 0, 15);
    memcpy(buf, "3.4", 3);
    memcpy(buf + 15, json, n);
    n += 15;
  } else memcpy(buf, json, n);
  if (!send(s, cmd, buf, n)) return err = "реле не в сети", -1;
  int st = -1;
  bool acked = false;
  uint32_t rcmd;
  while (receive(s, rcmd, buf, n, err)) {
    if (rcmd == cmd) acked = true;
    st = relayIn(buf, n);
    if (st >= 0 && (want < 0 || st == want)) break;
  }
  s.tcp.stop();
  // a relay already in that state may ack and report nothing
  if (want >= 0 && st != want && acked) return err = "", want;
  if (st < 0 && !err.length()) err = "нет ответа";
  return st;
}

}  // namespace

namespace Tuya {

bool configured() { return strlen(Settings::tuyaKey()) == 16 && *Settings::tuyaIp(); }

bool set(bool on, String &err) {
  char json[96];
  snprintf(json, sizeof(json), "{\"protocol\":5,\"t\":%lu,\"data\":{\"dps\":{\"1\":%s}}}",
           (unsigned long)time(nullptr), on ? "true" : "false");
  uint32_t t0 = millis();
  int st = exchange(CONTROL_NEW, json, on, err);
  Serial.printf("[tuya] light %s: %s in %u ms\n", on ? "on" : "off",
                st == on ? "done" : err.c_str(), (unsigned)(millis() - t0));
  return st == on;
}

int state(String &err) {
  uint32_t t0 = millis();
  int st = exchange(DP_QUERY_NEW, "{}", -1, err);
  Serial.printf("[tuya] light is %s, %u ms\n", st < 0 ? err.c_str() : st ? "on" : "off", (unsigned)(millis() - t0));
  return st;
}

}  // namespace Tuya
