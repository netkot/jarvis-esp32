// Minimal WebSocket client (RFC 6455) over a NetworkClient: ws:// to the server, wss://
// to the cloud by passing a NetworkClientSecure. The receive buffer lives in PSRAM because
// Realtime API deltas reach ~26 KB, beyond the WebSockets library limit
// (see firmware/ARCHITECTURE.md, finding 1).
#pragma once
#include <Arduino.h>
#include <NetworkClient.h>

class WsClient {
public:
  enum : uint8_t { CONT = 0x0, TEXT = 0x1, BINARY = 0x2, CLOSE = 0x8, PING = 0x9, PONG = 0xA };
  using Handler = void (*)(uint8_t opcode, const uint8_t *data, size_t len);

  explicit WsClient(NetworkClient &c) : net(c) {}
  bool begin(size_t maxMessage = 64 * 1024);
  // headers: extra request header lines, each ending in CRLF (e.g. Authorization), or nullptr
  bool connect(const char *host, uint16_t port, const char *path, uint32_t timeoutMs,
               const char *headers = nullptr);
  void close();
  bool connected() { return net.connected(); }
  // ms since anything (data, ping, pong) last arrived: a server that died without a
  // FIN/RST leaves the TCP socket "connected" forever, so liveness is checked by time.
  uint32_t idleMs() const { return millis() - lastRx; }
  // One message from up to two parts (e.g. 1-byte type + payload), sent without copying.
  bool send(uint8_t opcode, const uint8_t *a, size_t alen, const uint8_t *b = nullptr, size_t blen = 0);
  // Handles every frame that has arrived; data messages go to onMessage.
  void poll(Handler onMessage);

private:
  bool readFrame(Handler onMessage);
  bool readExact(uint8_t *dst, size_t n, uint32_t timeoutMs);
  bool writeMasked(const uint8_t *p, size_t n, const uint8_t mask[4], size_t &pos);

  NetworkClient &net;
  uint8_t *rx = nullptr;
  size_t rxCap = 0, rxLen = 0;
  uint8_t rxOp = 0;
  uint32_t lastRx = 0;
  bool closedByPeer = false;                   // the reason for the close is logged already
};
