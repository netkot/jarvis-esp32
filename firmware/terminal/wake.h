// Wake word ("Jarvis") on the device: ESP-SR WakeNet9 fed with the 16 kHz mic stream.
// The model lives in the "model" flash partition (see partitions.csv).
#pragma once
#include <Arduino.h>

namespace Wake {
bool begin();                                // false: no model partition / model
const char *word();                          // name of the loaded wake word
// Feeds 16 kHz mono samples; true when the wake word has just been heard.
bool feed(const int16_t *samples, size_t n);
void reset();                                // drop buffered audio and detector state
void setThreshold(float t);                  // trigger level, 0..1 (lower = more sensitive)
float threshold();
}

// Voice activity (ESP-SR VADNet, same "model" partition): tells speech from noise.
namespace Vad {
bool begin();                                // call after Wake::begin(); false: no vadnet model
// Feeds 16 kHz mono samples; returns whether the latest audio is speech.
bool feed(const int16_t *samples, size_t n);
void reset();                                // forget the last decision and buffered audio
}
