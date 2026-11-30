// Connection settings that can be changed without a cable: Wi-Fi, the PC server, the cloud keys,
// the light relay, the DLNA server. Kept in NVS (namespace "jcfg") by the setup page (portal.cpp);
// a setting that was never saved there is the one built in (secrets.h / config.h).
// Loaded once in begin(): a change is applied by the reboot that follows saving.
// OTA_KEY is not among them: it is shared with server/ota.py and signs the firmware.
#pragma once
#include <Arduino.h>

namespace Settings {
enum Id { WIFI_SSID_, WIFI_PASS_, SERVER, OPENAI, TAVILY, TUYA_KEY, TUYA_IP, DLNA, COUNT };

void begin();
const char *get(Id id);
const char *builtIn(Id id);      // the value from secrets.h / config.h
bool saved(Id id);               // set on the setup page (NVS), not the built-in one
const char *nvsKey(Id id);
// NVS only: what is in use now changes at the next start
void put(Id id, const String &value);
void forget(Id id);              // back to the built-in value
void forgetAll();

inline const char *wifiSsid() { return get(WIFI_SSID_); }
inline const char *wifiPass() { return get(WIFI_PASS_); }
inline const char *serverHost() { return get(SERVER); }
inline const char *openaiKey() { return get(OPENAI); }
inline const char *tavilyKey() { return get(TAVILY); }
inline const char *tuyaKey() { return get(TUYA_KEY); }
inline const char *tuyaIp() { return get(TUYA_IP); }
inline const char *dlna() { return get(DLNA); }
}
