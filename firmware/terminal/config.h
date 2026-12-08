// Jarvis terminal — hardware and audio settings. Pinout: hardware/wiring.md.
#pragma once
#include <stdint.h>

// INMP441 microphone, I2S#0 RX
static const int MIC_BCLK = 5, MIC_WS = 4, MIC_DIN = 6;
// MAX98357A amplifier, I2S#1 TX; SD high = on, low = mute
static const int AMP_BCLK = 16, AMP_WS = 15, AMP_DOUT = 7, AMP_SD = 17;
static const int PIN_PTT = 2;    // to GND, pressed = LOW
static const int PIN_RGB = 21;   // CJMCU-2812-8 strip DIN (the on-board WS2812 on 48 is unused)
static const int PIN_BAT = 1;    // middle of the 1 MOhm / 1 MOhm divider from TP4056 OUT+ (battery.cpp)

// Battery (battery.cpp, hardware/battery.md). Volts at the cells, after the divider and calibration.
static const float BAT_DIVIDER = 2.0f;          // 1 MOhm / 1 MOhm
static const int BAT_READS = 16;                // ADC readings averaged per sample
static const uint32_t BAT_SAMPLE_MS = 2000;
static const float BAT_SMOOTH = 0.1f;           // exponential average per sample: ~20 s
static const float BAT_PRESENT_V = 2.0f;        // below: no batteries or no divider (DW01 cuts at ~2.5 V)
static const float BAT_LOW_V = 3.30f;           // "Батарея садится" (once, until charged by BAT_REARM_V)
static const float BAT_REARM_V = 0.15f;
static const float BAT_SLEEP_V = 3.20f;         // this low for BAT_SLEEP_HOLD_MS -> deep sleep
static const uint32_t BAT_SLEEP_HOLD_MS = 30000;
static const int BAT_SLEEP_CHECK_MIN = 5;       // asleep: wake this often to look for a charge
static const float BAT_WAKE_V = 3.55f;          // ...and start only above it (a rested flat cell is ~3.4 V)
// Low charge on the strip: while idle, the edge pixel slowly blinks red over the usual effect.
static const int BAT_LED_PCT = 20;              // at this charge and below (0 = never); off again at +5 %
static const int BAT_LED_PIXEL = 0;             // the edge pixel at DIN (7 = the other edge)
static const uint32_t BAT_LED_MS = 3000;        // one slow blink
static const uint8_t BAT_LED_RED = 40;          // peak, of 255 at the default brightness
static const uint32_t TIMER_RING_MS = 60000;    // a due timer rings this long unless silenced (timer.cpp)
static const int TIMER_RING_AMP = 16000;        // its chimes: 3x the signal tones (+9 dB), and not cut by the voice volume
static const uint32_t MUSIC_HOLD_MS = 30 * 60000;   // music on "пауза" longer than this: off (as server/music.py HOLD_S)

static const uint32_t MIC_RATE = 16000;        // what the server's STT expects
static const int MIC_GAIN = 8;                 // 24 -> 16 bit, then x8 (checked with GigaAM)
static const uint32_t DEFAULT_TTS_RATE = 24000;  // until STATE brings tts_rate

// The crackle of Oct-Nov 2026 was the amp's supply: the board's 5V pin is input-only until the
// IN-OUT jumper is bridged, so the MAX98357A lived on ~1.75 V (hardware/audio-distortion.md).
static const int VOICE_MIN = 5;      // the lowest voice volume by voice command, % (AudioOut::setVoice)
static const int PLAY_VOLUME = 100;  // percent of full scale: clean up to 100% once the amp got 5 V (IN-OUT jumper, 2026-11-10)
static const int PLAY_HPF_HZ = 150;  // speaker high-pass
static const int PLAY_LIMIT = 0;     // output peak cap, percent of full scale (0 = off)

static const uint32_t DEBOUNCE_MS = 40;
static const int AUDIO_CHUNK = 256;            // mic samples per I2S read (16 ms)
static const int AUDIO_FRAME_CHUNKS = 4;       // mic chunks per AUDIO frame (64 ms)

// Hands-free turns (wake word): end of speech by ESP-SR VADNet (wake.cpp). An energy
// threshold took steady room noise for speech and never ended the turn.
static const int VAD_MIN_SPEECH_MS = 200;      // shorter blips don't count as speech
static const uint32_t VAD_END_SILENCE_MS = 700;  // pause that ends the request
static const uint32_t VAD_NO_SPEECH_MS = 4000;   // nobody spoke after the wake word
static const uint32_t VAD_MAX_MS = 10000;        // hard cap on one request
// Follow-up: after an answer the terminal keeps listening (no wake word needed) and
// starts the next turn as soon as VADNet hears speech; silence -> back to the wake word.
static const uint32_t FOLLOWUP_MS = 6000;       // how long to wait for the next question
static const uint32_t FOLLOWUP_GAP_MS = 300;    // after playback, so the speaker tail isn't heard
// False follow-ups (noise, the speaker's echo) cost a paid cloud answer to nothing ("Я здесь.
// Продолжай."). Seen: a hit 30 ms after listening began, 272 ms of "speech" in all; real
// follow-ups had 384-752 ms.
static const uint32_t FOLLOWUP_SETTLE_MS = 250;  // VADNet's first hits after the answer are ignored
static const int FOLLOWUP_TRIGGER_MS = 96;       // this much speech in a row starts a follow-up
static const int FOLLOWUP_MIN_SPEECH_MS = 350;   // less in the whole follow-up: dropped silently, not sent
static const int PREROLL_CHUNKS = 20;           // audio kept from before speech was detected (320 ms)
// Purple "waiting for wake word": dark for BREATHE_DARK_MS, then the centre pair blink
// in turn within BREATHE_MS.
static const uint32_t BREATHE_DARK_MS = 3000;
static const uint32_t BREATHE_MS = 2400;
static const uint32_t SCAN_MS = 1200;          // thinking: dot out to the edges and back
static const uint32_t KITT_MS = 1600;          // recording: red scanner, there and back
static const int KITT_PEAK = 50;               // recording: scanner brightness, of 255
static const uint32_t RIPPLE_STEP_MS = 50;     // music waves: one pixel outwards per step
static const float MOUTH_FULL = 0.5f;          // speech: voice level (of 20000) that opens the mouth fully
// Purple mouth under music: closed at the song's average loudness and below, fully open
// this far above it (dB). Raise LOW for a mouth that opens less often.
static const float MOUTH_MUSIC_LOW_DB = 0.0f;
static const float MOUTH_MUSIC_HIGH_DB = 6.0f;
// Strip brightness by voice, 0..100 %: at BRIGHTNESS_DEFAULT the effects show as drawn
// below, 100 % is 4x that (still ~50 mA for the whole strip, fine for 3V3).
static const int BRIGHTNESS_DEFAULT = 25;     // server/led.py DEFAULT_BRIGHTNESS
static const int LED_PEAK = 20;                // voice / music: brightness at full level, of 255
static const float BEAT_RATIO = 1.4f;          // music: a beat = envelope this far above its ~1 s average
static const uint32_t BEAT_GAP_MS = 200;       // music: no two beats closer than this
static const float WAKE_THRESHOLD = 0.40f;     // WakeNet trigger level, 0.40..1 (lower = more sensitive; esp-sr floor 0.40)
// Over our own music: its echo in the mic gives false hits at 0.40 (no AEC). Tune with "tm 0.60" over USB.
static const float WAKE_THRESHOLD_MUSIC = 0.55f;

static const uint16_t SERVER_PORT = 8765;
static const uint32_t CONNECT_TIMEOUT_MS = 1500;
static const uint32_t PING_IDLE_MS = 10000;   // nothing heard for this long -> send a ping
static const uint32_t DEAD_IDLE_MS = 25000;   // ...and for this long -> connection is dead
static const uint32_t REPLY_TIMEOUT_MS = 5000;  // END sent, no frame back -> server is gone
// While not connected to the server, a background task looks for it this often (router.cpp):
// a connect to a PC that is off blocks for CONNECT_TIMEOUT_MS, which the audio loop can't afford.
static const uint32_t LOCAL_PROBE_MS = 5000;
static const uint32_t BATTERY_REPORT_MS = 60000;  // BATTERY frame at least this often (and on every 1% change)

// Cloud mode (link_cloud.cpp): OpenAI Realtime, speech to speech, while the PC server is off.
// Only with OPENAI_KEY in secrets.h. Model picked with bench/realtime/rt_test.py.
static const char CLOUD_HOST[] = "api.openai.com";
static const char CLOUD_MODEL[] = "gpt-realtime-2.1-mini";
static const char CLOUD_VOICE[] = "cedar";       // a male voice: Jarvis speaks of himself as "он"
// Answers come as 8 kHz mu-law (audio/pcmu) instead of 24 kHz PCM: 6x less to receive. The
// core's TCP window is 5.7 KB, so 24 kHz (~64 KB/s of base64) arrived at 0.55-2.7x real time
// over Wi-Fi: stutter, and a new answer queued behind the tail of a cut-off one. Sounds like a
// phone. The request still goes up at 24 kHz, for recognition.
static const bool CLOUD_OUT_8K = true;
static const bool CLOUD_TRANSCRIBE = true;       // also transcribe the request, for the serial log (extra cost)
static const uint32_t CLOUD_CONNECT_TIMEOUT_MS = 5000;
static const uint32_t CLOUD_RETRY_MS = 15000;    // after a failed connect
static const uint32_t CLOUD_REPLY_TIMEOUT_MS = 15000;  // waiting for an answer, nothing received -> reconnect
static const uint32_t CLOUD_SESSION_MS = 50 * 60000;   // sessions end at 60 min: renew in a pause before that
static const uint32_t CLOUD_FORGET_MS = 10 * 60000;    // no turn for this long -> start the conversation afresh
// Conversation items kept: every one is paid for in each request. Past KEEP the oldest go, down
// to TRIM in one go (each delete makes the next request start differently: no cache for it).
static const int CLOUD_KEEP_ITEMS = 12, CLOUD_TRIM_ITEMS = 6;
// gpt-realtime-2.1-mini, $ per 1M tokens (2026-10), for the cost in the log (link_cloud.cpp).
// Transcription of the request (CLOUD_TRANSCRIBE) is billed apart and not counted.
static const float CLOUD_PRICE_TEXT_IN = 0.60f, CLOUD_PRICE_TEXT_CACHED = 0.06f, CLOUD_PRICE_TEXT_OUT = 2.40f;
static const float CLOUD_PRICE_AUDIO_IN = 10.0f, CLOUD_PRICE_AUDIO_CACHED = 0.30f, CLOUD_PRICE_AUDIO_OUT = 20.0f;
static const char RADIO_DEFAULT[] = "Радио Relax";  // «включи радио» without a name if stations.h has no default
// The music library's DLNA server (library.cpp), as music.dlna: "" = found in the network by SSDP
// (the address is then kept in NVS), or its description URL, e.g. "http://192.168.0.1:8200/rootDesc.xml"
static const char LIBRARY_DLNA[] = "";
static const uint32_t LIBRARY_REFRESH_MS = 15 * 60000;  // re-read the catalogue at most this often (music.dlna_refresh_s)
// Local time for SNTP (POSIX TZ) and the home city for the weather: set them in secrets.h.
// Placeholders here, so that the repository does not say where the terminal lives.
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef TZ_POSIX
#define TZ_POSIX "GMT0BST,M3.5.0/1,M10.5.0"
#endif
#ifndef HOME_CITY_NAME
#define HOME_CITY_NAME "Лондон"
#define HOME_CITY_LAT 51.5074f
#define HOME_CITY_LON -0.1278f
#endif
static const char TIMEZONE[] = TZ_POSIX;
static const char FW_VERSION[] = "terminal-0.40";   // server/ota.py reads it from here
// Wi-Fi and the setup point (net.cpp)
static const uint32_t WIFI_PROMPT_MS = 30000;         // no Wi-Fi this long -> "нажми кнопку, чтобы настроить"
static const uint32_t WIFI_PROMPT_REPEAT_MS = 5 * 60000;
static const int WIFI_PROMPTS = 3;                     // said at most this many times per outage
static const uint32_t WIFI_SWITCH_MS = 20000;          // set-up and built-in networks are tried in turn
static const uint32_t PORTAL_IDLE_MS = 10 * 60000;     // setup point with nobody connected -> leave it
// Shown on the setup page; "" = no link
static const char PROJECT_URL[] = "https://github.com/netkot/jarvis-esp32";
// A firmware installed over the air must reach the server within this time, or the
// bootloader goes back to the previous one (ota.cpp)
static const uint32_t OTA_CONFIRM_MS = 120000;
