#include "timer.h"
#include "config.h"
#include "audio_out.h"
#include "music.h"
#include "link.h"

namespace Timer {
namespace {
uint32_t ends[MAX];            // millis() when due, soonest first
int n = 0;
bool ring = false, pausedMusic = false;
uint32_t ringAt = 0;
uint32_t ver = 1;

void remove(int i) {
  for (int k = i; k < n - 1; k++) ends[k] = ends[k + 1];
  n--;
}

void startRinging() {
  Serial.println("[timer] due: ringing");
  if (!ring) {
    AudioOut::flush();                       // the server's music in the queue: gone
    if (Music::playing()) {                  // the cloud's music: paused, goes on after
      Music::pause();
      pausedMusic = true;
    }
  }
  ring = true;
  ringAt = millis();                         // another one due while ringing: ring on
  ver++;
}
}  // namespace

bool add(uint32_t sec) {
  if (n == MAX || sec == 0) return false;
  uint32_t end = millis() + sec * 1000;
  int i = n;
  while (i > 0 && (int32_t)(ends[i - 1] - end) > 0) {
    ends[i] = ends[i - 1];
    i--;
  }
  ends[i] = end;
  n++;
  ver++;
  Serial.printf("[timer] set: %u s (%d running)\n", (unsigned)sec, n);
  return true;
}

int cancel() {
  int was = n;
  n = 0;
  if (was) ver++;
  Serial.printf("[timer] cancelled %d\n", was);
  return was;
}

int count() { return n; }

uint32_t left(int i) {
  if (i < 0 || i >= n) return 0;
  int32_t ms = (int32_t)(ends[i] - millis());
  return ms > 0 ? (ms + 999) / 1000 : 0;
}

bool ringing() { return ring; }

void silence(bool resumeMusic) {
  if (!ring) return;
  ring = false;
  ver++;
  AudioOut::flush();
  Serial.println("[timer] silenced");
  if (pausedMusic && resumeMusic && Music::resume()) Turn::music();
  pausedMusic = false;
}

void loop(bool canRing) {
  if (n && (int32_t)(millis() - ends[0]) >= 0 && (canRing || ring)) {
    remove(0);
    startRinging();
  }
  if (!ring) return;
  if (millis() - ringAt > TIMER_RING_MS) {
    silence();
    return;
  }
  if (AudioOut::busy()) return;
  // two quick high notes and a higher one, then a pause (the wake word is heard in it too)
  AudioOut::chime(1319, 160, TIMER_RING_AMP, false);   // loud, whatever the voice volume
  AudioOut::silence(60);
  AudioOut::chime(1319, 160, TIMER_RING_AMP, false);
  AudioOut::silence(60);
  AudioOut::chime(1760, 320, TIMER_RING_AMP, false);
  AudioOut::silence(700);
}

uint32_t version() { return ver; }

String spoken(uint32_t sec) {
  uint32_t h = sec / 3600, m = sec / 60 % 60, s = sec % 60;
  String r;
  if (h) r += String(h) + " ч";
  if (m) r += (r.length() ? " " : "") + String(m) + " мин";
  if (s && !h) r += (r.length() ? " " : "") + String(s) + " с";
  return r.length() ? r : "0 с";
}

String describe() {
  if (ring && !n) return "Таймер сейчас звенит.";
  if (!n) return "Таймеров нет.";
  String r = n == 1 ? "Таймер: осталось " : "Таймеры: осталось ";
  for (int i = 0; i < n; i++) r += (i ? ", " : "") + spoken(left(i));
  return r + ".";
}

}  // namespace Timer
