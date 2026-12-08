// Speaker output: TTS arrives faster than real time, so it goes into a PSRAM ring
// buffer and a separate task feeds the MAX98357A at the TTS rate, applying the
// speaker high-pass and volume cap. The amp is muted (SD low) while idle.
#pragma once
#include <Arduino.h>

namespace AudioOut {
bool begin(uint32_t rate);
// Switches the I2S rate; applied by the playback task once the queue is empty.
void setRate(uint32_t rate);
uint32_t rate();
// Queues 16-bit LE mono PCM; bytes need not be aligned. Returns bytes accepted. Safe from two
// tasks (the radio's and loop()'s signal tones), though their samples then interleave.
size_t push(const uint8_t *pcm, size_t bytes);
uint32_t queuedMs();  // how much is waiting to play
void flush();   // drop everything queued (barge-in)
bool busy();    // audio queued or still playing out
int level();    // peak (0..32767, before volume) of the chunk now playing, for the LED
// Signal tones. A pure tone has far more average power than speech at the same peak,
// so they stay at the old loudness (12000 at 30% = 24000 at 15%) — louder ones crackle.
void beep(int hz, int ms, int amp = 5500);   // amp is before PLAY_VOLUME: sines crackle before speech does
void chime(int hz, int ms, int amp = 5500, bool voiceScaled = true);  // bell-like: sharp attack, exponential decay
void silence(int ms);
// Volume (percent), speaker high-pass and peak limit (percent of full scale, 0 = off);
// start from PLAY_VOLUME / PLAY_HPF_HZ / PLAY_LIMIT.
void setTone(int volPct, int hpfHz, int limitPct);
// Voice volume, percent (VOICE_MIN..100, NVS "voice_vol"): scales Jarvis's speech, phrases and
// signal tones, not the music. 100 = PLAY_VOLUME as is. Loaded in begin().
size_t pushVoice(const uint8_t *pcm, size_t bytes);   // push() at the voice volume
int voice();
int setVoice(int pct);           // returns what was set
int changeVoice(bool louder);    // 3 dB, as the music
}
