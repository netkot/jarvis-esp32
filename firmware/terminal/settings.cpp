#include "settings.h"

#include <Preferences.h>

#include "config.h"
#include "secrets.h"

#ifndef OPENAI_KEY
#define OPENAI_KEY ""
#endif
#ifndef TAVILY_KEY
#define TAVILY_KEY ""
#endif
#ifndef TUYA_LIGHT_KEY
#define TUYA_LIGHT_KEY ""
#endif
#ifndef TUYA_LIGHT_IP
#define TUYA_LIGHT_IP ""
#endif

namespace {
struct Entry {
  const char *key;      // NVS key, at most 15 chars
  const char *builtIn;
};
const Entry ENTRIES[Settings::COUNT] = {
    {"wifi_ssid", WIFI_SSID},   {"wifi_pass", WIFI_PASS}, {"server", SERVER_HOST},
    {"openai", OPENAI_KEY},     {"tavily", TAVILY_KEY},   {"tuya_key", TUYA_LIGHT_KEY},
    {"tuya_ip", TUYA_LIGHT_IP}, {"dlna", LIBRARY_DLNA},
};
String value[Settings::COUNT];   // written in begin() only: other tasks may read them
bool fromNvs[Settings::COUNT];
Preferences prefs;
}  // namespace

void Settings::begin() {
  prefs.begin("jcfg");
  for (int i = 0; i < COUNT; i++) {
    fromNvs[i] = prefs.isKey(ENTRIES[i].key);
    value[i] = fromNvs[i] ? prefs.getString(ENTRIES[i].key, "") : String(ENTRIES[i].builtIn);
  }
  Serial.printf("[settings] Wi-Fi '%s'%s, server %s%s\n", wifiSsid(), fromNvs[WIFI_SSID_] ? " (set up)" : "",
                serverHost(), fromNvs[SERVER] ? " (set up)" : "");
}

const char *Settings::get(Id id) { return value[id].c_str(); }
const char *Settings::builtIn(Id id) { return ENTRIES[id].builtIn; }
bool Settings::saved(Id id) { return fromNvs[id]; }
const char *Settings::nvsKey(Id id) { return ENTRIES[id].key; }
void Settings::put(Id id, const String &v) { prefs.putString(ENTRIES[id].key, v); }
void Settings::forget(Id id) { prefs.remove(ENTRIES[id].key); }
void Settings::forgetAll() { prefs.clear(); }
