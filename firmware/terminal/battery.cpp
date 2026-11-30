#include "battery.h"
#include <WiFi.h>
#include <Preferences.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include "config.h"
#include "audio_out.h"
#include "led.h"
#include "music.h"
#include "phrases.h"

namespace {

// Set before a sleep for a flat battery; survives deep sleep, not a power-off
RTC_DATA_ATTR bool sleptFlat = false;

Preferences prefs;          // NVS "bat_cal"
float cal = 1.0f;           // multimeter volts / our reading
bool there = false;
float smooth = 0;           // volts, exponential average
uint32_t sampledAt = 0, lowSince = 0;
bool warned = false;        // "садится" said; again only after the cells were charged

// Li-ion under the terminal's light load (0.1-0.3 A from two cells in parallel): volts -> %
struct Point { float v; int pct; };
const Point CURVE[] = {{4.15f, 100}, {4.10f, 95}, {4.00f, 85}, {3.90f, 72}, {3.80f, 57}, {3.72f, 42},
                       {3.65f, 28}, {3.55f, 14}, {3.45f, 7}, {3.30f, 2}, {3.20f, 0}};
const int CURVE_N = sizeof(CURVE) / sizeof(CURVE[0]);

// The cells' volts: BAT_READS readings of the divider's middle, x2 for the divider, calibrated
float sample() {
  uint32_t mv = 0;
  for (int i = 0; i < BAT_READS; i++) mv += analogReadMilliVolts(PIN_BAT);
  return mv / (float)BAT_READS * BAT_DIVIDER / 1000.0f * cal;
}

void say(const int16_t *phrase, size_t bytes) {
  AudioOut::setRate(PHRASE_RATE);
  AudioOut::pushVoice((const uint8_t *)phrase, bytes);
}

// Deep sleep until reset or the timer: the strip dark, the amp held off, Wi-Fi down. On the
// timer begin() looks whether the cells are being charged.
// strip = the LED strip is running (not yet at start-up: it is still dark from the last sleep).
[[noreturn]] void sleepNow(bool strip) {
  sleptFlat = true;
  if (strip) {
    Led::clear();
    Led::show();
  }
  pinMode(AMP_SD, OUTPUT);
  digitalWrite(AMP_SD, LOW);                 // its board pulls SD up: it would play noise all night
  gpio_hold_en((gpio_num_t)AMP_SD);
  gpio_deep_sleep_hold_en();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  Serial.flush();
  esp_sleep_enable_timer_wakeup((uint64_t)BAT_SLEEP_CHECK_MIN * 60 * 1000000ULL);
  esp_deep_sleep_start();
}

}  // namespace

void Battery::begin() {
  gpio_hold_dis((gpio_num_t)AMP_SD);         // held low through the sleep
  gpio_deep_sleep_hold_dis();
  analogSetPinAttenuation(PIN_BAT, ADC_11db);  // up to ~3.1 V at the pin
  prefs.begin("jarvis");
  cal = prefs.getFloat("bat_cal", 1.0f);
  smooth = sample();
  sampledAt = millis();
  there = smooth >= BAT_PRESENT_V;
  bool wasFlat = sleptFlat;
  sleptFlat = false;
  if (there && ((wasFlat && smooth < BAT_WAKE_V) || smooth <= BAT_SLEEP_V)) {
    // a rested flat cell climbs back to ~3.4 V: only a charge brings it over BAT_WAKE_V
    Serial.printf("[bat] %.2f V: still flat, sleeping %d min more\n", smooth, BAT_SLEEP_CHECK_MIN);
    sleepNow(false);
  }
  if (there) Serial.printf("[bat] %.2f V, %d%%%s\n", smooth, percent(), cal != 1.0f ? " (calibrated)" : "");
  else Serial.printf("[bat] no battery (%.2f V at the divider): no charge level\n", smooth);
}

void Battery::loop(bool idle) {
  uint32_t now = millis();
  if (now - sampledAt < BAT_SAMPLE_MS) return;
  sampledAt = now;
  float v = sample();
  bool was = there;
  there = v >= BAT_PRESENT_V;
  if (there != was) {
    Serial.printf("[bat] %s (%.2f V)\n", there ? "battery found" : "battery gone", v);
    smooth = v;
  }
  if (!there) return;
  smooth += (v - smooth) * BAT_SMOOTH;       // music peaks sag the cells: the average decides

  if (smooth >= BAT_LOW_V + BAT_REARM_V) warned = false;
  if (!warned && smooth <= BAT_LOW_V && idle) {
    warned = true;
    Serial.printf("[bat] %.2f V: low\n", smooth);
    say(PHRASE_BAT_LOW, sizeof(PHRASE_BAT_LOW));
  }

  lowSince = smooth <= BAT_SLEEP_V ? (lowSince ? lowSince : now) : 0;
  if (lowSince && now - lowSince >= BAT_SLEEP_HOLD_MS) {
    Serial.printf("[bat] %.2f V: flat, going to sleep\n", smooth);
    if (Music::on()) Music::stop();
    AudioOut::flush();
    say(PHRASE_BAT_SLEEP, sizeof(PHRASE_BAT_SLEEP));
    uint32_t t0 = millis();
    while (AudioOut::busy() && millis() - t0 < 6000) delay(20);
    sleepNow(true);
  }
}

bool Battery::present() { return there; }

float Battery::volts() { return there ? smooth : 0; }

int Battery::percent() {
  if (!there) return -1;
  if (smooth >= CURVE[0].v) return 100;
  for (int i = 1; i < CURVE_N; i++)
    if (smooth >= CURVE[i].v) {
      const Point &a = CURVE[i - 1], &b = CURVE[i];
      return b.pct + (int)lroundf((smooth - b.v) / (a.v - b.v) * (a.pct - b.pct));
    }
  return 0;
}

bool Battery::low() {
  static bool was = false;
  int p = percent();
  if (BAT_LED_PCT <= 0 || p < 0) was = false;
  else if (p <= BAT_LED_PCT) was = true;
  else if (p > BAT_LED_PCT + 5) was = false;
  return was;
}

String Battery::describe() {
  if (!there) return "Батарея не подключена или её заряд не измеряется.";
  char buf[240];
  snprintf(buf, sizeof(buf),
           "Заряд батареи примерно %d%%, напряжение %.2f В. Если терминал сейчас на зарядке от сети, "
           "цифра завышена: точнее видно без кабеля.%s",
           percent(), smooth, percent() <= 15 ? " Батарею пора зарядить." : "");
  return buf;
}

void Battery::command(const char *arg) {
  while (*arg == ' ') arg++;
  if (*arg) {
    float want = atof(arg);
    if (want <= 0) {
      cal = 1.0f;
      prefs.remove("bat_cal");
    } else {
      float raw = sample() / cal;
      if (raw < BAT_PRESENT_V / 2) {
        Serial.println("[bat] nothing at the divider: can't calibrate");
        return;
      }
      cal = want / raw;
      prefs.putFloat("bat_cal", cal);
    }
    smooth = sample();
    there = smooth >= BAT_PRESENT_V;
  }
  Serial.printf("[bat] now %.3f V, smoothed %.3f V, %d%%, calibration x%.4f%s\n", sample(), smooth, percent(),
                cal, there ? "" : ", no battery");
}
