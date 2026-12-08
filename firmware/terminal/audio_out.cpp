#include "audio_out.h"
#include <Preferences.h>
#include <ESP_I2S.h>
#include "config.h"

namespace {

// ~60 s at 24 kHz, ~2.9 MB of PSRAM: music from the library keeps 40 s queued (music.cpp)
const size_t RING_SAMPLES = 24000 * 60;
const uint32_t MUTE_AFTER_MS = 300;       // idle time before the amp is muted

I2SClass amp;
int16_t *ring = nullptr;
volatile size_t head = 0, tail = 0;       // producer: loop(), consumer: playTask
volatile bool flushReq = false, playing = false;
volatile uint32_t curRate = 0, wantRate = 0;
volatile int lastPeak = 0;                // peak of the chunk just sent to I2S, pre-volume
portMUX_TYPE pushLock = portMUX_INITIALIZER_UNLOCKED;   // two producers: loop() and the radio task
// Runtime tone settings (tone test). limitPct > 0 caps output peaks at that percent of
// full scale: the speaker distorts on peaks, so a limiter lets the average level go up.
volatile int volume = PLAY_VOLUME, hpfHz = PLAY_HPF_HZ, limitPct = PLAY_LIMIT;
int curHpf = 0;
// Voice volume (AudioOut::setVoice): a factor on speech before it is queued, so music isn't touched
const float VOICE_STEP = 1.4125f;         // 3 dB
volatile float voiceGain = 1.0f;
Preferences prefs;                        // NVS: voice volume

// 2nd-order Butterworth high-pass (RBJ biquad): a small speaker can't move enough
// air below ~150-200 Hz, so that energy only drives the cone into its limits.
struct Biquad {
  float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, x1 = 0, x2 = 0, y1 = 0, y2 = 0;
  void highpass(float fc, float fs) {
    float w = 2 * PI * fc / fs, c = cosf(w), al = sinf(w) / (2 * 0.7071f), a0 = 1 + al;
    b0 = (1 + c) / 2 / a0; b1 = -(1 + c) / a0; b2 = b0;
    a1 = -2 * c / a0; a2 = (1 - al) / a0;
    reset();
  }
  void reset() { x1 = x2 = y1 = y2 = 0; }
  float run(float x) {
    float y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
    x2 = x1; x1 = x; y2 = y1; y1 = y;
    return y;
  }
};

size_t queued() { return (head + RING_SAMPLES - tail) % RING_SAMPLES; }

size_t pushLocked(const uint8_t *pcm, size_t n) {   // returns samples accepted
  size_t h = head;
  size_t space = RING_SAMPLES - 1 - queued();
  if (n > space) n = space;
  for (size_t i = 0; i < n;) {
    size_t run = min(n - i, RING_SAMPLES - h);
    memcpy(ring + h, pcm + 2 * i, run * 2);  // memcpy: TTS payload starts at an odd address
    h = (h + run) % RING_SAMPLES;
    i += run;
  }
  head = h;
  return n;
}

bool applyRate(uint32_t rate, Biquad &hp) {
  amp.end();
  amp.setPins(AMP_BCLK, AMP_WS, AMP_DOUT, -1, -1);
  // Stereo with the sample in both slots, so the amp plays regardless of its L/R mode.
  if (!amp.begin(I2S_MODE_STD, rate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.printf("[out] I2S begin at %u Hz failed\n", (unsigned)rate);
    return false;
  }
  curRate = rate;
  hp.highpass(hpfHz, rate);
  curHpf = hpfHz;
  return true;
}

void playTask(void *) {
  Biquad hp;
  float limEnv = 0;                       // limiter peak envelope
  applyRate(wantRate, hp);
  int16_t st[AUDIO_CHUNK * 2];
  uint32_t lastData = 0;
  for (;;) {
    if (flushReq) {
      tail = head;
      flushReq = false;
    }
    size_t n = queued();
    if (n == 0) {
      if (wantRate != curRate) applyRate(wantRate, hp);
      lastPeak = 0;
      if (playing && millis() - lastData > MUTE_AFTER_MS) {
        digitalWrite(AMP_SD, LOW);
        playing = false;
        hp.reset();
      } else if (playing) {
        memset(st, 0, sizeof(st));           // keep the clock running, push the tail out
        amp.write((uint8_t *)st, sizeof(st));
      } else {
        vTaskDelay(pdMS_TO_TICKS(5));
      }
      continue;
    }
    if (!playing) {
      digitalWrite(AMP_SD, HIGH);
      playing = true;
    }
    if (n > AUDIO_CHUNK) n = AUDIO_CHUNK;
    if (hpfHz != curHpf) {
      hp.highpass(hpfHz, curRate);
      curHpf = hpfHz;
    }
    float gain = volume / 100.0f;
    float ceil = limitPct > 0 ? 32767.0f * limitPct / 100 : 1e9f;
    float release = expf(-1.0f / (0.08f * curRate));   // limiter recovers in ~80 ms
    size_t t = tail;
    int peak = 0;
    for (size_t i = 0; i < n; i++) {
      float x = hp.run(ring[t]);
      peak = max(peak, (int)fabsf(x));
      float y = x * gain;
      float a = fabsf(y);
      limEnv = a > limEnv ? a : limEnv * release;      // instant attack: no peak gets through
      if (limEnv > ceil) y *= ceil / limEnv;
      int32_t v = (int32_t)y;
      st[2 * i] = st[2 * i + 1] = (int16_t)constrain(v, -32768, 32767);
      t = (t + 1) % RING_SAMPLES;
    }
    tail = t;
    lastPeak = peak;
    lastData = millis();
    amp.write((uint8_t *)st, n * 4);
  }
}

}  // namespace

namespace AudioOut {

bool begin(uint32_t rate) {
  ring = (int16_t *)ps_malloc(RING_SAMPLES * sizeof(int16_t));
  if (!ring) return false;
  pinMode(AMP_SD, OUTPUT);
  digitalWrite(AMP_SD, LOW);
  wantRate = rate;
  prefs.begin("jarvis");
  if (prefs.isKey("voice_vol")) voiceGain = constrain(prefs.getUChar("voice_vol"), VOICE_MIN, 100) / 100.0f;
  return xTaskCreatePinnedToCore(playTask, "play", 8192, nullptr, 3, nullptr, 1) == pdPASS;
}

void setRate(uint32_t rate) {
  if (rate) wantRate = rate;
}

uint32_t rate() { return wantRate; }

size_t push(const uint8_t *pcm, size_t bytes) {
  size_t done = 0, n = bytes / 2;
  while (done < n) {                         // short runs: the lock holds off interrupts
    size_t m = min(n - done, (size_t)AUDIO_CHUNK);
    portENTER_CRITICAL(&pushLock);
    size_t k = pushLocked(pcm + 2 * done, m);
    portEXIT_CRITICAL(&pushLock);
    done += k;
    if (k < m) break;                        // full
  }
  return done * 2;
}

uint32_t queuedMs() { return wantRate ? queued() * 1000 / wantRate : 0; }

void flush() {
  flushReq = true;
}

bool busy() { return queued() > 0 || playing; }

int level() { return lastPeak; }

void setTone(int volPct, int hpf, int limit) {
  volume = volPct;
  hpfHz = hpf;
  limitPct = limit;
}

size_t pushVoice(const uint8_t *pcm, size_t bytes) {
  float g = voiceGain;
  if (g >= 0.999f) return push(pcm, bytes);
  int16_t buf[AUDIO_CHUNK];
  size_t done = 0;
  while (done + 1 < bytes) {
    size_t n = min((bytes - done) / 2, (size_t)AUDIO_CHUNK);
    memcpy(buf, pcm + done, n * 2);          // the payload may start at an odd address
    for (size_t i = 0; i < n; i++) buf[i] = (int16_t)lroundf(buf[i] * g);
    size_t k = push((const uint8_t *)buf, n * 2);
    done += k;
    if (k < n * 2) break;                    // full
  }
  return done;
}

int voice() { return (int)lroundf(voiceGain * 100); }

int setVoice(int pct) {
  pct = constrain(pct, VOICE_MIN, 100);
  voiceGain = pct / 100.0f;
  prefs.putUChar("voice_vol", pct);
  return pct;
}

int changeVoice(bool louder) {
  return setVoice((int)lroundf(100 * (louder ? voiceGain * VOICE_STEP : voiceGain / VOICE_STEP)));
}

void silence(int ms) {
  int16_t z[AUDIO_CHUNK] = {0};
  for (int n = wantRate * ms / 1000; n > 0; n -= AUDIO_CHUNK)
    push((const uint8_t *)z, min(n, AUDIO_CHUNK) * 2);
}

void beep(int hz, int ms, int amp) {
  uint32_t r = wantRate;
  int n = r * ms / 1000;
  float a = amp * voiceGain;
  int16_t buf[AUDIO_CHUNK];
  for (int off = 0; off < n; off += AUDIO_CHUNK) {
    int m = min(AUDIO_CHUNK, n - off);
    for (int i = 0; i < m; i++) {
      int k = off + i;
      float env = min(1.0f, min(k, n - k) / (r * 0.005f));   // 5 ms fade, no clicks
      buf[i] = (int16_t)(a * env * sinf(2 * PI * hz * k / r));
    }
    push((const uint8_t *)buf, m * 2);
  }
}

void chime(int hz, int ms, int amp, bool voiceScaled) {
  uint32_t r = wantRate;
  int n = r * ms / 1000;
  float tau = n / 4.0f;                                       // ~-35 dB by the end
  float a = voiceScaled ? amp * voiceGain : amp;
  int16_t buf[AUDIO_CHUNK];
  for (int off = 0; off < n; off += AUDIO_CHUNK) {
    int m = min(AUDIO_CHUNK, n - off);
    for (int i = 0; i < m; i++) {
      int k = off + i;
      float env = min(1.0f, k / (r * 0.005f)) * expf(-k / tau);  // 5 ms attack, bell decay
      buf[i] = (int16_t)(a * env * sinf(2 * PI * hz * k / r));
    }
    push((const uint8_t *)buf, m * 2);
  }
}

}  // namespace AudioOut
