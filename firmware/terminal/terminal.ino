// Jarvis terminal (Stage C): voice terminal for server/server.py, or for the OpenAI Realtime
// API while the PC is off (router.cpp picks the way, link_local.cpp / link_cloud.cpp carry it).
//
// Two ways to start a turn, both end after a pause in speech (ESP-SR VADNet):
//  - wake word: say "Jarvis" (ESP-SR WakeNet9 on the device, wake.cpp), then the request;
//  - button: press (no need to hold) and speak. Pressing it while Jarvis answers cuts
//    the answer off and starts a new turn; pressing it while recording sends at once.
// After an answer the terminal listens for FOLLOWUP_MS more: just keep talking, no wake
// word needed. Nobody speaks -> back to waiting for the wake word.
// Music ("включи музыку", server/music.py) streams in as TTS_AUDIO under STATE "music";
// "Jarvis" or the button over music pauses it and starts a turn: "стоп / громче / тише /
// следующая" or any question, after which the music goes on.
// Mic audio streams out as the request is spoken (16 kHz PCM); the answer is played as it
// arrives. Music, LED and OTA commands come from the server only.
//
// LED strip (8 x WS2812B, led.cpp), quiet states on the two centre pixels:
//      purple, the pair blinking in turn = waiting for the wake word, dim red = listening
//      for a follow-up, red KITT scanner over the whole strip = recording, blue dot running out and back = thinking,
//      green bar opening from the centre with the voice ("mouth") = speaking; music has its own effects
//      (waves, equalizer column, sparks, colour flash, comet, purple mouth), "переключи эффект" = next.
//      Waiting for the wake word in the cloud mode: the same blinking, blue.
//      Faults: red blink = no Wi-Fi, yellow centre pair blinking in turn = neither server nor cloud.
//      Low battery (BAT_LED_PCT): while idle, the edge pixel also blinks slowly in red.
//
// No Wi-Fi (net.cpp): after WIFI_PROMPT_MS the terminal says "нажми кнопку, чтобы настроить";
// the button then raises the setup point "Jarvis-xxxx" (cyan centre pair) with a page for
// Wi-Fi, PC address and keys (settings.cpp, NVS). The button again = leave without changes.
//
// Timers (timer.cpp): "поставь таймер на 5 минут"; due = chimes and yellow pixels blinking in a checkerboard,
// silenced by the button or "Jarvis".
//
// Battery (battery.cpp): "сколько заряда" — the server answers from the BATTERY frame, the cloud
// by the battery_state function. At 3.3 V "Батарея садится", at 3.2 V deep sleep until charged.

#include <WiFi.h>
#include <HTTPClient.h>
#include <ESP_I2S.h>
#include <Preferences.h>
#include <time.h>
#include "config.h"
#include "secrets.h"
#include "audio_out.h"
#include "wake.h"
#include "ota.h"
#include "led.h"
#include "link.h"
#include "router.h"
#include "tuya.h"
#include "battery.h"
#include "settings.h"
#include "net.h"
#include "timer.h"

I2SClass mic;

enum class Srv { IDLE, THINKING, SPEAKING, MUSIC };
Srv srvState = Srv::IDLE;
bool ttsOpen = false;      // server is still sending the current answer
bool dropTts = false;      // user cut the answer off: ignore the rest of it
bool turnSpoke = false;    // the current turn produced speech
bool recording = false;
bool endNow = false;       // button pressed during recording: send what we have
bool wakeOk = false;       // wake word model loaded
bool wakeTest = false;     // wake word test: hits are only counted, no turn starts
// Thresholds: in silence and over our own music (its echo gives false hits, so stricter)
float wakeThr = WAKE_THRESHOLD, wakeThrMusic = WAKE_THRESHOLD_MUSIC;
bool wakeMusicThr = false; // the music threshold is the one set in WakeNet now
uint32_t wakeHits = 0, wakeHitAt = 0;
bool followUpDue = false;  // an answer was spoken: listen for a follow-up once it has played
bool listening = false;    // waiting for a follow-up (audio is not streamed yet)
bool followTurn = false;   // the turn in progress is a follow-up (stricter about noise)
bool quietMiss = false;    // a dropped follow-up: no "didn't catch that" tone
char terminalId[24];
Preferences prefs;         // NVS: wake word settings, LED settings (written by link_local.cpp)

// Copy of the last spoken answer for the tone test (BOOT button).
const size_t LAST_ANSWER_BYTES = 24000 * 2 * 20;   // 20 s at 24 kHz
uint8_t *lastAnswer = nullptr;
size_t lastAnswerLen = 0;
int toneStep = -1;                        // tone test step, -1 = not running

// ---- microphone ---------------------------------------------------------------

// Reads exactly AUDIO_CHUNK samples as 16-bit. The I2S runs in stereo and we keep the
// left slot: the 32-bit mono mode gave a distorted signal on the S3 (see wiring.md).
// A short read is continued, not padded: zero padding put clicks into the audio.
static void readMic(int16_t *out) {
  static int32_t frames[AUDIO_CHUNK * 2];
  static float dcX = 0, dcY = 0;            // DC-blocking high-pass state
  size_t got = 0;
  while (got < sizeof(frames)) {
    size_t n = mic.readBytes((char *)frames + got, sizeof(frames) - got);
    if (n == 0) break;
    got += n;
  }
  got /= 8;
  for (size_t i = 0; i < got; i++) {
    float x = (float)(frames[2 * i] >> 8);  // 24-bit sample
    dcY = x - dcX + 0.995f * dcY;           // ~13 Hz high-pass removes the mic's DC drift
    dcX = x;
    int32_t s = (int32_t)(dcY / 256) * MIC_GAIN;
    out[i] = (int16_t)constrain(s, -32768, 32767);
  }
  for (size_t i = got; i < AUDIO_CHUNK; i++) out[i] = 0;  // only if the I2S stopped
}

// ---- end of speech --------------------------------------------------------------
// VADNet tells speech from noise (wake.cpp). The turn ends after VAD_END_SILENCE_MS
// without speech once speech was heard, or when nobody spoke within VAD_NO_SPEECH_MS,
// or at VAD_MAX_MS.

bool vadOk = false;        // VADNet model loaded; without it turns run to VAD_MAX_MS
uint32_t recStartedAt = 0, lastSpeechAt = 0;
int speechMs = 0;

static bool speechEnded(const int16_t *chunk) {
  uint32_t now = millis();
  if (!vadOk || Vad::feed(chunk, AUDIO_CHUNK)) {
    speechMs += AUDIO_CHUNK * 1000 / MIC_RATE;
    lastSpeechAt = now;
  }
  bool heard = speechMs >= VAD_MIN_SPEECH_MS;
  if (heard && now - lastSpeechAt > VAD_END_SILENCE_MS) return true;
  if (!heard && now - recStartedAt > VAD_NO_SPEECH_MS) return true;
  return now - recStartedAt > VAD_MAX_MS;
}

// ---- the turn, as the link reports it (link.h) ----------------------------------

void Turn::thinking() {
  // the new turn was taken: whatever came before (cut-off music) is behind us
  srvState = Srv::THINKING;
  turnSpoke = dropTts = false;
}

void Turn::speaking() {
  srvState = Srv::SPEAKING;
  ttsOpen = turnSpoke = true;
  followUpDue = vadOk;                    // no VADNet: no way to hear a follow-up
  lastAnswerLen = 0;
}

void Turn::audio(const uint8_t *p, size_t n) {
  if (dropTts) return;
  if (Timer::ringing() && srvState == Srv::MUSIC) return;   // the server's music waits out the chimes
  if (srvState == Srv::MUSIC) AudioOut::push(p, n);   // the server's music: its own volume
  else AudioOut::pushVoice(p, n);
  if (srvState == Srv::SPEAKING && lastAnswer && lastAnswerLen + n <= LAST_ANSWER_BYTES) {
    memcpy(lastAnswer + lastAnswerLen, p, n);
    lastAnswerLen += n;
  }
}

void Turn::streamEnd() {
  ttsOpen = false;
  dropTts = false;
}

void Turn::music() {
  // music follows the short spoken reply in the same stream, until TTS_END
  srvState = Srv::MUSIC;
  ttsOpen = true;
  followUpDue = false;                    // no follow-up over music
}

void Turn::idle() {
  // idle without speech = nothing recognised: low "didn't catch that" tone
  if (srvState == Srv::THINKING && !turnSpoke && !dropTts && !quietMiss) AudioOut::beep(392, 150);
  quietMiss = false;
  srvState = Srv::IDLE;
  ttsOpen = dropTts = false;              // the old turn is over, whatever it was
}

void Turn::lost() {
  srvState = Srv::IDLE;
  ttsOpen = dropTts = recording = followUpDue = listening = false;
}

// ---- pre-roll -----------------------------------------------------------------
// The last PREROLL_CHUNKS of mic audio while waiting for a follow-up, sent ahead of the
// turn so the start of the request isn't lost to VADNet's detection lag.

int16_t preroll[PREROLL_CHUNKS][AUDIO_CHUNK];
int prerollPos = 0, prerollLen = 0;

static void keepPreroll(const int16_t *chunk) {
  memcpy(preroll[prerollPos], chunk, sizeof(preroll[0]));
  prerollPos = (prerollPos + 1) % PREROLL_CHUNKS;
  if (prerollLen < PREROLL_CHUNKS) prerollLen++;
}

static void sendPreroll() {                     // oldest first
  for (int i = 0; i < prerollLen; i++) {
    int k = (prerollPos - prerollLen + i + PREROLL_CHUNKS) % PREROLL_CHUNKS;
    Router::sendAudio(preroll[k], AUDIO_CHUNK);
  }
}

// ---- turns --------------------------------------------------------------------

static bool pttPressed() {
  static bool state = false, rawLast = false;
  static uint32_t rawAt = 0;
  bool raw = digitalRead(PIN_PTT) == LOW;
  if (raw != rawLast) {
    rawLast = raw;
    rawAt = millis();
  }
  if (raw != state && millis() - rawAt >= DEBOUNCE_MS) state = raw;
  return state;
}

static bool startTurn() {
  Timer::silence(false);                       // the turn resumes the music it paused itself
  if (!Router::connected()) {
    AudioOut::beep(294, 250);                // neither server nor cloud: low error tone
    return false;
  }
  if (srvState != Srv::IDLE) dropTts = true;  // barge-in: ignore the rest of the old answer
  Router::beginTurn();
  if (toneStep >= 0) {                         // a new turn also ends a running tone test
    toneStep = -1;
    AudioOut::setTone(PLAY_VOLUME, PLAY_HPF_HZ, PLAY_LIMIT);
  }
  AudioOut::flush();
  if (!listening) AudioOut::chime(1047, 150);  // "I'm listening" (a follow-up is already heard)
  followUpDue = listening = followTurn = false;
  recording = true;
  endNow = false;
  recStartedAt = lastSpeechAt = millis();
  speechMs = 0;
  return true;
}

// The wake word is listened for when nothing else is going on, and over music (startTurn
// then cuts the music off; the server pauses it and resumes after the request). Never
// during Jarvis's own answer (it says its name) or while a turn is in progress.
static bool wakeArmed() {
  static bool was = false;
  // a ringing timer: "Jarvis" silences it (heard over the chimes, as over music)
  bool quiet = (srvState == Srv::IDLE && !AudioOut::busy()) || Timer::ringing();
  bool armed = wakeOk && Router::connected() && !recording && !listening && !followUpDue &&
               (quiet || srvState == Srv::MUSIC) && toneStep < 0;
  bool music = srvState == Srv::MUSIC || Timer::ringing();
  if (wakeOk && music != wakeMusicThr) {        // only the threshold changes, not the audio input
    wakeMusicThr = music;
    Wake::setThreshold(music ? wakeThrMusic : wakeThr);
    Serial.printf("[wake] threshold %.3f (%s)\n", Wake::threshold(), music ? "music" : "quiet");
  }
  if (armed && !was) Wake::reset();            // start from clean detector state
  was = armed;
  return armed;
}

// ---- follow-up ----------------------------------------------------------------
// Listening is armed FOLLOWUP_GAP_MS after the answer has played out. Audio is held in
// a short pre-roll ring until VADNet hears speech, so nothing is sent (and no "didn't
// catch that") when the user stays silent; the pre-roll keeps the first syllable.

uint32_t listenStartedAt = 0;

// Returns true when a follow-up turn has just started (pre-roll already sent).
static bool followUp(const int16_t *chunk) {
  static uint32_t idleSince = 0;
  static int run = 0;                          // ms of speech in a row
  uint32_t now = millis();
  bool answerOver = srvState == Srv::IDLE && !ttsOpen && !AudioOut::busy() && !recording;
  if (!listening) {
    if (!followUpDue || !vadOk || toneStep >= 0 || !answerOver) {
      idleSince = now;
      return false;
    }
    if (now - idleSince < FOLLOWUP_GAP_MS) return false;
    followUpDue = false;
    listening = true;
    listenStartedAt = now;
    prerollLen = 0;
    run = 0;
    Vad::reset();
  }
  keepPreroll(chunk);
  bool speech = Vad::feed(chunk, AUDIO_CHUNK) && now - listenStartedAt >= FOLLOWUP_SETTLE_MS;
  run = speech ? run + AUDIO_CHUNK * 1000 / MIC_RATE : 0;
  if (run >= FOLLOWUP_TRIGGER_MS) {
    Serial.printf("[follow] speech after %u ms\n", (unsigned)(now - listenStartedAt));
    if (!startTurn()) return false;
    sendPreroll();
    followTurn = true;
    speechMs = run;                            // the speech that started it counts
    return true;
  }
  if (now - listenStartedAt > FOLLOWUP_MS) {
    Serial.println("[follow] silence, back to the wake word");
    listening = false;
  }
  return false;
}

// ---- wake word tuning (USB serial) --------------------------------------------
// To find the lowest usable threshold without reflashing. Both settings are kept in NVS,
// as opening the USB port from the PC resets the board.
//   t 0.30     set the wake word threshold      t      reset it to WAKE_THRESHOLD
//   tm 0.55    threshold over music             tm     reset it to WAKE_THRESHOLD_MUSIC
//   test 1     test mode: a hit only blinks white, beeps and is logged; test 0 = normal
// And for testing the cloud mode without speaking:
//   ask Который час?   a typed request (cloud mode only; UTF-8)
//   mode cloud         use the cloud even with the server up (until reset); mode auto = back
//   bat                battery reading; "bat 3.97" = calibrate to the multimeter at OUT+, "bat 0" = undo
//   setup              open the Wi-Fi setup point now (net.cpp)

static void applyWakeSettings() {
  wakeThr = prefs.getFloat("wake_thr", WAKE_THRESHOLD);
  wakeThrMusic = prefs.getFloat("wake_thr_m", WAKE_THRESHOLD_MUSIC);
  Wake::setThreshold(wakeMusicThr ? wakeThrMusic : wakeThr);
  wakeTest = prefs.getBool("wake_test", false);
  Serial.printf("[wake] threshold %.3f%s, over music %.3f%s, test mode %s\n",
                wakeThr, wakeThr == WAKE_THRESHOLD ? " (default)" : " (from NVS)",
                wakeThrMusic, wakeThrMusic == WAKE_THRESHOLD_MUSIC ? " (default)" : " (from NVS)",
                wakeTest ? "ON" : "off");
}

static void serialCommands() {
  static char line[200];
  static int len = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') {
      if (len < (int)sizeof(line) - 1) line[len++] = c;
      continue;
    }
    if (!len) continue;
    line[len] = 0;
    len = 0;
    if (!strncmp(line, "ask ", 4)) {
      if (recording || listening) Serial.printf("[cmd] ask: busy (%s)\n", recording ? "recording" : "listening");
      else if (!Router::ask(line + 4)) Serial.println("[cmd] ask: cloud mode only");
      else {
        if (srvState != Srv::IDLE) dropTts = true;
        AudioOut::flush();
      }
      continue;
    }
    if (!strncmp(line, "light ", 6)) {        // testing the relay: "light on", "light off", "light ?"
      String err;
      if (!strcmp(line + 6, "?")) Tuya::state(err);
      else Tuya::set(!strcmp(line + 6, "on"), err);
      continue;
    }
    // testing: download speed from an http:// URL for 10 s (blocks); "net <url> 40" = paced, 40 KB/s
    if (!strncmp(line, "net ", 4)) {
      char *sp = strchr(line + 4, ' ');
      int pace = sp ? atoi(sp + 1) : 0;
      if (sp) *sp = 0;
      HTTPClient http;
      http.begin(line + 4);
      int code = http.GET();
      NetworkClient *s = http.getStreamPtr();
      static uint8_t buf[4096];
      uint32_t t0 = millis(), got = 0, gap = 0, last = t0;
      while (code == 200 && millis() - t0 < (pace ? 30000 : 10000) && s->connected()) {
        if (pace && got > (millis() - t0) * pace + 64 * 1024) {   // 64 KB ahead, then at the pace
          delay(5);
          continue;
        }
        int n = s->read(buf, sizeof(buf));
        if (n > 0) {
          got += n;
          gap = max(gap, millis() - last);
          last = millis();
        } else delay(1);
      }
      Serial.printf("[net] HTTP %d: %u KB in %u ms = %u KB/s, longest gap %u ms, Wi-Fi %d dBm\n", code,
                    (unsigned)(got / 1024), (unsigned)(millis() - t0), (unsigned)(got / max(1UL, millis() - t0)),
                    (unsigned)gap, (int)WiFi.RSSI());
      http.end();
      continue;
    }
    if (!strncmp(line, "bat", 3)) {
      Battery::command(line + 3);
      continue;
    }
    if (!strcmp(line, "setup")) {              // the setup point without waiting for a Wi-Fi outage
      Net::startPortal();
      continue;
    }
    if (!strncmp(line, "mode ", 5)) {
      Router::forceCloud(!strcmp(line + 5, "cloud"));
      continue;
    }
    if (!strncmp(line, "test", 4)) {
      prefs.putBool("wake_test", atoi(line + 4) != 0);
      wakeHits = 0;
    } else if (!strncmp(line, "tm", 2)) {
      float t = atof(line + 2);
      if (t > 0 && t < 1) prefs.putFloat("wake_thr_m", t);
      else prefs.remove("wake_thr_m");
    } else if (line[0] == 't') {
      float t = atof(line + 1);
      if (t > 0 && t < 1) prefs.putFloat("wake_thr", t);
      else prefs.remove("wake_thr");
      wakeHits = 0;
    } else {
      Serial.printf("[cmd] unknown: %s\n", line);
      continue;
    }
    applyWakeSettings();
  }
}

// ---- tone test ----------------------------------------------------------------
// BOOT: replay the last answer with each variant below, to pick volume / high-pass
// by ear (see hardware/audio-distortion.md). Before every variant N short beeps
// announce its number, so the listener can name the best one.

struct Tone { int vol, hpf, limit; };
// Volume ladder at the current high-pass, after the amp finally got 5 V (IN-OUT jumper, 2026-11-10).
// Goes to 100% (about 2.5 W into 4 Ohm at 4.7 V): only for a speaker rated 3 W or more.
const Tone TONES[] = {{60, 150, 0}, {70, 150, 0}, {80, 150, 0}, {90, 150, 0}, {100, 150, 0}};
const int TONE_COUNT = sizeof(TONES) / sizeof(TONES[0]);
const Tone TONE_ANNOUNCE = {10, 300, 0};    // beeps at a fixed, safe level
bool toneAnnounced = false;

static bool bootPressed() {
  static bool state = false, rawLast = false;
  static uint32_t rawAt = 0;
  bool raw = digitalRead(0) == LOW;
  if (raw != rawLast) {
    rawLast = raw;
    rawAt = millis();
  }
  bool was = state;
  if (raw != state && millis() - rawAt >= DEBOUNCE_MS) state = raw;
  return state && !was;
}

static void toneTest() {
  if (bootPressed() && !recording) {
    if (toneStep >= 0 || lastAnswerLen == 0) {        // second press stops; no answer yet -> error
      toneStep = -1;
      AudioOut::flush();
      AudioOut::setTone(PLAY_VOLUME, PLAY_HPF_HZ, PLAY_LIMIT);
      if (lastAnswerLen == 0) AudioOut::beep(294, 250);
      return;
    }
    Serial.printf("[tone] test: %d variants, answer %u ms\n", TONE_COUNT,
                  (unsigned)(lastAnswerLen * 500 / AudioOut::rate()));
    toneStep = 0;
    toneAnnounced = false;
  }
  if (toneStep < 0 || AudioOut::busy()) return;       // each phase starts after the last one played out
  if (toneStep == TONE_COUNT) {
    toneStep = -1;
    AudioOut::setTone(PLAY_VOLUME, PLAY_HPF_HZ, PLAY_LIMIT);
    Serial.println("[tone] done");
    return;
  }
  const Tone &t = TONES[toneStep];
  if (!toneAnnounced) {
    AudioOut::setTone(TONE_ANNOUNCE.vol, TONE_ANNOUNCE.hpf, TONE_ANNOUNCE.limit);
    for (int i = 0; i <= toneStep; i++) {
      AudioOut::beep(1200, 70, 24000);         // TONE_ANNOUNCE is only 10%: keep the old level
      AudioOut::silence(150);
    }
    AudioOut::silence(400);
    toneAnnounced = true;
  } else {
    Serial.printf("[tone] variant %d: volume %d%%, high-pass %d Hz, limit %d%%\n", toneStep + 1,
                  t.vol, t.hpf, t.limit);
    AudioOut::setTone(t.vol, t.hpf, t.limit);
    AudioOut::push(lastAnswer, lastAnswerLen);
    toneStep++;
    toneAnnounced = false;
  }
}

// ---- status LED ---------------------------------------------------------------

static void showStatus() {
  bool blink = (millis() / 400) % 2;
  if (Net::portalActive()) Led::breathe(0, BREATHE_MS, 0, 30, 30);       // cyan: setup point
  else if (WiFi.status() != WL_CONNECTED) Led::solid(blink ? 40 : 0, 0, 0);
  else if (!Router::connected()) Led::breathe(0, BREATHE_MS, 30, 20, 0);   // yellow, no pause
  else if (Timer::ringing()) Led::alarm();
  else if (wakeHitAt && millis() - wakeHitAt < 300) Led::solid(40, 40, 40);  // test-mode hit
  else if (recording) Led::scanner();
  else if (listening) Led::solid(8, 0, 0);
  else if (AudioOut::busy() && srvState == Srv::MUSIC) Led::music(AudioOut::level());
  else if (AudioOut::busy()) Led::mouth(AudioOut::level());
  else if (srvState == Srv::THINKING) Led::scan();
  else {                                                                // idle
    if (srvState == Srv::IDLE && wakeOk && Router::mode() == Router::Mode::CLOUD)
      Led::breathe(BREATHE_DARK_MS, BREATHE_MS, 0, 8, 40);              // blue: cloud
    else if (srvState == Srv::IDLE && wakeOk) Led::breathe(BREATHE_DARK_MS, BREATHE_MS, 22, 0, 30);
    else Led::solid(0, 0, 0);
    if (Battery::low()) Led::blinkEdge(BAT_LED_PIXEL, BAT_LED_MS, BAT_LED_RED);   // low charge
  }
}

// -------------------------------------------------------------------------------

void setup() {
  Serial.setTxBufferSize(4096);             // with no TX timeout, whatever doesn't fit is dropped
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);                 // never stall the audio loop when no one reads USB
  Battery::begin();                         // a flat battery: back to sleep from here
  pinMode(PIN_PTT, INPUT_PULLUP);
  pinMode(0, INPUT_PULLUP);                 // BOOT button: tone test
  // The on-board WS2812 keeps its last colour across a reset (no power cycle): switch it
  // off and free its RMT channel, the strip needs all four memory blocks
  rgbLedWrite(48, 0, 0, 0);
  rmtDeinit(48);
  if (!Led::begin(PIN_RGB)) Serial.println("ERROR: LED strip RMT init failed");
  Led::solid(8, 8, 8);
  delay(500);
  snprintf(terminalId, sizeof(terminalId), "esp32-%06llx", ESP.getEfuseMac() & 0xFFFFFF);
  Serial.printf("\nJarvis %s, id %s, reset reason %d\n", FW_VERSION, terminalId, (int)esp_reset_reason());
  Settings::begin();                        // before anything that connects somewhere

  lastAnswer = (uint8_t *)ps_malloc(LAST_ANSWER_BYTES);
  if (!AudioOut::begin(DEFAULT_TTS_RATE) || !lastAnswer) Serial.println("ERROR: PSRAM allocation failed");
  mic.setPins(MIC_BCLK, MIC_WS, -1, MIC_DIN, -1);
  if (!mic.begin(I2S_MODE_STD, MIC_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO))
    Serial.println("ERROR: mic I2S begin failed");
  wakeOk = Wake::begin();
  if (!wakeOk) Serial.println("[wake] no model in the 'model' partition: button only (see terminal_models/README.md)");
  prefs.begin("jarvis");
  Led::setMusicEffect(prefs.getUChar("led_fx", 0));
  Led::setBrightness(prefs.getUChar("led_bright", BRIGHTNESS_DEFAULT));
  if (wakeOk) applyWakeSettings();
  if (!(vadOk = Vad::begin())) Serial.println("[vad] no vadnet model: turns run to the time cap or a second press");

  Net::begin(terminalId);
  configTzTime(TIMEZONE, "pool.ntp.org", "time.google.com");  // the cloud is told the date and time
  if (!Router::begin(terminalId)) Serial.println("ERROR: PSRAM allocation failed (links)");
}

void loop() {
  static int16_t frame[AUDIO_CHUNK * AUDIO_FRAME_CHUNKS];
  static int filled = 0;
  static bool pttWas = false;
  static wl_status_t lastWifi = WL_IDLE_STATUS;

  wl_status_t w = WiFi.status();
  if (w != lastWifi) {
    lastWifi = w;
    if (w == WL_CONNECTED) Serial.printf("Wi-Fi: up, IP %s\n", WiFi.localIP().toString().c_str());
    else Serial.printf("Wi-Fi: status %d\n", w);
  }

  Net::loop();
  if (Net::portalActive()) {                  // setup point: only the page, the button and the battery
    bool ptt = pttPressed();
    if (ptt && !pttWas) Net::leavePortal();
    pttWas = ptt;
    serialCommands();
    Battery::loop(!AudioOut::busy());
    showStatus();
    delay(5);
    return;
  }

  Router::loop(srvState == Srv::IDLE && !ttsOpen && !recording && !listening && !AudioOut::busy());

  // The mic is read all the time: the wake word needs a continuous stream, and the DMA
  // never holds stale audio when a turn starts.
  int16_t chunk[AUDIO_CHUNK];
  readMic(chunk);

  bool ptt = pttPressed();
  if (ptt && !pttWas) {
    if (Net::offered()) Net::startPortal();  // no Wi-Fi and the terminal has offered the setup
    else if (Timer::ringing()) Timer::silence();  // a ringing timer: the button only silences it
    else if (recording) endNow = true;            // second press: send right away
    else {                                     // over music too: like "Jarvis", the server pauses it
      listening = false;                       // the button wins over a pending follow-up
      Serial.printf("[button] turn%s\n", srvState == Srv::MUSIC ? " over music" : "");
      if (startTurn()) filled = 0;
    }
  }
  pttWas = ptt;

  Ota::checkRollback();
  if (Ota::pending() && srvState == Srv::IDLE && !recording && !listening && !followUpDue &&
      !AudioOut::busy() && toneStep < 0) {
    Led::absorb(0);                            // blue lights run into the centre: updating (~15 s, then reboots)
    Ota::install();                            // back here only if it failed
  }

  if (wakeArmed()) {
    if (Wake::feed(chunk, AUDIO_CHUNK)) {
      if (wakeTest) {
        wakeHitAt = millis();
        Serial.printf("[wake-test] hit #%u at %.1f min, threshold %.3f\n", (unsigned)++wakeHits,
                      millis() / 60000.0f, Wake::threshold());
        AudioOut::beep(1320, 40, 6000);
      } else {
        Serial.printf("[wake] '%s'%s\n", Wake::word(), srvState == Srv::MUSIC ? " over music" : "");
        if (startTurn()) filled = 0;
      }
    }
  } else if (followUp(chunk)) {
    filled = 0;
    return;                                    // this chunk went out with the pre-roll
  }

  if (recording) {
    memcpy(frame + filled, chunk, sizeof(chunk));
    filled += AUDIO_CHUNK;
    bool end = speechEnded(chunk) || endNow;
    if (filled == AUDIO_CHUNK * AUDIO_FRAME_CHUNKS || end) {
      Router::sendAudio(frame, filled);
      filled = 0;
    }
    if (end) {
      Serial.printf("[vad] end after %u ms (speech %d ms%s)\n", (unsigned)(millis() - recStartedAt),
                    speechMs, endNow ? ", button" : "");
      // the button means "send it" even when VADNet heard nothing
      bool heard = speechMs >= (followTurn ? FOLLOWUP_MIN_SPEECH_MS : VAD_MIN_SPEECH_MS) || endNow || !vadOk;
      if (followTurn && !heard) {
        Serial.println("[follow] too little speech: noise, dropped");
        quietMiss = true;
      }
      Router::endTurn(heard);
      recording = endNow = followTurn = false;
    }
  }
  Timer::loop(!recording && (srvState == Srv::IDLE || srvState == Srv::MUSIC) && !ttsOpen && toneStep < 0);
  if (Timer::ringing()) listening = followUpDue = false;   // no follow-up over the chimes
  serialCommands();
  toneTest();
  Battery::loop(srvState == Srv::IDLE && !ttsOpen && !recording && !listening && !followUpDue &&
                !AudioOut::busy() && toneStep < 0);
  showStatus();
}
