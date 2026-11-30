// The light relay (Tuya / Smart Life) over the LAN, local protocol 3.4, as prototype/home.py does
// with tinytuya: no Tuya cloud. Device id, local key and IP: TUYA_LIGHT_* in secrets.h.
#pragma once
#include <Arduino.h>

namespace Tuya {
bool configured();
// Switches the relay; false with why (no answer, bad key...) in err. Blocks ~0.3-0.5 s.
bool set(bool on, String &err);
// 1 = on, 0 = off, -1 = no answer (err says why).
int state(String &err);
}
