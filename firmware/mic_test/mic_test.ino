// Jarvis terminal — INMP441 I2S microphone test (Stage C, step 1).
// Reads the mic on I2S#0 (RX) and prints a rolling VU bar so we can confirm
// wiring + the mic itself before touching the network/audio pipeline.
//
// Wiring (fixed pinout for ESP32-S3-N16R8):
//   INMP441  VDD->3V3  GND->GND  L/R->GND (left = mono)
//            SD ->GPIO6 (data into ESP)   SCK->GPIO5 (BCLK)   WS->GPIO4 (LRCL)
//
// INMP441 streams 24-bit samples left-justified in a 32-bit slot, MSB first.

#include <ESP_I2S.h>

static const int PIN_BCLK = 5;   // SCK
static const int PIN_WS   = 4;   // WS / LRCL
static const int PIN_DIN  = 6;   // SD (mic data out -> ESP in)

static const uint32_t SAMPLE_RATE = 16000;  // STT works at 16 kHz mono
static const int FRAMES = 256;              // samples per VU update

I2SClass i2s;

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nJarvis mic test — INMP441 on I2S#0 (16 kHz mono, left slot)");

  // RX-only: dout = -1, mclk = -1; din = mic data pin.
  i2s.setPins(PIN_BCLK, PIN_WS, -1, PIN_DIN, -1);
  if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT,
                 I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT)) {
    Serial.println("ERROR: i2s.begin() failed — check wiring/pins.");
    while (true) delay(1000);
  }
  Serial.println("I2S up. Speak / tap the mic — bar should react:");
}

void loop() {
  int32_t peak = 0;
  int64_t sumSq = 0;
  for (int i = 0; i < FRAMES; i++) {
    int32_t raw = i2s.read();          // one 32-bit slot
    int32_t s = raw >> 8;              // drop 8 unused LSBs -> 24-bit signed
    int32_t a = s < 0 ? -s : s;
    if (a > peak) peak = a;
    sumSq += (int64_t)s * s;
  }
  // 24-bit full scale ~ 8388608. Map peak to a 0..40 bar (log-ish via >>).
  int bars = (int)(peak >> 17);        // ~0..64
  if (bars > 40) bars = 40;
  char bar[41];
  for (int i = 0; i < 40; i++) bar[i] = i < bars ? '#' : '.';
  bar[40] = 0;
  double rms = sqrt((double)(sumSq / FRAMES));
  Serial.printf("[%s] peak=%7ld rms=%8.0f\n", bar, (long)peak, rms);
  delay(50);
}
