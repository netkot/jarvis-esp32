#include "music.h"
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <Preferences.h>
#include <esp_random.h>
#include "mp3dec.h"
#include "audio_out.h"
#include "config.h"
#include "stations.h"

namespace {

// HTTPS stations are on any host: checked against the root bundle built into the core
// (Mozilla's, esp_crt_bundle), which NetworkClientSecure only attaches with a bundle of our own.
class BundleClient : public NetworkClientSecure {
 public:
  void useBundle() {
    attach_ssl_certificate_bundle(sslclient.get(), true);
    _use_ca_bundle = true;
  }
};

const char *const API_HOSTS[] = {"de1.api.radio-browser.info", "fi1.api.radio-browser.info",
                                 "de2.api.radio-browser.info"};   // mirrors, as server/radio.py
const int MAX_STATIONS = 12;
// Catalogue hosts that don't play from here (server/check_stations.py, 2026-11): Russian ones
// geo-blocked, the rest give a page instead of the stream. As BLOCKED in server/radio.py.
const char *const BLOCKED[] = {"hostingradio.ru", "streamr.ru", "cdnvideo.ru", "volna.top", "rusongs.ru",
                               "mediacdn.ru", "govoritmoskva.ru", "radiord.ru", "rautemusik.fm",
                               "radioho.st", "breakz.fm", "cast.mediaonline.net.ua"};
const uint32_t OUT_RATE = 24000;           // what everything plays at in the cloud mode
// Decoded audio kept queued, and no data for how long means reopen. A station comes at real
// time, so its queue only covers a stall of the loop. A track comes from the LAN at ~80 KB/s,
// twice what 320 kbit/s needs, but the terminal's Wi-Fi was seen to drop to 15-19 KB/s for
// half a minute (the router itself kept pace for the PC, read the same way), and to stall
// for seconds: a track keeps 40 s queued and is reopened where it broke off after 3 s of nothing.
const uint32_t RADIO_AHEAD_MS = 1500, RADIO_STALL_MS = 8000;
const uint32_t TRACK_AHEAD_MS = 40000, TRACK_STALL_MS = 3000;
const uint32_t OPEN_MS = 7000;             // connect / headers / first frames (cast.brg.ua: ~4 s)
const size_t IN_CAP = 16 * 1024;           // MP3 input (a frame is at most ~1.4 KB at 320 kbit/s)
// Loudness: the server runs ffmpeg loudnorm (I=-24, TP=-3); here a slow AGC to the same
// average (-24 dBFS RMS) and a soft knee at -3 dBFS. Gain then as server/music.py.
const float TARGET_RMS = 2065, KNEE = 23200;
const float MAX_GAIN = 1.4f, MIN_GAIN = 0.07f, STEP = 1.4125f;   // 3 dB

// What is on: radio stations found, or library tracks (Library numbers) in playing order
enum Source : uint8_t { RADIO, TRACKS };
volatile Source source = RADIO;
struct Station { String name, url; };   // url: a station's mirrors, '|' between (stations.h)
Station stations[MAX_STATIONS];
int stationCount = 0;
uint16_t queue[Library::MAX_MATCH];
int queueCount = 0;
bool loopQueue = false;
volatile int current = -1;                 // station / queue position playing

// loop() -> task. The task does every stream operation; loop() waits for a command to finish.
enum Cmd : uint8_t { NONE, OPEN_FROM, ADVANCE, BACK, CLOSE };
volatile Cmd cmd = NONE;
volatile int cmdArg = 0;
volatile bool cmdOk = false;
enum State : uint8_t { OFF, WAITING, PLAYING };
volatile State state = OFF;
bool heldOn = false;                       // paused by request ("пауза"): resume() leaves it
uint32_t heldAt = 0;
volatile int ended = 0;                    // finished(): 1 ran out, 2 lost
SemaphoreHandle_t feedLock;                // held while pushing: pause() waits for it

NetworkClient plain;
BundleClient tls;
Client *stream = nullptr;
bool fed = false;                          // the open stream has been played from
uint32_t lastData = 0;
// A track's place in its file, to go on from it after a turn (HTTP Range): the stream began
// at openOffset, received bytes since; the end is at fileEnd (0 = unknown, a station).
volatile uint32_t openOffset = 0, received = 0, fileEnd = 0, resumeAt = 0;
volatile float bytesPerMs = 16;            // the MP3's bit rate, for what is still queued

HMP3Decoder dec;
uint8_t *in = nullptr;
volatile size_t inLen = 0;
int16_t pcm[1152 * 2];
int16_t out[1152];
volatile float gain = 1.0f;
Preferences prefs;

// Resampler and loudness state, reset per stream
struct Biquad {
  float b0, b1, b2, a1, a2, x1, x2, y1, y2;
  void lowpass(float fc, float fs, float q) {
    float w = 2 * PI * fc / fs, c = cosf(w), al = sinf(w) / (2 * q), a0 = 1 + al;
    b0 = (1 - c) / 2 / a0; b1 = (1 - c) / a0; b2 = b0;
    a1 = -2 * c / a0; a2 = (1 - al) / a0;
    x1 = x2 = y1 = y2 = 0;
  }
  float run(float x) {
    float y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
    x2 = x1; x1 = x; y2 = y1; y1 = y;
    return y;
  }
};
Biquad lp1, lp2;                           // 4th-order Butterworth below 24 kHz / 2, if downsampling
uint32_t inRate = 0;
float step = 1, t = 0, prev = 0, power = TARGET_RMS * TARGET_RMS;

int itemCount() { return source == RADIO ? stationCount : queueCount; }
String itemName(int i) { return source == RADIO ? stations[i].name : Library::label(queue[i]); }
String itemUrl(int i) { return source == RADIO ? stations[i].url : String(Library::url(queue[i])); }

// ---- the stream ------------------------------------------------------------------------

void closeStream() {
  if (stream) stream->stop();
  stream = nullptr;
  inLen = 0;
  fed = false;
}

bool readLine(String &line, uint32_t until) {
  line = "";
  while (millis() < until) {
    if (!stream->available()) {
      if (!stream->connected()) return false;
      delay(2);
      continue;
    }
    char c = stream->read();
    if (c == '\n') return true;
    if (c != '\r' && line.length() < 512) line += c;
  }
  return false;
}

// HTTP/1.0: no chunked encoding in the way of the MP3. Follows a few redirects. offset > 0:
// from there on (Range), for a track resumed after a turn.
bool openUrl(String url, uint32_t offset, int redirects = 3) {
  closeStream();
  bool secure = url.startsWith("https://");
  if (!secure && !url.startsWith("http://")) return false;
  String rest = url.substring(secure ? 8 : 7);
  int slash = rest.indexOf('/');
  String hostPort = slash < 0 ? rest : rest.substring(0, slash), path = slash < 0 ? "/" : rest.substring(slash);
  int colon = hostPort.indexOf(':');
  String host = colon < 0 ? hostPort : hostPort.substring(0, colon);
  uint16_t port = colon < 0 ? (secure ? 443 : 80) : hostPort.substring(colon + 1).toInt();
  stream = secure ? (Client *)&tls : (Client *)&plain;
  bool up = secure ? tls.connect(host.c_str(), port, OPEN_MS) : plain.connect(host.c_str(), port, OPEN_MS);
  if (!up) {
    Serial.printf("[music] can't connect to %s:%u\n", host.c_str(), port);
    stream = nullptr;
    return false;
  }
  String range = offset ? String("Range: bytes=") + offset + "-\r\n" : String();
  stream->print(String("GET ") + path + " HTTP/1.0\r\nHost: " + host + "\r\nUser-Agent: Jarvis/1.0\r\n" +
                "Accept: */*\r\nIcy-MetaData: 0\r\n" + range + "Connection: close\r\n\r\n");
  uint32_t until = millis() + OPEN_MS;
  String status, line, location, type;
  long length = -1;
  if (!readLine(status, until)) {
    closeStream();
    return false;
  }
  while (readLine(line, until) && line.length()) {
    String low = line;
    low.toLowerCase();
    if (low.startsWith("location:")) location = line.substring(9);
    else if (low.startsWith("content-type:")) type = low.substring(13);
    else if (low.startsWith("content-length:")) length = low.substring(15).toInt();
  }
  location.trim();
  type.trim();
  int code = status.substring(status.indexOf(' ') + 1).toInt();   // "HTTP/1.1 200" or "ICY 200"
  if (code >= 300 && code < 400 && location.length() && redirects > 0) {
    closeStream();
    return openUrl(location, offset, redirects - 1);
  }
  // a playlist or a page instead of the audio: no
  if ((code != 200 && code != 206) || type.indexOf("mpegurl") >= 0 || type.indexOf("scpls") >= 0 ||
      type.startsWith("text/")) {
    Serial.printf("[music] %s: %d %s\n", host.c_str(), code, type.c_str());
    closeStream();
    return false;
  }
  if (offset && code != 206) offset = 0;     // no Range there: from the start again
  openOffset = offset;
  received = 0;
  fileEnd = length > 0 ? offset + length : 0;
  lastData = millis();
  return true;
}

// Reads what has come: 1 = fine, 0 = the file is all here (closed by the server at its end),
// -1 = the stream is gone or stalled
int fill() {
  int avail = stream->available();
  if (avail > 0 && inLen < IN_CAP) {
    int r = stream->read(in + inLen, min((size_t)avail, IN_CAP - inLen));
    if (r > 0) {
      inLen += r;
      received += r;
      lastData = millis();
    }
    return 1;
  }
  if (avail > 0) return 1;                   // the input is full: decoding first
  if (!stream->connected()) return fileEnd && openOffset + received >= fileEnd ? 0 : -1;
  return millis() - lastData < (source == RADIO ? RADIO_STALL_MS : TRACK_STALL_MS) ? 1 : -1;
}

// Next frame from the input; returns samples per channel (0 = needs more input).
int decodeFrame(MP3FrameInfo &fi) {
  for (;;) {
    int off = MP3FindSyncWord(in, inLen);
    if (off < 0) {                           // no sync: keep the last bytes, a header may straddle
      if (inLen > 3) {
        memmove(in, in + inLen - 3, 3);
        inLen = 3;
      }
      return 0;
    }
    unsigned char *p = in + off;
    int left = inLen - off;
    int err = MP3Decode(dec, &p, &left, pcm, 0);
    if (err == ERR_MP3_INDATA_UNDERFLOW) {   // the frame isn't all here yet
      memmove(in, in + off, inLen - off);
      inLen -= off;
      return 0;
    }
    size_t used = p - in;
    // a false sync or a broken frame: look further. Main data underflow (the first frames
    // after a jump in) is a whole frame used up with nothing to play.
    if (err && err != ERR_MP3_MAINDATA_UNDERFLOW) used = off + 1;
    memmove(in, in + used, inLen - used);
    inLen -= used;
    if (err) continue;
    MP3GetLastFrameInfo(dec, &fi);
    if (fi.bitrate) bytesPerMs = fi.bitrate / 8000.0f;
    return fi.nChans ? fi.outputSamps / fi.nChans : 0;
  }
}

void setRate(uint32_t rate) {
  inRate = rate;
  step = (float)rate / OUT_RATE;
  if (rate > OUT_RATE * 1.05f) {             // Butterworth Q values for 4th order
    lp1.lowpass(10500, rate, 0.5412f);
    lp2.lowpass(10500, rate, 1.3066f);
  }
  t = prev = 0;
}

uint32_t aheadMs() { return source == RADIO ? RADIO_AHEAD_MS : TRACK_AHEAD_MS; }

// Frames until the queue is aheadMs() full or the input runs dry; true = it ran dry.
// The socket is read between frames: a frame takes milliseconds, and the TCP window (5.7 KB
// in this core) stays shut while nothing is read.
bool decodeAndPlay() {
  while (AudioOut::queuedMs() < aheadMs()) {
    if (stream) fill();
    MP3FrameInfo fi;
    int n = decodeFrame(fi);
    if (!n) return true;
    if ((uint32_t)fi.samprate != inRate) setRate(fi.samprate);
    bool down = inRate > OUT_RATE * 1.05f;
    float g = gain;
    size_t m = 0;
    for (int i = 0; i < n; i++) {
      float x = fi.nChans == 2 ? (pcm[2 * i] + pcm[2 * i + 1]) * 0.5f : pcm[i];
      if (down) x = lp2.run(lp1.run(x));
      for (; t < 1; t += step) {             // linear interpolation between prev and x
        float y = prev + (x - prev) * t;
        power += (y * y - power) * (1.0f / (OUT_RATE * 3));   // ~3 s window
        float agc = constrain(TARGET_RMS / sqrtf(power + 1), 0.3f, 4.0f);
        y *= agc * g;
        float a = fabsf(y);
        if (a > KNEE) y = copysignf(min(KNEE + (a - KNEE) * 0.2f, 32767.0f), y);
        if (m < sizeof(out) / sizeof(out[0])) out[m++] = (int16_t)y;
      }
      t -= 1;
      prev = x;
    }
    xSemaphoreTake(feedLock, portMAX_DELAY);
    if (state == PLAYING) {
      AudioOut::push((const uint8_t *)out, m * 2);
      fed = true;
    }
    xSemaphoreGive(feedLock);
    if (state != PLAYING) return false;
  }
  return false;
}

// Skips an ID3v2 tag at the start of a file (cover art in it can run to hundreds of KB)
bool skipId3(uint32_t until) {
  while (inLen < 10 && millis() < until)
    if (fill() < 0) return false;
  if (inLen < 10 || memcmp(in, "ID3", 3)) return true;
  uint32_t size = 10 + ((in[6] & 0x7F) << 21 | (in[7] & 0x7F) << 14 | (in[8] & 0x7F) << 7 | (in[9] & 0x7F));
  if (in[5] & 0x10) size += 10;              // a footer
  while (size && millis() < until) {
    if (inLen) {
      size_t k = min((size_t)size, (size_t)inLen);
      memmove(in, in + k, inLen - k);
      inLen -= k;
      size -= k;
    } else if (fill() < 0) return false;
    until = max(until, lastData + 2000);     // a big tag: as long as it keeps coming
  }
  return !size;
}

bool openOne(int i, const String &url, uint32_t offset);

// Opens item i (at offset); a station's mirrors are tried in turn
bool openItem(int i, uint32_t offset = 0) {
  String urls = itemUrl(i);
  for (int from = 0; from <= (int)urls.length();) {
    int bar = urls.indexOf('|', from);
    if (bar < 0) bar = urls.length();
    if (bar > from && openOne(i, urls.substring(from, bar), offset)) return true;
    from = bar + 1;
  }
  return false;
}

// Opens one URL of item i, checks that MP3 frames come, and keeps what was read for playing
bool openOne(int i, const String &url, uint32_t offset) {
  Serial.printf("[music] opening %s%s: %s\n", itemName(i).c_str(),
                offset ? (String(" from byte ") + offset).c_str() : "", url.c_str());
  if (!openUrl(url, offset)) return false;
  uint32_t until = millis() + OPEN_MS;
  inLen = 0;
  if (!openOffset && !skipId3(until)) {
    closeStream();
    return false;
  }
  while (millis() < until) {
    if (fill() < 0) break;
    int off = inLen > 4 ? MP3FindSyncWord(in, inLen) : -1;
    if (off < 0 && inLen == IN_CAP) {        // nothing like MP3 in a full buffer: keep looking
      memmove(in, in + inLen - 3, 3);
      inLen = 3;
    }
    MP3FrameInfo fi;
    // two headers in a row = MP3 indeed (one sync word can turn up in anything)
    if (off >= 0 && MP3GetNextFrameInfo(dec, &fi, in + off) == ERR_MP3_NONE && fi.bitrate && fi.layer == 3) {
      int pad = (in[off + 2] >> 1) & 1;
      int len = (fi.version == MPEG1 ? 144 : 72) * fi.bitrate / fi.samprate + pad;
      if ((size_t)(off + len + 4) <= inLen) {
        if (in[off + len] == 0xFF && (in[off + len + 1] & 0xE0) == 0xE0) {
          Serial.printf("[music] %d kbit/s, %d Hz, %d ch\n", fi.bitrate / 1000, fi.samprate, fi.nChans);
          current = i;
          setRate(fi.samprate);
          if (!offset) power = TARGET_RMS * TARGET_RMS;   // a new stream; a resumed one goes on as it was
          return true;
        }
        memmove(in, in + off + 1, inLen - off - 1);   // a false sync
        inLen -= off + 1;
      }
    } else if (off >= 0) {                   // not a header after all, or not layer 3: past it
      memmove(in, in + off + 1, inLen - off - 1);
      inLen -= off + 1;
    }
    delay(2);
  }
  Serial.println("[music] no MP3 from it");
  closeStream();
  return false;
}

// From item i on, the first that opens; tracks wrap round (a loop) up to one full circle
bool openFrom(int i) {
  int n = itemCount();
  for (int k = 0; k < n; k++) {
    int j = i + k;
    if (j >= n) {
      if (source == RADIO || !loopQueue) return false;
      j -= n;
    }
    if (openItem(j)) return true;
  }
  return false;
}

void shuffleQueue() {
  for (int i = queueCount - 1; i > 0; i--) {
    int j = esp_random() % (i + 1);
    uint16_t x = queue[i];
    queue[i] = queue[j];
    queue[j] = x;
  }
}

// The track after the current one: the queue goes round (shuffled again) or ends
bool advance() {
  closeStream();
  int i = current + 1;
  if (i >= queueCount) {
    if (!loopQueue) return false;
    shuffleQueue();
    i = 0;
  }
  return openFrom(i);
}

// The one before the current (skipping any that won't open); on the first one — it again,
// from the start. Shuffled anew each round, so the round before is not reachable.
bool back() {
  closeStream();
  for (int i = current - 1; i >= 0; i--)
    if (openItem(i)) return true;
  return openFrom(max((int)current, 0));
}

void task(void *) {
  for (;;) {
    if (cmd != NONE) {
      if (cmd == OPEN_FROM) cmdOk = openFrom(cmdArg);
      else if (cmd == ADVANCE) cmdOk = advance();
      else if (cmd == BACK) cmdOk = back();
      else closeStream();
      cmd = NONE;
      continue;
    }
    if (state != PLAYING) {
      if (state == OFF && stream) closeStream();
      // paused for a turn: a stream played from is closed (it would stall, and a TLS session
      // holds RAM a web search may need); one just opened for the answer stays
      if (state == WAITING && fed) closeStream();
      delay(20);
      continue;
    }
    if (!stream) {                           // resumed after a pause, or the stream died
      int from = current < 0 ? 0 : current;
      bool ok = source == TRACKS && resumeAt ? openItem(from, resumeAt) || openFrom(from) : openFrom(from);
      if (!ok && source == RADIO && from > 0) ok = openFrom(0);
      resumeAt = 0;
      if (!ok) {
        Serial.println("[music] nothing opens: off");
        state = OFF;
        ended = 2;
        continue;
      }
    }
    int f = fill();
    if (f < 0) {
      Serial.printf("[music] the stream %s at byte %u of %u: reopening\n",
                    stream->connected() ? "stalled" : "was closed", (unsigned)(openOffset + received), (unsigned)fileEnd);
      if (source == TRACKS) resumeAt = openOffset + received - inLen;   // from where it broke off
      closeStream();
      continue;
    }
    bool dry = decodeAndPlay();
    if (f == 0 && dry && source == TRACKS) { // the end of the track
      if (!advance() && state == PLAYING) {
        Serial.println("[music] the tracks ran out");
        state = OFF;
        ended = 1;
      }
      continue;
    }
    delay(AudioOut::queuedMs() >= aheadMs() ? 20 : 2);
  }
}

bool run(Cmd c, int arg = 0) {
  cmdArg = arg;
  cmdOk = false;
  cmd = c;
  while (cmd != NONE) delay(5);
  return cmdOk;
}

// Whatever is on goes off; the next source is set up by the caller
void off() {
  Music::pause();
  state = OFF;
  heldOn = false;
  run(CLOSE);
  current = -1;
  resumeAt = 0;
  Library::setInUse(false);
}

String urlEncode(const char *s) {
  String o;
  char hex[4];
  for (; *s; s++) {
    uint8_t c = *s;
    if (isalnum(c) || c == '-' || c == '_' || c == '.') o += (char)c;
    else {
      snprintf(hex, sizeof(hex), "%%%02X", c);
      o += hex;
    }
  }
  return o;
}

bool blocked(const String &url) {
  int start = url.indexOf("://") + 3, end = start;
  while (end < (int)url.length() && url[end] != '/' && url[end] != ':' && url[end] != '?') end++;
  String host = url.substring(start, end);
  for (const char *b : BLOCKED)
    if (host == b || host.endsWith(String(".") + b)) return true;
  return false;
}

// false = the list is full
bool addStation(const String &name, const String &url) {
  if (stationCount == MAX_STATIONS) return false;
  for (int i = 0; i < stationCount; i++)
    if (stations[i].url == url) return true;
  stations[stationCount++] = {name, url};
  return true;
}

// Text for comparing names, as radio.key in server/radio.py: lower case, Ukrainian letters as
// Russian ones, «фм» = «fm», no punctuation, no word «радио»
String keyOf(const char *s) {
  String out, word;
  auto flush = [&]() {
    if (word.length() && word != "радио" && word != "radio") {
      if (out.length()) out += ' ';
      out += word == "фм" ? String("fm") : word;
    }
    word = "";
  };
  while (*s) {
    uint8_t b = *s;
    uint32_t c;
    if (b < 0x80) {
      c = b;
      s++;
    } else if ((b & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
      c = (b & 0x1F) << 6 | (s[1] & 0x3F);
      s += 2;
    } else {                                 // 3-4 byte characters (quotes, dashes): a gap
      s++;
      while ((*s & 0xC0) == 0x80) s++;
      c = ' ';
    }
    if (c >= 'A' && c <= 'Z') c += 32;
    else if (c >= 0x410 && c <= 0x42F) c += 0x20;
    else if (c >= 0x400 && c <= 0x40F) c += 0x50;
    if (c == 0x451 || c == 0x454) c = 0x435;        // ё є -> е
    else if (c == 0x456 || c == 0x457) c = 0x438;   // і ї -> и
    else if (c == 0x491) c = 0x433;                 // ґ -> г
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')) word += (char)c;
    else if (c >= 0x430 && c <= 0x44F) {
      word += (char)(0xC0 | c >> 6);
      word += (char)(0x80 | (c & 0x3F));
    } else flush();
  }
  flush();
  return out;
}

bool hasPart(const char *list, const String &part) {   // part is one of "a|b|c"
  for (const char *p = list; *p;) {
    const char *e = strchr(p, '|');
    size_t n = e ? e - p : strlen(p);
    if (n == part.length() && !strncmp(p, part.c_str(), n)) return true;
    if (!e) break;
    p = e + 1;
  }
  return false;
}

int curatedByGenre(const char *tag) {
  String t = String("|") + tag + "|";
  for (int i = 0; i < CURATED_COUNT; i++)
    if (strstr(CURATED[i].genres, t.c_str())) addStation(CURATED[i].name, CURATED[i].urls);
  return stationCount;
}

// A checked station by name, then its neighbours in its first genre (for «следующая»)
bool curatedByName(const char *name) {
  String k = keyOf(name);
  if (!k.length()) return false;
  for (int i = 0; i < CURATED_COUNT; i++) {
    if (!hasPart(CURATED[i].keys, k)) continue;
    addStation(CURATED[i].name, CURATED[i].urls);
    String g = CURATED[i].genres + 1;        // "tag|..." -> the first tag
    int bar = g.indexOf('|');
    if (bar > 0) curatedByGenre(g.substring(0, bar).c_str());
    return true;
  }
  return false;
}

// Catalogue search over plain HTTP; most popular first, MP3 only. Adds to what is found already;
// returns the count, or -1 if the catalogue is out of reach.
int searchStations(const char *field, const String &value) {
  JsonDocument filter;
  filter[0]["name"] = true;
  filter[0]["url_resolved"] = true;
  for (const char *host : API_HOSTS) {
    HTTPClient http;
    http.setConnectTimeout(3000);
    http.setTimeout(5000);
    String url = String("http://") + host + "/json/stations/search?limit=" + MAX_STATIONS * 2 +
                 "&hidebroken=true&order=clickcount&reverse=true&codec=MP3&" + field + "=" + urlEncode(value.c_str());
    if (!http.begin(url)) continue;
    http.setUserAgent("Jarvis/1.0");
    int code = http.GET();
    JsonDocument doc;
    bool ok = code == 200 && !deserializeJson(doc, http.getString(), DeserializationOption::Filter(filter));
    http.end();
    if (!ok) {
      Serial.printf("[music] radio catalogue %s: HTTP %d\n", host, code);
      continue;
    }
    for (JsonObject r : doc.as<JsonArray>()) {
      String u = r["url_resolved"] | "", n = r["name"] | "";
      n.trim();
      if (u.length() && u.indexOf('|') < 0 && !blocked(u) && !addStation(n, u)) break;
    }
    return stationCount;
  }
  return -1;                                 // the catalogue is out of reach
}

int pctOf(float g) { return (int)lroundf(100 * g / MAX_GAIN); }

}  // namespace

bool Music::begin() {
  in = (uint8_t *)ps_malloc(IN_CAP);
  dec = MP3InitDecoder();
  feedLock = xSemaphoreCreateMutex();
  if (!in || !dec || !feedLock || !Library::begin()) return false;
  tls.useBundle();
  tls.setHandshakeTimeout(8);               // seconds
  prefs.begin("jarvis");
  if (prefs.isKey("music_vol")) gain = constrain(MAX_GAIN * prefs.getUChar("music_vol") / 100, MIN_GAIN, MAX_GAIN);
  // Core 1, with loop() (same priority: they take turns). On core 0, beside Wi-Fi and lwIP, the
  // stream came at 8-30 KB/s where the same paced read from loop() got 40 KB/s steady.
  return xTaskCreatePinnedToCore(task, "music", 8192, nullptr, 1, nullptr, 1) == pdPASS;
}

String Music::playRadio(const char *name, const char *genre, String *why) {
  off();
  source = RADIO;
  stationCount = 0;
  int found = 0;
  bool byGenre = genre && *genre;
  // The checked stations (stations.h) first. A genre: the catalogue fills up the rest; a genre
  // they don't have may be a name said as a genre («джаз»), so the name lookup still runs.
  if (byGenre && curatedByGenre(genre)) {
    int more = stationCount < MAX_STATIONS ? searchStations("tag", genre) : stationCount;
    found = more < 0 ? stationCount : more;
  }
  if (!found) {
    String q = name && *name ? name : byGenre ? genre : (*CURATED_DEFAULT ? CURATED_DEFAULT : RADIO_DEFAULT);
    if (curatedByName(q.c_str())) found = stationCount;
    else if (byGenre && !(name && *name)) found = searchStations("tag", genre);
    else {
      found = searchStations("name", q);
      String core = q;                       // «радио маяк» -> «маяк»: in the catalogue «Радио "Маяк"»
      core.replace("радио", "");
      core.replace("Радио", "");
      core.trim();
      if (found == 0 && core.length() && core != q) found = searchStations("name", core);
    }
  }
  if (found <= 0) {
    if (why) *why = found < 0 ? "каталог радиостанций недоступен" : "такой станции нет в каталоге";
    return "";
  }
  state = WAITING;                           // set before: in OFF the task closes what it opened
  if (!run(OPEN_FROM, 0)) {
    state = OFF;
    if (why) *why = "станции нашлись, но ни одна не открылась";
    return "";
  }
  return stations[current].name;
}

String Music::playTracks(const Library::Match &m) {
  off();
  source = TRACKS;
  queueCount = min(m.count, Library::MAX_MATCH);
  memcpy(queue, m.tracks, queueCount * sizeof(queue[0]));
  loopQueue = m.loop;
  if (loopQueue) shuffleQueue();
  Library::setInUse(true);                   // its track numbers are in the queue
  state = WAITING;
  if (!run(OPEN_FROM, 0)) {
    off();
    return "";
  }
  return itemName(current);
}

String Music::next() {
  if (state == OFF || current < 0) return "";
  heldOn = false;                              // "дальше" on a pause: play
  pause();
  state = WAITING;
  bool ok = source == TRACKS ? run(ADVANCE) : (run(CLOSE), run(OPEN_FROM, current + 1));
  if (!ok) {
    off();
    return "";
  }
  return itemName(current);
}

String Music::previous() {
  if (state == OFF || current < 0) return "";
  heldOn = false;
  pause();
  state = WAITING;
  if (!run(BACK)) {
    off();
    return "";
  }
  return itemName(current);
}

bool Music::stop() {
  bool was = state != OFF;
  off();
  return was;
}

void Music::pause() {
  if (state != PLAYING) return;
  state = WAITING;
  xSemaphoreTake(feedLock, portMAX_DELAY);   // a push in progress finishes; none after it
  xSemaphoreGive(feedLock);
  // a track goes on after the turn where it was heard: what is queued now gets flushed
  if (source == TRACKS && stream) {
    int32_t at = (int32_t)(openOffset + received - inLen) - (int32_t)(AudioOut::queuedMs() * bytesPerMs);
    resumeAt = at > 0 ? at : 0;
  }
}

bool Music::resume() {
  if (state == OFF || heldOn) return false;
  state = PLAYING;
  return true;
}

bool Music::on() { return state != OFF; }
bool Music::playing() { return state == PLAYING; }
bool Music::radio() { return source == RADIO; }
String Music::nowPlaying() { return state != OFF && current >= 0 ? itemName(current) : String(); }

int Music::volume() { return pctOf(gain); }

int Music::setVolume(int pct) {
  gain = constrain(MAX_GAIN * pct / 100, MIN_GAIN, MAX_GAIN);
  prefs.putUChar("music_vol", pctOf(gain));
  return pctOf(gain);
}

int Music::changeVolume(bool louder) {
  return setVolume(pctOf(louder ? gain * STEP : gain / STEP));
}

bool Music::hold() {
  if (state == OFF) return false;
  pause();
  state = WAITING;
  heldOn = true;
  heldAt = millis();
  Serial.println("[music] paused");
  return true;
}

bool Music::release() {
  heldOn = false;
  return resume();
}

bool Music::held() { return heldOn; }

int Music::finished() {
  if (heldOn && millis() - heldAt > MUSIC_HOLD_MS) {   // paused and forgotten: off, quietly
    Serial.println("[music] paused too long: off");
    off();
  }
  int e = ended;
  ended = 0;
  if (e) Library::setInUse(false);
  return e;
}
