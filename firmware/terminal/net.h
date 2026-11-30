// Wi-Fi and the setup point (no cable needed to move the terminal to another network).
//
// The terminal joins the network from Settings (NVS, or secrets.h). One set up on the page
// is tried in turn with the built-in one, so a mistyped password never strands it. Not
// connected for WIFI_PROMPT_MS -> it says "нажми кнопку, чтобы настроить" (a few times per
// outage). A press of the button after that raises an open access point "Jarvis-xxxx" with a
// captive page (192.168.4.1): Wi-Fi, PC address, OpenAI / Tavily keys, the light relay, DLNA.
// Saving reboots into the new settings; the button again, "Выйти" or PORTAL_IDLE_MS with
// nobody connected leave without changes (a reboot too). Over USB: "setup" opens it at any time.
#pragma once
#include <Arduino.h>

namespace Net {
void begin(const char *terminalId);
void loop();                 // every loop() pass; in the setup mode it serves the page
bool up();
bool offered();              // the prompt was said: the button now opens the setup point
void startPortal();
bool portalActive();
void leavePortal();          // no changes: reboot
}
