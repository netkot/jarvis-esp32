// Music in the cloud mode (firmware/ARCHITECTURE.md, steps 5-6): with the PC off the terminal
// plays it itself. Internet radio from the Radio Browser catalogue (as server/radio.py) and
// the music library from the DLNA server in the network (library.cpp, as server/library.py).
// MP3 only (libhelix, built into the core; all of the library is MP3), resampled to 24 kHz
// into AudioOut. A task owns the stream; these calls come from loop() (function calls, turns).
#pragma once
#include <Arduino.h>
#include "library.h"

namespace Music {
bool begin();
// Looks up stations by name or genre (a Radio Browser tag; both empty = RADIO_DEFAULT) and
// opens the first one that plays. Blocks for a second or a few. It waits silent: resume()
// starts it once the answer is over. Returns its name, or "" (why: in *why).
String playRadio(const char *name, const char *genre, String *why);
// Library tracks, in m's order (loop: shuffled, round and round). As playRadio; returns the
// first track's "artist — title", or "" when none opened.
String playTracks(const Library::Match &m);
String next();                // the next station / track, as play*(); "" = none left / none opened
String previous();            // the one before (on the first: it again), as next()
bool stop();                  // false: nothing was on
void pause();                 // a turn starts: nothing more from the player once this returns
bool resume();                // the turn is over: go on if something is on (and not held); true = it is
bool hold();                  // "пауза": stays paused after the turn, until release() (MUSIC_HOLD_MS: off)
bool release();               // "продолжи": true = playing again
bool held();
bool on();                    // something is on: playing or waiting for a turn to end
bool playing();               // ...and playing now
bool radio();                 // what is on is the radio (else the library)
String nowPlaying();          // the station's name or "artist — title"
// Music volume, percent: the server's scale (gain / max gain, NVS "music_vol", sent to the
// server in HELLO), so it carries over between the modes.
int volume();
int setVolume(int pct);
int changeVolume(bool louder);   // 3 dB, as server/music.py
// The music stopped by itself, once, for loop(): 1 = the tracks ran out, 2 = the station died
// (or no track would open) and nothing else did
int finished();
}
