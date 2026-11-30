// Where a turn goes (firmware/ARCHITECTURE.md): the PC server (link_local.cpp) or the OpenAI
// Realtime API (link_cloud.cpp); router.cpp picks one. Both report the turn through Turn::*
// (terminal.ino), so the rest of the firmware doesn't know where the audio went.
#pragma once
#include <Arduino.h>

namespace Turn {
void thinking();                               // the request was taken
void speaking();                               // the answer's audio starts
void audio(const uint8_t *pcm, size_t bytes);  // 16-bit mono at AudioOut::rate()
void streamEnd();                              // no more audio for this answer
void idle();                                   // the turn is over; nothing spoken = "didn't catch that"
void music();                                  // local only: music follows in the stream
void lost();                                   // the link went down: drop the turn in progress
}
