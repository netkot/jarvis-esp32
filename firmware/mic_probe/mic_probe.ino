// Reads the INMP441 in STEREO and reports each slot separately, to find which
// slot actually carries the mic. INMP441 drives SD only in its own slot
// (L/R=GND -> left) and tri-states it in the other, so the wrong slot reads
// as almost all zeros with rare glitches.

#include <ESP_I2S.h>

static const int MIC_BCLK = 5, MIC_WS = 4, MIC_DIN = 6;
static const int N = 8000;   // 0.5 s of frames at 16 kHz

I2SClass mic;
int32_t buf[512];

struct Stat { int64_t sumSq = 0; int32_t mn = INT32_MAX, mx = INT32_MIN; int zeros = 0; int n = 0; };

static void add(Stat &s, int32_t raw) {
  int32_t v = raw >> 8;
  s.n++;
  if (raw == 0) s.zeros++;
  s.sumSq += (int64_t)v * v;
  if (v < s.mn) s.mn = v;
  if (v > s.mx) s.mx = v;
}

static void show(const char *name, const Stat &s) {
  Serial.printf("%s zeros=%3d%% rms=%8.0f min=%9ld max=%9ld  ", name, s.zeros * 100 / s.n,
                sqrt((double)s.sumSq / s.n), (long)s.mn, (long)s.mx);
}

void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);
  delay(1500);
  mic.setPins(MIC_BCLK, MIC_WS, -1, MIC_DIN, -1);
  if (!mic.begin(I2S_MODE_STD, 16000, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO))
    Serial.println("ERROR: i2s begin");
  Serial.println("\nmic_probe: speak near the mic");
}

void loop() {
  Stat l, r;
  for (int got = 0; got < N;) {
    size_t n = mic.readBytes((char *)buf, sizeof(buf)) / 8;   // frames of L,R
    for (size_t i = 0; i < n; i++) { add(l, buf[2 * i]); add(r, buf[2 * i + 1]); }
    got += n;
  }
  show("L:", l);
  show("R:", r);
  Serial.println();
}
