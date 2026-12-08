// Timers ("поставь таймер на 5 минут"): kept on the terminal, so they ring with the PC off and in
// either mode. The server sets them by the TIMER frame (server/timer.py), the cloud by set_timer.
// Due: a chime pattern and yellow pixels blinking in a checkerboard until the button, the wake word or
// TIMER_RING_MS; music pauses meanwhile. Not kept across a reboot.
#pragma once
#include <Arduino.h>

namespace Timer {
const int MAX = 5;
bool add(uint32_t sec);   // false: MAX are running already
int cancel();             // all of them; returns how many were running
int count();
uint32_t left(int i);     // seconds left of the i-th soonest
bool ringing();
// Stop ringing. resumeMusic = go on with the cloud's music it paused (false when a turn
// starts: the turn resumes it when it is over)
void silence(bool resumeMusic = true);
void loop(bool canRing);  // canRing = no turn in progress: a due timer waits for it
uint32_t version();       // bumps on every change: the server link reports the timers then
String describe();        // for the cloud's timer_state: "Таймер: осталось 4 мин 30 с."
String spoken(uint32_t sec);   // "4 мин 30 с"
}
