// Picks where turns go (firmware/ARCHITECTURE.md, "Переключение"): the PC server whenever it
// is up, the cloud while it is off, and switches only between turns. At start-up the terminal
// says which one it got.
#pragma once
#include <Arduino.h>

namespace Router {
enum class Mode { NONE, LOCAL, CLOUD };
bool begin(const char *terminalId);
void loop(bool idle);                 // idle = no turn in progress: the mode may change now
Mode mode();
bool connected();
void beginTurn();
void sendAudio(const int16_t *pcm, size_t samples);  // 16 kHz
void endTurn(bool heard);
bool ask(const char *text);           // typed request, cloud only
void forceCloud(bool on);             // testing: act as if the server were off (not kept)
}
