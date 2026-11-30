#include "ws_client.h"
#include <esp_random.h>
#include <mbedtls/base64.h>

bool WsClient::begin(size_t maxMessage) {
  rx = (uint8_t *)ps_malloc(maxMessage);
  rxCap = rx ? maxMessage : 0;
  return rx != nullptr;
}

bool WsClient::connect(const char *host, uint16_t port, const char *path, uint32_t timeoutMs,
                       const char *headers) {
  close();
  if (!net.connect(host, port, timeoutMs)) return false;
  net.setNoDelay(true);

  uint8_t key[16];
  esp_fill_random(key, sizeof(key));
  unsigned char keyB64[32];
  size_t keyLen = 0;
  mbedtls_base64_encode(keyB64, sizeof(keyB64) - 1, &keyLen, key, sizeof(key));
  keyB64[keyLen] = 0;
  char hostHdr[80];                            // the default port is left out of Host
  if (port == 80 || port == 443) snprintf(hostHdr, sizeof(hostHdr), "%s", host);
  else snprintf(hostHdr, sizeof(hostHdr), "%s:%u", host, port);
  net.printf("GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
             "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n%s\r\n",
             path, hostHdr, (const char *)keyB64, headers ? headers : "");

  // Status line, then headers up to the empty line. Sec-WebSocket-Accept is not
  // verified: the server is ours, and TLS guards the cloud link.
  String line, status;
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (!net.available()) {
      if (!net.connected()) break;
      delay(1);
      continue;
    }
    char c = net.read();
    if (c == '\r') continue;
    if (c != '\n') { line += c; continue; }
    if (status.isEmpty()) status = line;
    else if (line.isEmpty()) {
      if (status.startsWith("HTTP/1.1 101")) {
        lastRx = millis();
        return true;
      }
      break;
    }
    line = "";
  }
  Serial.printf("[ws] handshake failed: %s\n", status.c_str());
  net.stop();
  return false;
}

void WsClient::close() {
  if (net.connected()) net.stop();
  rxLen = 0;
}

bool WsClient::writeMasked(const uint8_t *p, size_t n, const uint8_t mask[4], size_t &pos) {
  uint8_t buf[1024];                           // one TLS record per write: not too small
  while (n) {
    size_t m = n < sizeof(buf) ? n : sizeof(buf);
    for (size_t i = 0; i < m; i++) buf[i] = p[i] ^ mask[(pos + i) & 3];
    if (net.write(buf, m) != m) return false;
    p += m;
    n -= m;
    pos += m;
  }
  return true;
}

bool WsClient::send(uint8_t opcode, const uint8_t *a, size_t alen, const uint8_t *b, size_t blen) {
  if (!net.connected()) return false;
  size_t n = alen + blen;
  uint8_t hdr[14];
  size_t h = 0;
  hdr[h++] = 0x80 | opcode;                    // FIN + opcode
  if (n < 126) {
    hdr[h++] = 0x80 | n;                       // client frames are always masked
  } else if (n < 65536) {
    hdr[h++] = 0x80 | 126;
    hdr[h++] = n >> 8;
    hdr[h++] = n;
  } else {
    hdr[h++] = 0x80 | 127;
    for (int i = 7; i >= 0; i--) hdr[h++] = (uint64_t)n >> (8 * i);
  }
  uint8_t mask[4];
  esp_fill_random(mask, sizeof(mask));
  memcpy(hdr + h, mask, 4);
  h += 4;
  if (net.write(hdr, h) != h) return false;
  size_t pos = 0;
  return writeMasked(a, alen, mask, pos) && writeMasked(b, blen, mask, pos);
}

bool WsClient::readExact(uint8_t *dst, size_t n, uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (n) {
    int avail = net.available();
    if (avail > 0) {
      int r = net.read(dst, (size_t)avail < n ? (size_t)avail : n);
      if (r > 0) {
        dst += r;
        n -= r;
        t0 = millis();
        continue;
      }
    }
    if (!net.connected() || millis() - t0 > timeoutMs) return false;
    delay(1);
  }
  return true;
}

// At most POLL_BUDGET_MS of frames per call: the cloud sends an answer's audio several times
// faster than it plays, and draining it all at once held the main loop (mic, button, VAD,
// barge-in) for seconds. The rest waits in the socket for the next call.
void WsClient::poll(Handler onMessage) {
  const uint32_t POLL_BUDGET_MS = 10;
  uint32_t t0 = millis();
  while (net.connected() && net.available() >= 2 && millis() - t0 < POLL_BUDGET_MS) {
    if (!readFrame(onMessage)) {               // closed by the peer / short read / oversize
      if (!closedByPeer) Serial.println("[ws] stream out of sync (short read), closing");
      closedByPeer = false;
      close();
      return;
    }
  }
}

bool WsClient::readFrame(Handler onMessage) {
  uint8_t h[2];
  if (!readExact(h, 2, 1000)) return false;
  lastRx = millis();
  bool fin = h[0] & 0x80;
  uint8_t op = h[0] & 0x0F;
  bool masked = h[1] & 0x80;
  uint64_t len = h[1] & 0x7F;
  if (len == 126) {
    uint8_t e[2];
    if (!readExact(e, 2, 1000)) return false;
    len = (uint16_t)(e[0] << 8 | e[1]);
  } else if (len == 127) {
    uint8_t e[8];
    if (!readExact(e, 8, 1000)) return false;
    len = 0;
    for (int i = 0; i < 8; i++) len = len << 8 | e[i];
  }
  uint8_t mk[4] = {0};
  if (masked && !readExact(mk, 4, 1000)) return false;

  if (op >= 0x8) {                             // control frame, payload <= 125
    uint8_t c[125];
    if (len > sizeof(c) || !readExact(c, len, 1000)) return false;
    if (op == PING) send(PONG, c, len);
    else if (op == CLOSE) {                    // status code, then the reason as text
      Serial.printf("[ws] closed by the peer: %u %.*s\n", len >= 2 ? (unsigned)(c[0] << 8 | c[1]) : 0,
                    len > 2 ? (int)len - 2 : 0, (const char *)c + 2);
      send(CLOSE, c, len < 2 ? len : 2);
      closedByPeer = true;
      return false;
    }
    return true;
  }

  if (op != CONT) {
    rxOp = op;
    rxLen = 0;
  }
  if (rxLen + len > rxCap) {
    Serial.printf("[ws] message over %u bytes, closing\n", (unsigned)rxCap);
    closedByPeer = true;                       // already logged
    return false;
  }
  // 5 s: the cloud link was seen to stall ~2 s in the middle of a 26 KB audio delta and recover
  if (!readExact(rx + rxLen, len, 5000)) {
    Serial.printf("[ws] frame of %u bytes cut short (op %u)\n", (unsigned)len, op);
    closedByPeer = true;
    return false;
  }
  if (masked)
    for (size_t i = 0; i < len; i++) rx[rxLen + i] ^= mk[i & 3];
  rxLen += len;
  if (fin) {
    onMessage(rxOp, rx, rxLen);
    rxLen = 0;
  }
  return true;
}
