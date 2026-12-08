// Status LED strip: CJMCU-2812-8 (8 x WS2812B) on PIN_RGB, driven over RMT.
// Pixel 0 is at DIN. The two centre pixels carry the quiet states; the voice runs
// from them out to the edges (states are picked in showStatus(), terminal.ino).
#pragma once
#include <Arduino.h>

namespace Led {
const int COUNT = 8;
bool begin(int pin);
void clear();
void set(int i, uint8_t r, uint8_t g, uint8_t b);
void mirror(int d, uint8_t r, uint8_t g, uint8_t b);  // the pair d = 0..3 steps from the centre
void show();                                          // sends the frame if it changed
// Brightness of the whole strip, 0..100 %; BRIGHTNESS_DEFAULT shows the effects as drawn.
void setBrightness(int pct);
int brightness();

// Effects: each one draws a whole frame and shows it.
void solid(uint8_t r, uint8_t g, uint8_t b);          // centre pair only
// A pause, then the centre pair blink in turn (r, g, b = peak colour)
void breathe(uint32_t darkMs, uint32_t blinkMs, uint8_t r, uint8_t g, uint8_t b);
void scan();                                          // thinking: a blue dot runs out and back
void scanner();                                       // recording: red KITT scanner over the whole strip
void mouth(int level);                                // speech: a green bar opens from the centre with the voice
void alarm();                                         // a timer is due: yellow checkerboard, odd / even in turn
void absorb(float progress);                          // OTA: blue lights run in from the edges, swallowed by the centre
// Over the frame just drawn: pixel i pulses slowly in red (low battery) and the frame is shown
void blinkEdge(int i, uint32_t periodMs, uint8_t red);

// Music: one of several effects, switched by voice ("переключи эффект", LED frame).
void music(int level);                                // level = AudioOut::level()
int musicEffect();
void setMusicEffect(int i);                           // wraps around
const char *musicEffectName();
}
