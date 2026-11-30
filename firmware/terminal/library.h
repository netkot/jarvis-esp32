// The music library in the cloud mode: the catalogue of the DLNA server in the network (the
// Keenetic's MiniDLNA, which stays on with the PC off), as server/library.py reads it, and the
// same fuzzy search: "Кино", "Daft Punk", "альбом Сестра Хаос". Kept in PSRAM, re-read at most
// every LIBRARY_REFRESH_MS. music.cpp plays what it finds.
#pragma once
#include <Arduino.h>

namespace Library {
const int MAX_MATCH = 2000;

struct Match {
  const char *kind;            // playlist / artist / album / genre / title / all
  String name;                 // what to call it in the answer
  uint16_t tracks[MAX_MATCH];  // in playing order (loop: shuffled again each round by the player)
  int count;
  bool loop;                   // shuffled, round and round (artist, genre, all); else once in order
  float score;
};

bool begin();
// Reads the catalogue if it is stale (blocks ~1-2 s). false: no DLNA server answered.
bool load();
const char *source();          // the server's name, for the log
int size();
// Best match for the query; hint ("artist", "album", "title", "genre", "playlist") gets a bonus.
// false: nothing close enough, *near = the closest names, for the model.
bool find(const char *query, const char *hint, Match &m, String *near);
bool everything(Match &m);
const char *url(int track);
String label(int track);       // "artist — title"
bool inUse();                  // set by the player: don't re-read the catalogue under it
void setInUse(bool on);
}
