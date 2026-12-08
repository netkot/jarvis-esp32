#include "led.h"
#include "config.h"

namespace Led {
namespace {
int pin = -1;
uint8_t px[COUNT][3], sent[COUNT][3];
bool sentOk = false;                  // sent[] holds what the strip shows
rmt_data_t bits[COUNT * 24];
int brightPct = BRIGHTNESS_DEFAULT;   // scales every frame: the effects are drawn for the default

// 0..1 -> one smooth pulse 0..1..0, squared: lingers dark, glows briefly; 0 outside
float pulse(float x) {
  if (x <= 0 || x >= 1) return 0;
  float b = 0.5f - 0.5f * cosf(2 * PI * x);
  return b * b;
}

// Hue 0..1 at full saturation, scaled to v
void hue(float h, float v, uint8_t *rgb) {
  h = (h - floorf(h)) * 3;
  int k = min((int)h, 2);           // float rounding can give exactly 3.0
  float f = h - k;
  float c[3] = {0, 0, 0};
  c[k] = 1 - f;
  c[(k + 1) % 3] = f;
  for (int i = 0; i < 3; i++) rgb[i] = (uint8_t)(v * c[i]);
}

void setHue(int i, float h, float v) {
  uint8_t c[3];
  hue(h, v, c);
  set(i, c[0], c[1], c[2]);
}

// Voice / music envelope: instant attack, ~100 ms decay (called once per loop, ~60 Hz)
struct Envelope {
  float env = 0;
  float feed(int level) {
    float lvl = level / 20000.0f;
    env = lvl > env ? lvl : env * 0.85f;
    return env;
  }
};

// Beats in music: the envelope jumps well above its own ~1 s average.
struct Beats {
  Envelope e;
  float avg = 0;
  uint32_t at = 0;
  bool hit = false;
  void feed(int level) {
    float env = e.feed(level);
    avg += (env - avg) * 0.02f;
    uint32_t now = millis();
    hit = env > 0.05f && env > avg * BEAT_RATIO && now - at > BEAT_GAP_MS;
    if (hit) at = now;
  }
} beats;

int musicFx = 0;
}

bool begin(int p) {
  // 4 memory blocks = 192 symbols: the whole frame fits, so a Wi-Fi interrupt can't
  // delay a refill mid-frame and garble the colours
  if (!rmtInit(p, RMT_TX_MODE, RMT_MEM_NUM_BLOCKS_4, 10000000)) return false;
  pin = p;
  clear();
  show();
  return true;
}

void clear() { memset(px, 0, sizeof(px)); }

void set(int i, uint8_t r, uint8_t g, uint8_t b) {
  if (i < 0 || i >= COUNT) return;
  px[i][0] = r;
  px[i][1] = g;
  px[i][2] = b;
}

void mirror(int d, uint8_t r, uint8_t g, uint8_t b) {
  set(COUNT / 2 - 1 - d, r, g, b);
  set(COUNT / 2 + d, r, g, b);
}

void show() {
  uint8_t out[COUNT][3];
  for (int i = 0; i < COUNT; i++)
    for (int c = 0; c < 3; c++)
      out[i][c] = min(255, (px[i][c] * brightPct + BRIGHTNESS_DEFAULT / 2) / BRIGHTNESS_DEFAULT);
  if (pin < 0 || (sentOk && !memcmp(out, sent, sizeof(out)))) return;
  rmt_data_t *s = bits;
  for (int i = 0; i < COUNT; i++) {
    uint8_t grb[3] = {out[i][1], out[i][0], out[i][2]};   // WS2812B wants G, R, B
    for (int c = 0; c < 3; c++)
      for (int bit = 7; bit >= 0; bit--, s++) {
        bool one = grb[c] & (1 << bit);
        s->level0 = 1;
        s->duration0 = one ? 8 : 4;    // 10 MHz ticks: 0.8 / 0.4 us high
        s->level1 = 0;
        s->duration1 = one ? 4 : 8;
      }
  }
  rmtWrite(pin, bits, COUNT * 24, 10);  // ~0.25 ms
  memcpy(sent, out, sizeof(out));
  sentOk = true;
}

void setBrightness(int pct) { brightPct = constrain(pct, 0, 100); }
int brightness() { return brightPct; }

void solid(uint8_t r, uint8_t g, uint8_t b) {
  clear();
  mirror(0, r, g, b);
  show();
}

// Timer due: yellow in a checkerboard, odd pixels and even ones in turn (1, 3, 5, 7 / 2, 4, 6, 8).
void alarm() {
  int phase = (millis() / 300) % 2;
  clear();
  for (int i = phase; i < COUNT; i += 2) set(i, 70, 50, 0);
  show();
}

// Firmware update: blue lights run in from both edges and are swallowed by the centre, which
// glows brighter as the image comes in (progress 0..1). Comets with a tail towards the edge.
void absorb(float progress) {
  const uint32_t PERIOD = 700;
  float p = (millis() % PERIOD) / (float)PERIOD;
  float pos = (COUNT / 2 - 1) * (1 - p) - 0.5f * p;        // edge (3) -> just past the centre
  float glow = 0.12f + 0.5f * constrain(progress, 0.0f, 1.0f);
  float gulp = p > 0.85f ? (p - 0.85f) / 0.15f : 0;         // the centre flares as it swallows
  clear();
  for (int d = 0; d < COUNT / 2; d++) {
    float dist = d - pos;                                   // > 0: behind the head (the tail)
    float v = dist >= 0 ? max(0.0f, 1 - dist / 1.6f) : max(0.0f, 1 + dist * 3);
    if (d == 0) v = max(v, glow + 0.4f * gulp);
    v = min(v, 1.0f);
    mirror(d, 0, (uint8_t)(14 * v * v), (uint8_t)(70 * v));
  }
  show();
}

// Dark for darkMs, then the centre pair blink in turn in colour (r, g, b): each pixel
// glows in its own half of blinkMs and fades out as the other one fades in.
void breathe(uint32_t darkMs, uint32_t blinkMs, uint8_t r, uint8_t g, uint8_t b) {
  clear();
  uint32_t t = millis() % (darkMs + blinkMs);
  if (t >= darkMs) {
    float ph = (t - darkMs) / (float)blinkMs;
    float vl = pulse(ph * 2), vr = pulse(ph * 2 - 1);
    set(COUNT / 2 - 1, (uint8_t)(r * vl), (uint8_t)(g * vl), (uint8_t)(b * vl));
    set(COUNT / 2, (uint8_t)(r * vr), (uint8_t)(g * vr), (uint8_t)(b * vr));
  }
  show();
}

void blinkEdge(int i, uint32_t periodMs, uint8_t red) {
  float v = pulse((millis() % periodMs) / (float)periodMs);
  set(i, (uint8_t)(red * v), 0, 0);
  show();
}

// A soft blue dot runs from the centre to both edges and back.
void scan() {
  const int half = COUNT / 2;
  float ph = (millis() % SCAN_MS) / (float)SCAN_MS;
  float pos = (half - 1) * (ph < 0.5f ? 2 * ph : 2 - 2 * ph);
  clear();
  for (int d = 0; d < half; d++) {
    float v = max(0.0f, 1 - fabsf(d - pos));
    mirror(d, 0, (uint8_t)(6 * v), (uint8_t)(24 * v));
  }
  show();
}

// Recording: a red light sweeps the whole strip back and forth with a fading tail
// (the KITT scanner).
void scanner() {
  static float trail[COUNT] = {0};
  float ph = (millis() % KITT_MS) / (float)KITT_MS;
  float pos = (COUNT - 1) * (ph < 0.5f ? 2 * ph : 2 - 2 * ph);
  clear();
  for (int i = 0; i < COUNT; i++) {
    trail[i] = max(trail[i] * 0.8f, 1 - fabsf(i - pos));
    set(i, (uint8_t)(KITT_PEAK * trail[i] * trail[i]), 0, 0);
  }
  show();
}

// ---- mouth: speech, and one of the music effects -------------------------------
// A bar opens from the centre pair to both sides with the sound, like a mouth: open
// = 0..1 of the half-width, the outermost pixel lights partly so it grows smoothly.
// The centre pair stays dimly lit. (r, g, b) = colour at full brightness, of 1.

static Envelope speech;

static float musicLevel(float lowDb, float highDb);

static void drawMouth(float open, float r, float g, float b) {
  const int half = COUNT / 2;
  float w = constrain(open, 0.0f, 1.0f) * half;
  clear();
  for (int d = 0; d < half; d++) {
    float v = constrain(w - d, 0.0f, 1.0f) * LED_PEAK;
    if (d == 0) v = max(v, 2.0f);
    mirror(d, (uint8_t)(r * v), (uint8_t)(g * v), (uint8_t)(b * v));
  }
  show();
}

// Speech: green (a blue tint on the strip reads as white), sqrt of the envelope for a
// perceptually even response
void mouth(int level) { drawMouth(sqrtf(speech.feed(level) / MOUTH_FULL), 0, 1, 0); }

// Music: purple, measured against the song's own loudness like the column, but closed
// at the average and fully open only on the loudest hits: music is dense, and on the
// column's range the mouth stood almost fully open all the time
static void mouthFx() { drawMouth(musicLevel(MOUTH_MUSIC_LOW_DB, MOUTH_MUSIC_HIGH_DB), 0.75f, 0, 1); }

// ---- music: waves -------------------------------------------------------------
// The envelope lights the centre pair; every RIPPLE_STEP_MS it moves one pixel
// outwards, fading, so each beat runs to the edges through the colour wheel.

static void waves(float env) {
  const int half = COUNT / 2;
  static float wave[COUNT / 2] = {0};
  static uint32_t stepAt = 0;
  uint32_t now = millis();
  if (now - stepAt >= RIPPLE_STEP_MS) {
    stepAt = now;
    for (int d = half - 1; d > 0; d--) wave[d] = wave[d - 1] * 0.8f;
  }
  wave[0] = sqrtf(min(env, 1.0f));
  float spin = now / 4000.0f;               // music: the wheel turns once in 4 s
  clear();
  for (int d = 0; d < half; d++) {
    float v = wave[d] * LED_PEAK + (d == 0 ? 2 : 0);   // the centre never goes fully dark
    setHue(COUNT / 2 - 1 - d, spin + d * 0.08f, v);
    setHue(COUNT / 2 + d, spin + d * 0.08f, v);
  }
  show();
}

// ---- music effects ------------------------------------------------------------

// Music level 0..1 against the song's own average loudness: lowDb..highDb around it
// maps to 0..1, so quiet and loud tracks both jump.
static float musicLevel(float lowDb, float highDb) {
  float env = beats.e.env;
  if (env <= 0.01f) return 0;
  float db = 20 * log10f(env / max(beats.avg, 0.001f));
  return constrain((db - lowDb) / (highDb - lowDb), 0.0f, 1.0f);
}

// Equalizer column from pixel 0: green, yellow at the top, red peak; a peak marker
// hangs on for a moment and then falls.
static void column() {
  static float peak = 0;
  static uint32_t peakAt = 0;
  uint32_t now = millis();
  float h = musicLevel(-9, 4) * COUNT;
  if (h >= peak) {
    peak = h;
    peakAt = now;
  } else if (now - peakAt > 400) {
    peak = max(h, peak - 0.12f);
  }
  clear();
  for (int i = 0; i < COUNT; i++) {
    float v = constrain(h - i, 0.0f, 1.0f) * LED_PEAK;   // the top pixel lights partly
    if (i < COUNT - 3) set(i, 0, (uint8_t)v, 0);
    else if (i < COUNT - 1) set(i, (uint8_t)v, (uint8_t)(v * 0.6f), 0);
    else set(i, (uint8_t)v, 0, 0);
  }
  int p = (int)peak;
  if (peak >= 1 && p < COUNT && p >= (int)ceilf(h)) set(p, LED_PEAK / 2, LED_PEAK / 2, LED_PEAK / 2);
  show();
}

// Sparks: each beat lights a few random pixels in random colours, they fade out;
// louder passages add quieter twinkles in between.
static void sparks() {
  static float v[COUNT] = {0}, h[COUNT] = {0};
  for (int i = 0; i < COUNT; i++) v[i] *= 0.9f;
  if (beats.hit) {
    for (int k = 2 + random(3); k > 0; k--) {
      int i = random(COUNT);
      v[i] = 1;
      h[i] = random(1000) / 1000.0f;
    }
  } else if (random(1000) < beats.e.env * 60) {
    int i = random(COUNT);
    v[i] = max(v[i], 0.35f);
    h[i] = random(1000) / 1000.0f;
  }
  clear();
  for (int i = 0; i < COUNT; i++) setHue(i, h[i], v[i] * LED_PEAK);
  show();
}

// Colour flash: the whole strip glows with the music and jumps to a new colour on
// every beat.
static void flash() {
  static float h = 0;
  if (beats.hit) h += 0.2f + random(200) / 1000.0f;
  float v = (0.1f + 0.9f * sqrtf(min(beats.e.env, 1.0f))) * LED_PEAK;
  clear();
  for (int i = 0; i < COUNT; i++) setHue(i, h + i * 0.02f, v);
  show();
}

// Comet: a dot with a fading tail runs back and forth, faster when the music is louder;
// a beat turns it around.
static void comet() {
  static float pos = 0, dir = 1;
  static float trail[COUNT] = {0};
  static uint32_t lastAt = 0;
  uint32_t now = millis();
  float dt = min(now - lastAt, (uint32_t)100) / 1000.0f;
  lastAt = now;
  float speed = 3 + 30 * sqrtf(min(beats.e.env, 1.0f));   // pixels per second
  if (beats.hit) dir = -dir;
  pos += dir * speed * dt;
  if (pos < 0) pos = -pos, dir = 1;
  if (pos > COUNT - 1) pos = 2 * (COUNT - 1) - pos, dir = -1;
  for (int i = 0; i < COUNT; i++) {
    trail[i] *= 0.82f;
    trail[i] = max(trail[i], 1 - fabsf(i - pos));
  }
  float spin = now / 6000.0f;
  clear();
  for (int i = 0; i < COUNT; i++) setHue(i, spin, trail[i] * LED_PEAK);
  show();
}

struct Fx { const char *name; void (*draw)(); };
static void wavesFx() { waves(beats.e.env); }
static const Fx FX[] = {
    {"waves", wavesFx}, {"column", column}, {"sparks", sparks}, {"flash", flash}, {"comet", comet},
    {"mouth", mouthFx}};   // new ones go last: the saved effect number stays the same
static const int FX_COUNT = sizeof(FX) / sizeof(FX[0]);

void music(int level) {
  beats.feed(level);
  FX[musicFx].draw();
}

int musicEffect() { return musicFx; }
void setMusicEffect(int i) { musicFx = ((i % FX_COUNT) + FX_COUNT) % FX_COUNT; }
const char *musicEffectName() { return FX[musicFx].name; }
}
