// Jarvis terminal — full hardware self-test (Stage C, step 2).
// Checks every soldered part in one go:
//   boot      -> short beep on the speaker (MAX98357A + speaker OK)
//   idle      -> RGB glows blue with mic level, VU bar on serial (INMP441 OK)
//   hold PTT  -> RGB red, records up to 5 s from the mic (button OK)
//   release   -> RGB green, plays the recording back (whole loop OK)
//
// Pinout: hardware/wiring.md. Mic I2S#0 RX: BCLK 5, WS 4, SD 6.
// Amp I2S#1 TX: BCLK 16, LRC 15, DIN 7, SD(enable) 17. PTT GPIO2 -> GND. RGB GPIO48.

#include <ESP_I2S.h>

static const int MIC_BCLK = 5, MIC_WS = 4, MIC_DIN = 6;
static const int AMP_BCLK = 16, AMP_WS = 15, AMP_DOUT = 7, AMP_SD = 17;
static const int PIN_PTT = 2, PIN_RGB = 48;

static const uint32_t RATE = 16000;
static const int MAX_SAMPLES = RATE * 5;   // 5 s of 16-bit mono in PSRAM
static const int MIC_GAIN = 8;             // INMP441 is quiet; 24->16 bit plus x8
static const int CHUNK = 256;
// Output limits picked by ear on the 4 Ohm / 2 W speaker: louder, or without the
// high-pass, it distorts (output stage not fully understood yet, see wiring.md).
static const int PLAY_VOLUME = 25;         // percent of full scale
static const int PLAY_HPF_HZ = 180;        // speaker high-pass
static const uint32_t DEBOUNCE_MS = 40;    // PTT must be stable this long
static const int MIN_REC_MS = 300;         // shorter presses are treated as glitches

volatile uint32_t pttEdges = 0;            // raw contact transitions, to spot bounce
static void IRAM_ATTR onPttEdge() { pttEdges++; }

I2SClass mic, amp;
int16_t *rec = nullptr;
int32_t *recRaw = nullptr;                 // untouched I2S slots, dumped to the PC for analysis
int recLen = 0;

static void rgb(uint8_t r, uint8_t g, uint8_t b) { neopixelWrite(PIN_RGB, r, g, b); }

// Read CHUNK mic samples, convert to 16-bit with gain. Returns peak (16-bit scale).
// The I2S runs in stereo and we keep the left slot: the driver's 32-bit mono mode
// returned mostly zeros on the S3 (see firmware/mic_probe).
static int readMic(int16_t *out, int32_t *raw) {
  static int32_t frames[CHUNK * 2];
  static float dcX = 0, dcY = 0;             // DC-blocking high-pass state
  size_t got = mic.readBytes((char *)frames, sizeof(frames)) / 8;
  int peak = 0;
  for (size_t i = 0; i < got; i++) {
    raw[i] = frames[2 * i];
    float x = (float)(raw[i] >> 8);          // 24-bit sample
    dcY = x - dcX + 0.995f * dcY;            // ~13 Hz high-pass removes the mic's DC drift
    dcX = x;
    int32_t s = (int32_t)(dcY / 256) * MIC_GAIN;   // 24 -> 16 bit, then gain
    if (s > 32767) s = 32767;
    if (s < -32768) s = -32768;
    out[i] = (int16_t)s;
    int a = s < 0 ? -s : s;
    if (a > peak) peak = a;
  }
  for (size_t i = got; i < CHUNK; i++) out[i] = 0, raw[i] = 0;
  return peak;
}

// Sends the last recording's raw 32-bit slots as base64 lines between markers;
// tools/fetch_rec.py on the PC turns them into a WAV + stats.
static void dumpRaw() {
  static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  if (!Serial || !recRaw) return;
  Serial.setTxTimeoutMs(200);              // dump must not lose bytes
  Serial.printf("RAWDUMP_BEGIN %d %u\n", recLen, RATE);
  const uint8_t *b = (const uint8_t *)recRaw;
  size_t n = (size_t)recLen * 4;
  char line[65];
  for (size_t off = 0; off < n; off += 48) {
    size_t m = min((size_t)48, n - off), k = 0;
    for (size_t i = 0; i < m; i += 3) {
      uint32_t v = b[off + i] << 16 | (i + 1 < m ? b[off + i + 1] << 8 : 0) | (i + 2 < m ? b[off + i + 2] : 0);
      line[k++] = B64[v >> 18 & 63];
      line[k++] = B64[v >> 12 & 63];
      line[k++] = i + 1 < m ? B64[v >> 6 & 63] : '=';
      line[k++] = i + 2 < m ? B64[v & 63] : '=';
    }
    line[k] = 0;
    Serial.println(line);
  }
  Serial.println("RAWDUMP_END");
  Serial.flush();
  Serial.setTxTimeoutMs(0);
}

// 2nd-order Butterworth high-pass (RBJ biquad): a small speaker can't move enough
// air below ~150-200 Hz, so that energy only drives the cone into its limits.
struct Biquad {
  float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, x1 = 0, x2 = 0, y1 = 0, y2 = 0;
  void highpass(float fc, float fs) {
    float w = 2 * PI * fc / fs, c = cosf(w), al = sinf(w) / (2 * 0.7071f), a0 = 1 + al;
    b0 = (1 + c) / 2 / a0; b1 = -(1 + c) / a0; b2 = b0;
    a1 = -2 * c / a0; a2 = (1 - al) / a0;
    x1 = x2 = y1 = y2 = 0;
  }
  float run(float x) {
    float y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
    x2 = x1; x1 = x; y2 = y1; y1 = y;
    return y;
  }
};

// Mono samples -> both stereo slots, so the amp plays regardless of its L/R mode.
// hpfHz > 0 runs the speaker high-pass first.
static void play(const int16_t *s, int n, int volPct = 100, int hpfHz = 0) {
  int16_t st[CHUNK * 2];
  Biquad hp;
  if (hpfHz > 0) hp.highpass(hpfHz, RATE);
  for (int off = 0; off < n; off += CHUNK) {
    int m = min(CHUNK, n - off);
    for (int i = 0; i < m; i++) {
      float x = hpfHz > 0 ? hp.run(s[off + i]) : s[off + i];
      int32_t v = (int32_t)(x * volPct / 100);
      st[2 * i] = st[2 * i + 1] = (int16_t)constrain(v, -32768, 32767);
    }
    amp.write((uint8_t *)st, m * 4);
  }
}

static void beep(int hz, int ms) {
  int n = RATE * ms / 1000;
  int16_t buf[CHUNK];
  int32_t raw32[CHUNK];
  for (int off = 0; off < n; off += CHUNK) {
    int m = min(CHUNK, n - off);
    for (int i = 0; i < m; i++) buf[i] = (int16_t)(6000 * sin(2 * PI * hz * (off + i) / RATE));
    play(buf, m);
  }
}

static void silence(int ms) {
  int16_t z[CHUNK] = {0};
  for (int n = RATE * ms / 1000; n > 0; n -= CHUNK) play(z, min(CHUNK, n));
}

void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);  // never stall the audio loop when no one reads the USB port
  delay(1500);
  Serial.println("\nJarvis hw_test: mic + amp + PTT + RGB");
  pinMode(PIN_PTT, INPUT_PULLUP);
  attachInterrupt(PIN_PTT, onPttEdge, CHANGE);
  pinMode(AMP_SD, OUTPUT);
  digitalWrite(AMP_SD, HIGH);
  rgb(8, 8, 8);

  rec = (int16_t *)ps_malloc(MAX_SAMPLES * sizeof(int16_t));
  recRaw = (int32_t *)ps_malloc(MAX_SAMPLES * sizeof(int32_t));
  Serial.printf("PSRAM: %u bytes free, rec buffer %s\n", ESP.getFreePsram(), rec ? "OK" : "FAILED");

  mic.setPins(MIC_BCLK, MIC_WS, -1, MIC_DIN, -1);
  if (!mic.begin(I2S_MODE_STD, RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO))
    Serial.println("ERROR: mic I2S begin failed");
  amp.setPins(AMP_BCLK, AMP_WS, AMP_DOUT, -1, -1);
  if (!amp.begin(I2S_MODE_STD, RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO))
    Serial.println("ERROR: amp I2S begin failed");

  // LED check: red / green / blue, one tone each, so it can be seen without serial.
  Serial.println("Beep + LED R/G/B...");
  rgb(60, 0, 0); beep(660, 300); silence(200);
  rgb(0, 60, 0); beep(880, 300); silence(200);
  rgb(0, 0, 60); beep(1320, 300); silence(200);
  rgb(0, 0, 0);
  Serial.println("Ready. Speak -> VU bar; hold PTT (GPIO2) to record, release to play back.");
}

void loop() {
  static uint32_t lastPrint = 0, rawAt = 0;
  static bool btn = false, rawLast = false;
  int16_t buf[CHUNK];
  int32_t raw32[CHUNK];

  // Debounce: accept a new state only after it has held for DEBOUNCE_MS.
  bool raw = digitalRead(PIN_PTT) == LOW;
  if (raw != rawLast) { rawLast = raw; rawAt = millis(); }
  if (raw != btn && millis() - rawAt >= DEBOUNCE_MS) {
    btn = raw;
    uint32_t e = pttEdges; pttEdges = 0;
    Serial.printf("PTT %s (contact edges: %u%s)\n", btn ? "PRESSED" : "released", e,
                  e > 1 ? " -> bounce" : "");
    if (btn) {
      rgb(60, 0, 0);
      beep(1760, 60);   // audible "button seen" click
      recLen = 0;
    }
    else if (recLen < (int)RATE * MIN_REC_MS / 1000) {
      Serial.printf("Too short (%d ms), ignored\n", recLen * 1000 / (int)RATE);
    }
    else if (rec) {
      Serial.printf("Playing %d ms\n", recLen * 1000 / (int)RATE);
      rgb(0, 40, 0);
      play(rec, recLen, PLAY_VOLUME, PLAY_HPF_HZ);
      silence(100);
      Serial.println("Playback done");
      dumpRaw();
      mic.readBytes((char *)buf, sizeof(buf));  // drop stale mic data
    }
  }

  if (Serial.available() && Serial.read() == 'd') dumpRaw();  // PC asks to resend the last take

  int peak = readMic(buf, raw32);
  if (btn) {
    rgb(60, 0, 0);
    if (rec && recLen + CHUNK <= MAX_SAMPLES) {
      memcpy(rec + recLen, buf, sizeof(buf));
      if (recRaw) memcpy(recRaw + recLen, raw32, sizeof(raw32));
      recLen += CHUNK;
    }
  } else {
    rgb(0, 0, min(60, peak / 200));
  }

  if (millis() - lastPrint > 100) {
    lastPrint = millis();
    int bars = min(40, peak / 400);
    char bar[41];
    for (int i = 0; i < 40; i++) bar[i] = i < bars ? '#' : '.';
    bar[40] = 0;
    Serial.printf("[%s] peak=%5d ptt=%d%s\n", bar, peak, btn, btn ? " REC" : "");
  }
}
