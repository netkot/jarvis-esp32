// Copy to secrets.h and fill in. secrets.h is not meant to be shared.
#pragma once

#define WIFI_SSID   "your-wifi"
#define WIFI_PASS   "your-password"
#define SERVER_HOST "192.168.0.10"   // PC running server/server.py

// Firmware over the air: the server signs images with this key, the terminal checks it.
// server/ota.py reads it from this file. Generate: python -c "import secrets; print(secrets.token_hex(32))"
#define OTA_KEY     "put-64-hex-chars-here"

// Cloud mode while the PC is off (firmware/ARCHITECTURE.md). Use a separate OpenAI project key
// with a spending limit, not the main one. Leave it out = no cloud mode.
// #define OPENAI_KEY  "sk-..."
// Web search in the cloud mode (tavily.com, free tier). Leave it out = no search.
// #define TAVILY_KEY  "tvly-..."

// The light relay (Tuya, local protocol 3.4, tuya.cpp): from tuya/devices.json ("Switch 1").
// The local key changes when the relay is paired again in Smart Life (tuya/README.md).
#define TUYA_LIGHT_ID  ""
#define TUYA_LIGHT_KEY ""
#define TUYA_LIGHT_IP  "192.168.0.50"

// Local time (POSIX TZ, e.g. "CET-1CEST,M3.5.0,M10.5.0/3") and the home city for the weather.
// Left out = London. Keep it in step with HOME_* in .env for the prototype.
// #define TZ_POSIX       "GMT0BST,M3.5.0/1,M10.5.0"
// #define HOME_CITY_NAME "Лондон"
// #define HOME_CITY_LAT  51.5074f
// #define HOME_CITY_LON  -0.1278f
