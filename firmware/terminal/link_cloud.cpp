#include "link_cloud.h"
#include <ArduinoJson.h>
#include <NetworkClientSecure.h>
#include <mbedtls/base64.h>
#include <time.h>
#include "config.h"
#include "settings.h"
#include "ws_client.h"
#include "audio_out.h"
#include "link.h"
#include "cloud_ca.h"
#include "cloud_prompt.h"
#include "cloud_tools.h"
#include "music.h"

namespace {

const uint32_t RATE = 24000;               // the API's PCM16 rate: requests, and answers unless CLOUD_OUT_8K
const size_t MAX_IN_SAMPLES = 2048;        // the longest sendAudio() chunk (an AUDIO frame is 1024)
const size_t UP_CAP = MAX_IN_SAMPLES * 3 / 2 + 4;
const size_t TX_CAP = 64 + (UP_CAP * 2 + 2) / 3 * 4;  // one append event: JSON around the base64
const size_t PCM_CAP = 48 * 1024;          // one decoded audio delta (seen up to ~19 KB)

NetworkClientSecure tls;
WsClient ws(tls);
int16_t *up = nullptr;                     // 24 kHz samples of the chunk being sent
char *tx = nullptr;                        // the append event being sent
uint8_t *pcm = nullptr;                    // the audio delta just received

const int MAX_CALLS = 4;

// Responses asked for (response.create) and not finished (response.done) yet, and how many
// of them were cut off by the user: their audio and their end are ignored. The API handles
// events in order, so the cut-off ones always finish first.
// The answer to the request that cut them off is asked for only once they are done
// (pendingCreate). It costs nothing: the API makes an answer in a second or two and sends it
// faster than our TCP window lets in (~150 KB/s), so the new answer's events would queue
// behind the old audio anyway. Asked for earlier, it was refused ("already has an active
// response"), and the model saw the cut-off answer's function calls without results; those
// now get a "cancelled" result first (cutCalls).
int outstanding = 0, stale = 0;
bool pendingCreate = false;
String cutCalls[MAX_CALLS];
int cutCount = 0;
bool spoke = false;                        // the current answer has started playing
uint32_t waitSince = 0;                    // request sent, answer not finished (0 = none)
uint32_t connectedAt = 0, lastTurnAt = 0, lastPing = 0;
int16_t prevSample = 0;                    // 16 -> 24 kHz resampler state
int phase = 0;

// Function calls of the response in progress (cloud_tools.cpp), run as they arrive; their
// results go back once the response is done, and the model is asked to go on with them.
const int MAX_ROUNDS = 3;                  // call -> answer -> call...: a model stuck in a loop stops here
struct Call { String id, output; };
Call calls[MAX_CALLS];
int callCount = 0, rounds = 0;
// Per response, for the log: how much audio came and how fast (slower than real time = it stutters)
size_t audioBytes = 0;
uint32_t firstAudioAt = 0;

// Conversation items, oldest first: every turn re-sends all of them to the model (and they
// are paid for), so old ones are deleted.
const int ITEM_CAP = CLOUD_KEEP_ITEMS + 8;
char items[ITEM_CAP][48];
int itemCount = 0;

bool sendText(const char *json, size_t len) {
  return ws.send(WsClient::TEXT, (const uint8_t *)json, len);
}

bool sendText(const char *json) { return sendText(json, strlen(json)); }

bool sendJson(JsonDocument &doc) {
  String s;
  serializeJson(doc, s);
  return sendText(s.c_str(), s.length());
}

// The prompt plus today's date (SNTP, local time) and the notes. No time of day (get_time has it):
// the instructions open every request, and the cache, ~30x cheaper for audio, only covers a
// request that begins as the last one did. With the minutes in them, refreshed before each turn,
// next to nothing came from the cache.
String today;                              // the date in the instructions now
String instructions() {
  today = Tools::clock(false);
  String s = CLOUD_PROMPT;
  s += today.length() ? "\nСегодня " + today + "." : String("\nСегодняшняя дата неизвестна.");
  s += "\n" + Tools::notes();
  return s;
}

// What the model was billed for (response.done "usage"), in dollars at CLOUD_PRICE_*.
float spentConnection = 0, spentBoot = 0;
void logUsage(JsonObject u) {
  if (u.isNull()) return;
  int inText = u["input_token_details"]["text_tokens"] | 0, inAudio = u["input_token_details"]["audio_tokens"] | 0;
  int cText = u["input_token_details"]["cached_tokens_details"]["text_tokens"] | 0;
  int cAudio = u["input_token_details"]["cached_tokens_details"]["audio_tokens"] | 0;
  int outText = u["output_token_details"]["text_tokens"] | 0, outAudio = u["output_token_details"]["audio_tokens"] | 0;
  float usd = ((inText - cText) * CLOUD_PRICE_TEXT_IN + cText * CLOUD_PRICE_TEXT_CACHED +
               (inAudio - cAudio) * CLOUD_PRICE_AUDIO_IN + cAudio * CLOUD_PRICE_AUDIO_CACHED +
               outText * CLOUD_PRICE_TEXT_OUT + outAudio * CLOUD_PRICE_AUDIO_OUT) / 1e6f;
  spentConnection += usd;
  spentBoot += usd;
  Serial.printf("[cloud] tokens in: text %d (%d cached), audio %d (%d cached); out: text %d, audio %d; "
                "$%.4f, this connection $%.3f, since boot $%.3f\n", inText, cText, inAudio, cAudio, outText,
                outAudio, usd, spentConnection, spentBoot);
}

void sendSession(bool full) {
  JsonDocument doc;
  doc["type"] = "session.update";
  JsonObject se = doc["session"].to<JsonObject>();
  se["type"] = "realtime";
  se["instructions"] = instructions();
  if (full) {
    se["output_modalities"][0] = "audio";
    JsonObject in = se["audio"]["input"].to<JsonObject>();
    in["format"]["type"] = "audio/pcm";
    in["format"]["rate"] = RATE;
    in["turn_detection"] = nullptr;          // the end of the request is ours (VADNet / button)
    if (CLOUD_TRANSCRIBE) {
      in["transcription"]["model"] = "gpt-4o-mini-transcribe";
      in["transcription"]["language"] = "ru";
    }
    JsonObject out = se["audio"]["output"].to<JsonObject>();
    if (CLOUD_OUT_8K) out["format"]["type"] = "audio/pcmu";   // 8 kHz only
    else {
      out["format"]["type"] = "audio/pcm";
      out["format"]["rate"] = RATE;
    }
    out["voice"] = CLOUD_VOICE;
    JsonDocument tools;
    deserializeJson(tools, Tools::definitions());
    se["tools"] = tools.as<JsonArray>();
    se["tool_choice"] = "auto";
  }
  sendJson(doc);
}

void deleteItem(int i) {
  char ev[96];
  int n = snprintf(ev, sizeof(ev), "{\"type\":\"conversation.item.delete\",\"item_id\":\"%s\"}", items[i]);
  sendText(ev, n);
  memmove(items[i], items[i + 1], (itemCount - i - 1) * sizeof(items[0]));
  itemCount--;
}

void addItem(const char *id) {
  if (!id || !*id || strlen(id) >= sizeof(items[0])) return;
  for (int i = 0; i < itemCount; i++)
    if (!strcmp(items[i], id)) return;
  if (itemCount == ITEM_CAP) deleteItem(0);
  strcpy(items[itemCount++], id);
}

// The turn is over; the radio, paused for it (or just switched on in it), goes on after the
// answer: it is queued behind it.
void turnOver() {
  Turn::idle();
  if (Music::resume()) Turn::music();
}

// fresh = a new request; otherwise the model goes on with the results of its function calls
void createResponse() {
  sendText("{\"type\":\"response.create\"}");
  outstanding++;
}

void requestAnswer(bool fresh = true) {
  if (stale) pendingCreate = true;           // once the cut-off answer is done (see above)
  else createResponse();
  waitSince = millis();
  callCount = 0;
  if (!fresh) {
    if (spoke) {                             // it spoke before the call: "thinking" until the results are in
      spoke = false;
      Turn::thinking();
    }
    return;
  }
  spoke = false;
  rounds = 0;
  Turn::thinking();
}

void runCall(JsonObject item) {
  const char *name = item["name"] | "";
  const char *args = item["arguments"] | "{}";
  if (callCount == MAX_CALLS) return;
  uint32_t t0 = millis();
  String out = Tools::call(name, args);
  Serial.printf("[tool] %s %s -> %s (%u ms)\n", name, args, out.c_str(), (unsigned)(millis() - t0));
  calls[callCount++] = {String((const char *)(item["call_id"] | "")), out};
}

void sendCallOutput(const String &callId, const String &output) {
  JsonDocument doc;
  doc["type"] = "conversation.item.create";
  doc["item"]["type"] = "function_call_output";
  doc["item"]["call_id"] = callId;
  doc["item"]["output"] = output;
  sendJson(doc);
}

void sendCallOutputs() {
  for (int i = 0; i < callCount; i++) sendCallOutput(calls[i].id, calls[i].output);
  if (Tools::notesChanged()) sendSession(false);   // the new notes are in the instructions at once
}

// The last cut-off answer is done: close its function calls, then ask for the new answer.
void afterCutOff() {
  for (int i = 0; i < cutCount; i++)
    sendCallOutput(cutCalls[i], "Прервано: пользователь перебил ответ и спросил другое.");
  cutCount = 0;
  if (pendingCreate) {
    pendingCreate = false;
    createResponse();
  }
}

// "type" comes first in the API's events: no need to parse a 26 KB delta to see what it is.
bool isType(const uint8_t *data, size_t len, const char *type) {
  char pat[64];
  int n = snprintf(pat, sizeof(pat), "\"type\":\"%s\"", type);
  size_t scan = len < 96 ? len : 96;
  return memmem(data, scan, pat, n) != nullptr;
}

// ---- 8 kHz mu-law answers (CLOUD_OUT_8K) -> 24 kHz PCM, the rate everything else plays at ----
// G.711 mu-law decode, then x3 interpolation by a polyphase windowed-sinc FIR, 8 taps a phase:
// linear interpolation leaves images of the voice at 4-8 kHz, heard as a hiss.

const int UP = 3, TAPS = 8;
float fir[UP][TAPS];
float hist[TAPS];                          // the last 8 kHz samples, newest first

void makeFir() {
  const int N = UP * TAPS;
  for (int n = 0; n < N; n++) {
    float t = (n - (N - 1) / 2.0f) / UP;    // in 8 kHz samples from the centre
    float sinc = fabsf(t) < 1e-6f ? 1 : sinf(PI * t) / (PI * t);
    float hann = 0.5f - 0.5f * cosf(2 * PI * (n + 0.5f) / N);
    fir[n % UP][n / UP] = sinc * hann;      // y[3m + p] = sum_k h[3k + p] * x[m - k]
  }
  for (int p = 0; p < UP; p++) {            // each phase passes DC unchanged
    float sum = 0;
    for (int k = 0; k < TAPS; k++) sum += fir[p][k];
    for (int k = 0; k < TAPS; k++) fir[p][k] /= sum;
  }
}

int16_t ulaw(uint8_t u) {
  u = ~u;
  int t = (((u & 0x0F) << 3) + 0x84) << ((u & 0x70) >> 4);
  return (u & 0x80) ? 0x84 - t : t - 0x84;
}

void playUlaw(const uint8_t *u, size_t n) {
  static int16_t out[256 * UP];
  while (n) {
    size_t k = n < 256 ? n : 256, m = 0;
    for (size_t i = 0; i < k; i++) {
      memmove(hist + 1, hist, (TAPS - 1) * sizeof(hist[0]));
      hist[0] = ulaw(u[i]);
      for (int p = 0; p < UP; p++) {
        float y = 0;
        for (int j = 0; j < TAPS; j++) y += fir[p][j] * hist[j];
        out[m++] = (int16_t)constrain(lroundf(y), -32768L, 32767L);
      }
    }
    audioBytes += m * 2;
    Turn::audio((const uint8_t *)out, m * 2);
    u += k;
    n -= k;
  }
}

void onAudioDelta(const uint8_t *data, size_t len) {
  if (stale) return;                       // the rest of an answer the user cut off
  const uint8_t *b = (const uint8_t *)memmem(data, len, "\"delta\":\"", 9);
  if (!b) return;
  b += 9;
  const uint8_t *e = (const uint8_t *)memchr(b, '"', data + len - b);
  if (!e) return;
  size_t n = 0;
  if (mbedtls_base64_decode(pcm, PCM_CAP, &n, b, e - b) != 0) {
    Serial.println("[cloud] bad audio delta");
    return;
  }
  if (!spoke) {
    spoke = true;
    Serial.printf("[cloud] first audio after %u ms\n", (unsigned)(millis() - waitSince));
    Turn::speaking();
  }
  if (!audioBytes) {
    firstAudioAt = millis();
    memset(hist, 0, sizeof(hist));           // a new answer: no tail of the last one in the filter
  }
  if (CLOUD_OUT_8K) playUlaw(pcm, n);
  else {
    audioBytes += n;
    Turn::audio(pcm, n);
  }
}

void onMessage(uint8_t opcode, const uint8_t *data, size_t len) {
  if (opcode != WsClient::TEXT) return;
  if (isType(data, len, "response.output_audio.delta")) {
    onAudioDelta(data, len);
    return;
  }
  JsonDocument filter;
  filter["type"] = true;
  filter["error"]["message"] = true;
  filter["error"]["code"] = true;
  filter["transcript"] = true;
  filter["item"]["id"] = true;
  filter["item"]["type"] = true;
  filter["item"]["name"] = true;
  filter["item"]["call_id"] = true;
  filter["item"]["arguments"] = true;
  filter["response"]["status"] = true;
  filter["response"]["status_details"] = true;
  filter["response"]["usage"] = true;
  JsonDocument ev;
  if (deserializeJson(ev, data, len, DeserializationOption::Filter(filter))) return;
  const char *type = ev["type"] | "";

  if (!strcmp(type, "conversation.item.added") || !strcmp(type, "conversation.item.created")) {
    addItem(ev["item"]["id"]);
  } else if (!strcmp(type, "response.output_item.done")) {
    if (ev["item"]["type"] != "function_call") return;
    if (!stale) runCall(ev["item"]);
    else if (cutCount < MAX_CALLS) cutCalls[cutCount++] = (const char *)(ev["item"]["call_id"] | "");
  } else if (!strcmp(type, "conversation.item.input_audio_transcription.completed")) {
    Serial.printf("user: %s\n", (const char *)(ev["transcript"] | ""));
  } else if (!strcmp(type, "response.output_audio_transcript.done")) {
    Serial.printf("jarvis: %s\n", (const char *)(ev["transcript"] | ""));
  } else if (!strcmp(type, "response.created")) {
    Serial.printf("[cloud] response created (%d asked, %d cut off)\n", outstanding, stale);
  } else if (!strcmp(type, "response.done")) {
    const char *status = ev["response"]["status"] | "?";
    String det;
    if (strcmp(status, "completed")) serializeJson(ev["response"]["status_details"], det);
    Serial.printf("[cloud] response %s%s%s: %.1f s of audio in %u ms%s\n", status, det.length() ? " " : "",
                  det.c_str(), audioBytes / (2.0f * RATE),
                  (unsigned)(audioBytes ? millis() - firstAudioAt : 0), stale ? " (cut off)" : "");
    audioBytes = 0;
    logUsage(ev["response"]["usage"]);
    if (outstanding > 0) outstanding--;
    if (stale > 0) {
      if (!--stale) afterCutOff();
      return;
    }
    waitSince = 0;
    if (callCount && rounds < MAX_ROUNDS) {  // the model called functions: give it the results
      rounds++;
      sendCallOutputs();
      requestAnswer(false);
      return;
    }
    if (callCount) Serial.println("[cloud] too many function call rounds, stopping");
    callCount = 0;
    Turn::streamEnd();
    turnOver();
    // Trimmed in one go, down to CLOUD_TRIM_ITEMS: each delete changes how the requests begin,
    // and the next request is paid for in full
    if (itemCount > CLOUD_KEEP_ITEMS)
      while (itemCount > CLOUD_TRIM_ITEMS) deleteItem(0);
  } else if (!strcmp(type, "error")) {
    // response_cancel_not_active is harmless (it had finished on its own), but logged all the same
    const char *code = ev["error"]["code"] | "";
    Serial.printf("[cloud] error %s: %s\n", code, (const char *)(ev["error"]["message"] | ""));
  } else if (!strcmp(type, "session.created")) {
    Serial.println("[cloud] session created");
  }
}

}  // namespace

bool LinkCloud::available() {
  return strlen(Settings::openaiKey()) > 8;
}

bool LinkCloud::begin() {
  up = (int16_t *)ps_malloc(UP_CAP * 2);
  tx = (char *)ps_malloc(TX_CAP);
  pcm = (uint8_t *)ps_malloc(PCM_CAP);
  makeFir();
  tls.setCACert(CLOUD_CA);
  tls.setHandshakeTimeout(10);              // seconds
  Tools::begin();
  return up && tx && pcm && ws.begin() && Music::begin();
}

bool LinkCloud::connect() {
  char path[96], auth[256];
  snprintf(path, sizeof(path), "/v1/realtime?model=%s", CLOUD_MODEL);
  snprintf(auth, sizeof(auth), "Authorization: Bearer %s\r\n", Settings::openaiKey());
  uint32_t t0 = millis();
  Serial.printf("[cloud] connecting (heap %u, largest block %u)\n", (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  if (!ws.connect(CLOUD_HOST, 443, path, CLOUD_CONNECT_TIMEOUT_MS, auth)) {
    char err[100] = "";
    tls.lastError(err, sizeof(err));
    Serial.printf("[cloud] connect failed after %u ms %s\n", (unsigned)(millis() - t0), err);
    return false;
  }
  outstanding = stale = itemCount = callCount = cutCount = 0;
  spentConnection = 0;
  pendingCreate = false;
  audioBytes = 0;
  waitSince = 0;
  connectedAt = lastPing = millis();
  lastTurnAt = 0;
  AudioOut::setRate(RATE);
  sendSession(true);
  Serial.printf("[cloud] connected to wss://%s (%s) in %u ms\n", CLOUD_HOST, CLOUD_MODEL,
                (unsigned)(millis() - t0));
  return true;
}

bool LinkCloud::connected() { return ws.connected(); }

void LinkCloud::close() { ws.close(); }

void LinkCloud::poll() {
  if (!ws.connected()) return;
  ws.poll(onMessage);
  uint32_t now = millis();
  // Waiting for an answer and nothing at all has come for that long. Not counted from the
  // request: a long answer on a slow link (or the tail of a cut-off one) takes longer, alive.
  if (waitSince && now - waitSince > CLOUD_REPLY_TIMEOUT_MS && ws.idleMs() > CLOUD_REPLY_TIMEOUT_MS) {
    Serial.println("[cloud] no answer, reconnecting");
    ws.close();
  } else if (ws.idleMs() > DEAD_IDLE_MS) {
    Serial.println("[cloud] link silent, reconnecting");
    ws.close();
  } else if (ws.idleMs() > PING_IDLE_MS && now - lastPing > PING_IDLE_MS) {
    ws.send(WsClient::PING, nullptr, 0);
    lastPing = now;
  }
}

void LinkCloud::housekeep() {
  if (!ws.connected() || outstanding) return;
  uint32_t now = millis();
  if (now - connectedAt > CLOUD_SESSION_MS) {
    Serial.println("[cloud] renewing the session");
    connect();                               // a fresh conversation, too
  } else if (itemCount && lastTurnAt && now - lastTurnAt > CLOUD_FORGET_MS) {
    Serial.printf("[cloud] long pause: forgetting %d items\n", itemCount);
    while (itemCount) deleteItem(itemCount - 1);
  }
}

void LinkCloud::beginTurn() {
  if (!ws.connected()) return;
  Music::pause();                            // before startTurn() flushes the speaker queue
  if (outstanding > stale) {                 // an answer is still coming: cut it off
    sendText("{\"type\":\"response.cancel\"}");
    stale = outstanding;
    waitSince = 0;
    // calls it has made already get no follow-up answer, just a result that closes them
    for (int i = 0; i < callCount && cutCount < MAX_CALLS; i++) cutCalls[cutCount++] = calls[i].id;
    callCount = 0;
  }
  pendingCreate = false;                     // a request still waiting merges into this one
  sendText("{\"type\":\"input_audio_buffer.clear\"}");
  if (Tools::clock(false) != today) sendSession(false);   // a new day, or SNTP has the time now
  prevSample = 0;
  phase = 0;
}

// 16 -> 24 kHz by linear interpolation: 3 output samples per 2 input ones. phase is where the
// next output sample falls between the previous input sample and the current one, in thirds.
void LinkCloud::sendAudio(const int16_t *in, size_t samples) {
  if (!ws.connected()) return;
  while (samples) {
    size_t k = samples < MAX_IN_SAMPLES ? samples : MAX_IN_SAMPLES;
    size_t m = 0;
    for (size_t i = 0; i < k; i++) {
      int32_t x = in[i];
      for (; phase < 3; phase += 2) up[m++] = prevSample + (x - prevSample) * phase / 3;
      phase -= 3;
      prevSample = x;
    }
    static const char head[] = "{\"type\":\"input_audio_buffer.append\",\"audio\":\"";
    size_t h = sizeof(head) - 1, n = 0;
    memcpy(tx, head, h);
    mbedtls_base64_encode((unsigned char *)tx + h, TX_CAP - h - 3, &n, (const unsigned char *)up, m * 2);
    memcpy(tx + h + n, "\"}", 2);
    sendText(tx, h + n + 2);
    in += k;
    samples -= k;
  }
}

void LinkCloud::endTurn(bool heard) {
  if (!ws.connected()) return;
  lastTurnAt = millis();
  if (!heard) {                              // nobody spoke: don't pay for an answer to silence
    sendText("{\"type\":\"input_audio_buffer.clear\"}");
    Turn::thinking();
    turnOver();                              // "didn't catch that", as the server does
    return;
  }
  sendText("{\"type\":\"input_audio_buffer.commit\"}");
  requestAnswer();
}

bool LinkCloud::ask(const char *text) {
  if (!ws.connected()) return false;
  beginTurn();
  JsonDocument doc;
  doc["type"] = "conversation.item.create";
  JsonObject item = doc["item"].to<JsonObject>();
  item["type"] = "message";
  item["role"] = "user";
  item["content"][0]["type"] = "input_text";
  item["content"][0]["text"] = text;
  sendJson(doc);
  lastTurnAt = millis();
  requestAnswer();
  return true;
}
