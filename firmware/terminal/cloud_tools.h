// Functions the cloud model can call (Realtime API function calling, link_cloud.cpp): the
// terminal runs them itself, since the PC is off. firmware/ARCHITECTURE.md, "Возможности в
// облачном режиме".
#pragma once
#include <Arduino.h>

namespace Tools {
void begin();
const char *definitions();            // JSON array of the functions, for session.update "tools"
String notes();                       // what the model has been asked to remember, for its instructions
// "среда, 29 октября 2026 года", with ", 21:34" if time; "" while SNTP has no time yet
String clock(bool time);
// Runs a function the model called (args = its JSON arguments) and returns the result for it.
// Blocks while it fetches from the internet (weather: ~0.2-0.3 s, search: a few seconds).
String call(const char *name, const char *args);
bool notesChanged();                  // remember/forget ran since the last call: resend the instructions
}
