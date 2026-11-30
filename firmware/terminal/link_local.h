// LOCAL mode: the PC server (server/server.py) over ws://, binary frames of server/protocol.py.
#pragma once
#include <Arduino.h>

namespace LinkLocal {
bool begin(const char *terminalId);   // PSRAM buffers; the id goes into HELLO
bool connect();                       // blocks up to CONNECT_TIMEOUT_MS
bool connected();
void close();
void poll();                          // frames from the server; closes a link that went silent
void sendAudio(const int16_t *pcm, size_t samples);  // 16 kHz
void endTurn();
}
