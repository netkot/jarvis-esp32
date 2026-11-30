// CLOUD mode: OpenAI Realtime API (speech to speech) over wss://, while the PC server is off.
// Session as in bench/realtime/rt_test.py; the turn's end is ours (VADNet / button), not the
// API's. See firmware/ARCHITECTURE.md, "Облачный путь".
#pragma once
#include <Arduino.h>

namespace LinkCloud {
bool available();                     // an API key is built in (OPENAI_KEY in secrets.h)
bool begin();                         // PSRAM buffers
bool connect();                       // TLS + session setup; blocks ~1-3 s
bool connected();
void close();
void poll();                          // events from the API; closes a link that went silent
void housekeep();                     // in a pause: renew an old session, forget a stale conversation
void beginTurn();                     // cuts off an answer still coming
void sendAudio(const int16_t *pcm, size_t samples);  // 16 kHz, resampled to 24 kHz here
void endTurn(bool heard);             // heard = speech was detected; otherwise nothing is sent
bool ask(const char *text);           // a typed request (serial "ask ..."), for testing
}
