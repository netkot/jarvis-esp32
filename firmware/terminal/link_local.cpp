#include "link_local.h"
#include <ArduinoJson.h>
#include <Preferences.h>
#include "config.h"
#include "settings.h"
#include "ws_client.h"
#include "audio_out.h"
#include "led.h"
#include "ota.h"
#include "link.h"
#include "battery.h"
#include "timer.h"

namespace {

// Protocol frame types (server/protocol.py)
enum : uint8_t { HELLO = 0x01, AUDIO = 0x02, END = 0x03, STOP = 0x04, BATTERY = 0x05, TIMERS = 0x06,
                 STATE = 0x10, TTS_AUDIO = 0x11, TTS_END = 0x12, TEXT = 0x13, OTA = 0x14, LED = 0x15, VOICE = 0x16, TIMER = 0x17 };

NetworkClient tcp;
WsClient ws(tcp);
const char *terminalId = "";
int musicVolume = -1;      // last music volume from the server, %, kept in NVS (-1 = never set)
uint32_t endSentAt = 0;    // END sent and no frame back yet (0 = not waiting)
uint32_t lastPing = 0;
uint32_t batterySentAt = 0;
int batterySent = -2;      // percent last sent (-1 = "no battery"), -2 = nothing sent on this link
uint32_t timersSent = 0;   // Timer::version() last reported (0 = nothing on this link)
Preferences prefs;         // NVS: music volume, LED settings

void sendFrame(uint8_t type, const uint8_t *payload = nullptr, size_t len = 0) {
  ws.send(WsClient::BINARY, &type, 1, payload, len);
}

// The charge, for "сколько заряда" (server/battery.py): on connect, on a change, and now and then.
void sendBattery() {
  int pct = Battery::percent();
  if (pct == batterySent && millis() - batterySentAt < BATTERY_REPORT_MS) return;
  char buf[64];
  int len = pct < 0 ? snprintf(buf, sizeof(buf), "{\"present\":false}")
                    : snprintf(buf, sizeof(buf), "{\"present\":true,\"volts\":%.2f,\"percent\":%d}",
                               Battery::volts(), pct);
  sendFrame(BATTERY, (const uint8_t *)buf, len);
  batterySent = pct;
  batterySentAt = millis();
}

// The timers, for "сколько осталось" (server/timer.py): on connect and after every change.
void sendTimers() {
  if (Timer::version() == timersSent) return;
  String j = "{\"left\":[";
  for (int i = 0; i < Timer::count(); i++) j += (i ? "," : "") + String(Timer::left(i));
  j += String("],\"ringing\":") + (Timer::ringing() ? "true}" : "false}");
  sendFrame(TIMERS, (const uint8_t *)j.c_str(), j.length());
  timersSent = Timer::version();
}

void onMessage(uint8_t opcode, const uint8_t *data, size_t len) {
  endSentAt = 0;                          // the server is alive
  if (opcode != WsClient::BINARY || len == 0) return;
  const uint8_t *p = data + 1;
  size_t n = len - 1;
  switch (data[0]) {
    case TTS_AUDIO:
      Turn::audio(p, n);
      break;
    case TTS_END:
      Turn::streamEnd();
      break;
    case STATE: {
      JsonDocument doc;
      if (deserializeJson(doc, p, n)) break;
      const char *st = doc["state"] | "idle";
      AudioOut::setRate(doc["tts_rate"] | 0);
      if (!strcmp(st, "thinking")) Turn::thinking();
      else if (!strcmp(st, "speaking")) Turn::speaking();
      else if (!strcmp(st, "music")) {
        int vol = doc["volume"] | -1;         // the server's music volume: remembered across power-offs
        if (vol >= 0 && vol != musicVolume) {
          musicVolume = vol;
          prefs.putUChar("music_vol", vol);
          Serial.printf("[music] volume %d%% saved\n", vol);
        }
        Turn::music();
      } else Turn::idle();
      break;
    }
    case LED: {                               // strip settings by voice (server/led.py), kept in NVS
      JsonDocument doc;
      if (deserializeJson(doc, p, n)) break;
      if (doc["effect"] == "next") {          // "переключи эффект"
        Led::setMusicEffect(Led::musicEffect() + 1);
        prefs.putUChar("led_fx", Led::musicEffect());
        Serial.printf("[led] music effect: %s\n", Led::musicEffectName());
      }
      if (doc["brightness"].is<int>()) {      // "яркость эффектов 50%"
        Led::setBrightness(doc["brightness"]);
        prefs.putUChar("led_bright", Led::brightness());
        Serial.printf("[led] brightness %d%%\n", Led::brightness());
      }
      break;
    }
    case VOICE: {                             // voice volume by voice (server/music.py voice_command)
      JsonDocument doc;
      if (deserializeJson(doc, p, n)) break;
      if (doc["volume"].is<int>()) Serial.printf("[voice] volume %d%%\n", AudioOut::setVoice(doc["volume"]));
      break;
    }
    case TIMER: {                             // "поставь таймер на 5 минут" (server/timer.py)
      JsonDocument doc;
      if (deserializeJson(doc, p, n)) break;
      if (doc["add"].is<uint32_t>()) Timer::add(doc["add"]);
      if (doc["cancel"] == true) Timer::cancel();
      break;
    }
    case OTA:                                 // installed in loop() once the terminal is idle
      Ota::offer(p, n);
      break;
    case TEXT: {
      JsonDocument doc;
      if (deserializeJson(doc, p, n)) break;
      Serial.printf("%s: %s\n", (const char *)(doc["role"] | "?"), (const char *)(doc["text"] | ""));
      break;
    }
  }
}

}  // namespace

bool LinkLocal::begin(const char *id) {
  terminalId = id;
  prefs.begin("jarvis");
  if (prefs.isKey("music_vol")) musicVolume = prefs.getUChar("music_vol");
  return ws.begin();
}

bool LinkLocal::connect() {
  if (!ws.connect(Settings::serverHost(), SERVER_PORT, "/", CONNECT_TIMEOUT_MS)) return false;
  if (prefs.isKey("music_vol")) musicVolume = prefs.getUChar("music_vol");   // the cloud's radio may have changed it
  char hello[160];
  int len = snprintf(hello, sizeof(hello), "{\"terminal_id\":\"%s\",\"fw\":\"%s\"", terminalId, FW_VERSION);
  if (musicVolume >= 0)                        // the server's player starts from it
    len += snprintf(hello + len, sizeof(hello) - len, ",\"volume\":%d", musicVolume);
  len += snprintf(hello + len, sizeof(hello) - len, ",\"voice\":%d}", AudioOut::voice());
  sendFrame(HELLO, (const uint8_t *)hello, len);
  Ota::confirm();                              // a fresh OTA image works: keep it
  endSentAt = 0;
  batterySent = -2;
  sendBattery();
  timersSent = 0;
  sendTimers();
  Serial.printf("[link] connected to ws://%s:%u\n", Settings::serverHost(), SERVER_PORT);
  return true;
}

bool LinkLocal::connected() { return ws.connected(); }

void LinkLocal::close() { ws.close(); }

void LinkLocal::poll() {
  if (!ws.connected()) return;
  bool noReply = endSentAt && millis() - endSentAt > REPLY_TIMEOUT_MS;
  if (noReply || ws.idleMs() > DEAD_IDLE_MS) {
    Serial.printf("[link] server silent (%s), reconnecting\n", noReply ? "no reply" : "idle");
    ws.close();
    return;
  }
  if (ws.idleMs() > PING_IDLE_MS && millis() - lastPing > PING_IDLE_MS) {
    ws.send(WsClient::PING, nullptr, 0);
    lastPing = millis();
  }
  sendBattery();
  sendTimers();
  ws.poll(onMessage);
}

void LinkLocal::sendAudio(const int16_t *pcm, size_t samples) {
  sendFrame(AUDIO, (const uint8_t *)pcm, samples * 2);
}

void LinkLocal::endTurn() {
  sendFrame(END);
  endSentAt = millis();
}
