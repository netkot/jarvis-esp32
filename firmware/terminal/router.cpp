#include "router.h"
#include <WiFi.h>
#include "config.h"
#include "settings.h"
#include "audio_out.h"
#include "link.h"
#include "link_local.h"
#include "link_cloud.h"
#include "phrases.h"
#include "music.h"

namespace {

Router::Mode current = Router::Mode::NONE;
bool announced = false;                    // the start-up phrase has been said
uint32_t cloudTriedAt = 0;
bool cloudForced = false;                  // serial "mode cloud": the server is ignored

// The probe task tries a plain TCP connect to the server while we're not on it: from the
// loop, a PC that is off would block the mic for CONNECT_TIMEOUT_MS on every try.
volatile bool probeWanted = true;
volatile bool serverSeen = false;          // the server's port answered
volatile bool probed = false;              // at least one probe has finished

void probeTask(void *) {
  for (;;) {
    if (!probeWanted || serverSeen || cloudForced || WiFi.status() != WL_CONNECTED) {
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
    NetworkClient c;
    bool up = c.connect(Settings::serverHost(), SERVER_PORT, CONNECT_TIMEOUT_MS);
    c.stop();
    serverSeen = up;
    probed = true;
    vTaskDelay(pdMS_TO_TICKS(LOCAL_PROBE_MS));
  }
}

void say(const int16_t *phrase, size_t bytes) {
  AudioOut::setRate(PHRASE_RATE);
  AudioOut::pushVoice((const uint8_t *)phrase, bytes);
}

void connectedSignal(Router::Mode m) {
  if (!announced) {                        // at start-up: say which way we're connected
    announced = true;
    if (m == Router::Mode::LOCAL) say(PHRASE_LOCAL, sizeof(PHRASE_LOCAL));
    else say(PHRASE_CLOUD, sizeof(PHRASE_CLOUD));
  } else if (m == Router::Mode::LOCAL) {
    AudioOut::chime(880, 180);
    AudioOut::chime(1320, 300);
  } else {                                 // cloud: the same rise, a fifth lower
    AudioOut::chime(587, 180);
    AudioOut::chime(880, 300);
  }
}

void linkLost(const char *what) {
  Serial.printf("[link] %s lost\n", what);
  Turn::lost();
  AudioOut::chime(523, 300);
  current = Router::Mode::NONE;
}

}  // namespace

bool Router::begin(const char *terminalId) {
  bool ok = LinkLocal::begin(terminalId) && LinkCloud::begin();
  xTaskCreatePinnedToCore(probeTask, "probe", 4096, nullptr, 1, nullptr, 0);
  if (!LinkCloud::available()) Serial.println("[cloud] no OpenAI key: no cloud mode");
  return ok;
}

void Router::loop(bool idle) {
  if (current == Mode::LOCAL) {
    LinkLocal::poll();
    if (LinkLocal::connected()) return;
    linkLost("server");
    serverSeen = false;
    probeWanted = true;
    return;
  }
  if (current == Mode::CLOUD) {
    LinkCloud::poll();
    if (int end = Music::finished()) {     // as the server's music ending; a dead station with a tone
      Turn::idle();
      if (end == 2) AudioOut::chime(523, 300);
    }
    if (!LinkCloud::connected()) {
      linkLost("cloud");
      if (Music::resume()) Turn::music();  // music doesn't need the link; a turn it waited for is gone
      cloudTriedAt = 0;                    // reconnect at once; CLOUD_RETRY_MS only between failures
      return;
    }
    // Under music there is no idle moment, but no turn either: the session is kept alive,
    // and the cloud is left for the server only once the music is off.
    bool music = Music::playing();
    if (!idle && !music) return;
    if (!serverSeen || music) {
      LinkCloud::housekeep();
      return;
    }
    Serial.println("[link] the server is back: leaving the cloud");
    Music::stop();
    LinkCloud::close();
    current = Mode::NONE;
  }

  if (WiFi.status() != WL_CONNECTED) return;
  if (serverSeen) {
    if (LinkLocal::connect()) {
      current = Mode::LOCAL;
      probeWanted = false;
      connectedSignal(current);
      return;
    }
    serverSeen = false;                    // the probe looks again
  }
  // Not before the PC has been looked for: at start-up the cloud would win the race
  if (!probed || !LinkCloud::available()) return;
  if (cloudTriedAt && millis() - cloudTriedAt < CLOUD_RETRY_MS) return;
  cloudTriedAt = millis();
  if (LinkCloud::connect()) {
    current = Mode::CLOUD;
    cloudTriedAt = 0;
    connectedSignal(current);
  }
}

Router::Mode Router::mode() { return current; }

bool Router::connected() { return current != Mode::NONE; }

void Router::beginTurn() {
  if (current == Mode::CLOUD) LinkCloud::beginTurn();
}

void Router::sendAudio(const int16_t *pcm, size_t samples) {
  if (current == Mode::LOCAL) LinkLocal::sendAudio(pcm, samples);
  else if (current == Mode::CLOUD) LinkCloud::sendAudio(pcm, samples);
}

void Router::endTurn(bool heard) {
  if (current == Mode::LOCAL) LinkLocal::endTurn();
  else if (current == Mode::CLOUD) LinkCloud::endTurn(heard);
}

bool Router::ask(const char *text) {
  return current == Mode::CLOUD && LinkCloud::ask(text);
}

void Router::forceCloud(bool on) {
  cloudForced = on;
  serverSeen = false;
  probed = true;
  cloudTriedAt = 0;
  if (on && current == Mode::LOCAL) {      // dropped as if the server had gone
    LinkLocal::close();
  }
  probeWanted = !on;
  Serial.printf("[link] mode %s\n", on ? "cloud (server ignored)" : "auto");
}
