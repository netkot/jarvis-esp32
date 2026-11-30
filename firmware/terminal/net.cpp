#include "net.h"

#include <DNSServer.h>
#include <WebServer.h>
#include <WiFi.h>

#include "audio_out.h"
#include "config.h"
#include "phrases.h"
#include "settings.h"

namespace {
using Settings::Id;

char apName[24];
bool portal = false;
uint32_t downSince = 0;          // Wi-Fi not connected since (0 = connected)
uint32_t triedAt = 0;            // the current network was asked for at
uint32_t promptAt = 0;
int prompts = 0;                 // said in this outage
bool offer = false;
bool useBuiltIn = false;         // trying the network from secrets.h instead of the set-up one

DNSServer dns;
WebServer web(80);
uint32_t activeAt = 0;           // the page was last asked for / a phone was connected
uint32_t restartAt = 0;          // after the answer has gone out and the phrase is said
String nets;                     // scan result as page buttons

void say(const int16_t *phrase, size_t bytes) {
  AudioOut::setRate(PHRASE_RATE);
  AudioOut::pushVoice((const uint8_t *)phrase, bytes);
}

// A set-up network that differs from the built-in one: both are tried in turn
bool twoNetworks() {
  return Settings::saved(Settings::WIFI_SSID_) && *Settings::builtIn(Settings::WIFI_SSID_) &&
         strcmp(Settings::builtIn(Settings::WIFI_SSID_), Settings::wifiSsid()) != 0;
}

void join() {
  const char *ssid = useBuiltIn ? Settings::builtIn(Settings::WIFI_SSID_) : Settings::wifiSsid();
  const char *pass = useBuiltIn ? Settings::builtIn(Settings::WIFI_PASS_) : Settings::wifiPass();
  Serial.printf("Wi-Fi: connecting to %s%s...\n", ssid, useBuiltIn ? " (built-in)" : "");
  WiFi.begin(ssid, pass);
  triedAt = millis();
}

// ---- the page -----------------------------------------------------------------------

String esc(const String &s) {
  String o;
  o.reserve(s.length() + 8);
  for (char c : s) {
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else if (c == '\'') o += "&#39;";
    else o += c;
  }
  return o;
}

const char HEAD[] = R"(<!doctype html><html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Jarvis: настройка</title><style>
body{font-family:system-ui,sans-serif;max-width:34rem;margin:0 auto;padding:1rem;background:#f4f4f6;color:#222}
h1{font-size:1.4rem;margin:.2rem 0}h2{font-size:1.05rem;margin:1.4rem 0 .4rem}
.about{background:#fff;border-radius:.6rem;padding:.8rem 1rem;font-size:.92rem;line-height:1.4}
label{display:block;margin:.6rem 0 .2rem;font-size:.9rem}
input{width:100%;box-sizing:border-box;padding:.55rem;font-size:1rem;border:1px solid #bbb;border-radius:.4rem}
.hint{font-size:.8rem;color:#666;margin-top:.2rem}
.nets button{margin:.2rem .3rem 0 0;padding:.35rem .6rem;border:1px solid #bbb;border-radius:1rem;background:#fff;font-size:.9rem}
.act{margin-top:1.4rem;display:flex;flex-wrap:wrap;gap:.5rem}
.act button{padding:.7rem 1.1rem;font-size:1rem;border:0;border-radius:.5rem;background:#ddd}
.act .main{background:#2b6de8;color:#fff}.act .warn{background:#f3d2d2}
a{color:#2b6de8}small{color:#666}
</style></head><body>)";

// A secret is never sent back to the page, only whether it is there
String secretHint(Id id) {
  const char *v = Settings::get(id);
  size_t n = strlen(v);
  if (!n) return "не задан";
  if (n < 12) return "задан";
  return String("задан, …") + esc(v + n - 4);
}

String field(const char *label, const char *name, Id id, const char *hint, bool secret = false) {
  String s = String("<label for=\"") + name + "\">" + label + "</label><input id=\"" + name + "\" name=\"" + name + "\"";
  if (secret)
    s += String(" type=\"password\" autocomplete=\"off\" placeholder=\"") + secretHint(id) + " — оставить как есть\"";
  else
    s += String(" value=\"") + esc(Settings::get(id)) + "\" autocapitalize=\"off\" autocorrect=\"off\"";
  s += ">";
  if (hint && *hint) s += String("<div class=\"hint\">") + hint + "</div>";
  return s;
}

void page() {
  activeAt = millis();
  String h;
  h.reserve(7000);
  h += HEAD;
  h += F("<h1>Jarvis — настройка</h1><div class=\"about\">Это голосовой терминал домашнего помощника "
         "<b>Jarvis</b>: микрофон, динамик и светодиодная лента на ESP32-S3. Услышав «Джарвис» или "
         "нажатие кнопки, он передаёт речь своему серверу на домашнем ПК (локальная LLM), а когда ПК "
         "выключен — в облако OpenAI, и проговаривает ответ. Умеет музыку и радио, свет, заметки, "
         "поиск в интернете.");
  if (*PROJECT_URL) h += String("<br>Проект: <a href=\"") + esc(PROJECT_URL) + "\">" + esc(PROJECT_URL) + "</a>";
  h += String("<br><small>Терминал ") + apName + ", прошивка " + FW_VERSION + "</small></div>";

  h += F("<form method=\"post\" action=\"/save\"><h2>Wi-Fi</h2>");
  h += field("Сеть", "ssid", Settings::WIFI_SSID_, "");
  h += "<div class=\"nets\">" + (nets.length() ? nets : String("<small>ищу сети…</small>")) +
       " <a href=\"/rescan\">обновить список</a></div>";
  h += String("<label for=\"pass\">Пароль</label><input id=\"pass\" name=\"pass\" type=\"password\" "
              "autocomplete=\"off\" placeholder=\"") +
       (*Settings::wifiPass() ? "задан — оставить как есть" : "без пароля") + "\">";
  h += F("<div class=\"hint\">Сменили сеть и оставили пароль пустым — сеть без пароля. Сеть из прошивки "
         "терминал всё равно пробует, если новая не отвечает.</div>");

  h += F("<h2>Сервер на ПК</h2>");
  h += field("Адрес (IP или имя)", "server", Settings::SERVER,
             "Где запущен server/server.py, порт 8765. Пока он недоступен, терминал работает через облако.");

  h += F("<h2>Облако</h2>");
  h += field("Ключ OpenAI", "openai", Settings::OPENAI, "Без ключа облачного режима нет.", true);
  h += field("Ключ Tavily (поиск в интернете)", "tavily", Settings::TAVILY, "", true);

  h += F("<h2>Реле света (Tuya)</h2>");
  h += field("Local key", "tuya_key", Settings::TUYA_KEY, "16 символов, из tuya/devices.json.", true);
  h += field("IP реле", "tuya_ip", Settings::TUYA_IP, "");

  h += F("<h2>Музыкальная библиотека</h2>");
  h += field("DLNA-сервер", "dlna", Settings::DLNA,
             "URL описания, например http://192.168.0.1:8200/rootDesc.xml. Пусто — найти в сети самому.");

  h += F("<div class=\"hint\" style=\"margin-top:1rem\">Ключи: пустое поле — оставить как есть, «-» — "
         "удалить.</div><div class=\"act\"><button class=\"main\">Сохранить и перезагрузить</button></div></form>"
         "<form method=\"post\" class=\"act\"><button formaction=\"/cancel\">Выйти без изменений</button>"
         "<button class=\"warn\" formaction=\"/reset\" onclick=\"return confirm('Вернуть все настройки из "
         "прошивки?')\">Сбросить к прошивке</button></form>"
         "<script>document.querySelectorAll('.nets button').forEach(b=>b.onclick=()=>{"
         "document.getElementById('ssid').value=b.dataset.n;document.getElementById('pass').focus()})</script>"
         "</body></html>");
  web.send(200, "text/html; charset=utf-8", h);
}

void bye(const String &text) {
  String h = HEAD;
  h += String("<h1>Jarvis</h1><div class=\"about\">") + text +
       "<br><br>Телефон можно вернуть в свою сеть.</div></body></html>";
  web.send(200, "text/html; charset=utf-8", h);
  restartAt = millis() + 1500;
}

String arg(const char *name) {
  String v = web.arg(name);
  v.trim();
  return v;
}

void save() {
  String ssid = arg("ssid");
  if (!ssid.length()) {
    web.send(400, "text/html; charset=utf-8", "Не указана сеть Wi-Fi. <a href=\"/\">Назад</a>");
    return;
  }
  bool newNet = ssid != Settings::wifiSsid();
  if (newNet) Settings::put(Settings::WIFI_SSID_, ssid);
  String pass = web.arg("pass");                 // not trimmed: a password may end in a space
  if (pass.length() || newNet) Settings::put(Settings::WIFI_PASS_, pass);

  struct { const char *name; Id id; bool secret; } plain[] = {
      {"server", Settings::SERVER, false},  {"openai", Settings::OPENAI, true},
      {"tavily", Settings::TAVILY, true},   {"tuya_key", Settings::TUYA_KEY, true},
      {"tuya_ip", Settings::TUYA_IP, false}, {"dlna", Settings::DLNA, false},
  };
  for (auto &f : plain) {
    if (!web.hasArg(f.name)) continue;
    String v = arg(f.name);
    if (f.secret) {
      if (!v.length()) continue;                 // left as it is
      if (v == "-") v = "";
    } else if (v == Settings::get(f.id)) continue;
    Settings::put(f.id, v);
  }
  Serial.printf("[setup] saved: Wi-Fi '%s'\n", ssid.c_str());
  say(PHRASE_SAVED, sizeof(PHRASE_SAVED));
  bye("Настройки сохранены, терминал перезагружается и подключится к сети «" + esc(ssid) + "».");
}

void scanDone() {
  int n = WiFi.scanComplete();
  if (n < 0) return;                             // running, or none asked for
  nets = "";
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (!s.length() || nets.indexOf("data-n=\"" + esc(s) + "\"") >= 0) continue;   // hidden / a second AP
    nets += "<button type=\"button\" data-n=\"" + esc(s) + "\">" + esc(s) +
            (WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? " 🔓" : "") + "</button>";
  }
  if (!nets.length()) nets = "<small>сетей не найдено</small>";
  WiFi.scanDelete();
}

}  // namespace

void Net::begin(const char *terminalId) {
  size_t n = strlen(terminalId);
  snprintf(apName, sizeof(apName), "Jarvis-%s", n > 4 ? terminalId + n - 4 : terminalId);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);                     // modem sleep adds tens of ms of latency
  WiFi.setAutoReconnect(true);
  join();
  downSince = millis();
}

bool Net::up() { return !portal && WiFi.status() == WL_CONNECTED; }
bool Net::offered() { return offer && !portal; }
bool Net::portalActive() { return portal; }

void Net::loop() {
  uint32_t now = millis();
  if (portal) {
    dns.processNextRequest();
    web.handleClient();
    scanDone();
    if (WiFi.softAPgetStationNum()) activeAt = now;
    if (!restartAt && now - activeAt > PORTAL_IDLE_MS) {
      Serial.println("[setup] nobody came: leaving");
      leavePortal();
    }
    // the phrase is said and the page has gone out (or 8 s: the phone may never take it)
    if (restartAt && now > restartAt && (!AudioOut::busy() || now > restartAt + 8000)) ESP.restart();
    return;
  }

  if (WiFi.status() == WL_CONNECTED) {
    downSince = 0;
    prompts = 0;
    offer = false;
    return;
  }
  if (!downSince) downSince = now;
  if (twoNetworks() && now - triedAt > WIFI_SWITCH_MS) {
    useBuiltIn = !useBuiltIn;
    WiFi.disconnect();
    join();
  }
  if (now - downSince > WIFI_PROMPT_MS && prompts < WIFI_PROMPTS &&
      (!prompts || now - promptAt > WIFI_PROMPT_REPEAT_MS) && !AudioOut::busy()) {
    Serial.println("[setup] no Wi-Fi: the button opens the setup point");
    say(PHRASE_NO_WIFI, sizeof(PHRASE_NO_WIFI));
    promptAt = now;
    prompts++;
    offer = true;
  }
}

void Net::startPortal() {
  if (portal) return;
  portal = true;
  Serial.printf("[setup] access point %s, http://192.168.4.1\n", apName);
  WiFi.setAutoReconnect(false);             // a station hunting for its network hops channels
  WiFi.disconnect();
  WiFi.mode(WIFI_AP_STA);                   // STA only for the scan
  WiFi.softAP(apName);
  delay(100);
  dns.setErrorReplyCode(DNSReplyCode::NoError);
  dns.start(53, "*", WiFi.softAPIP());      // every name -> us: the phone shows the page itself
  web.on("/", HTTP_GET, page);
  web.on("/save", HTTP_POST, save);
  web.on("/cancel", HTTP_POST, [] {
    say(PHRASE_SETUP_END, sizeof(PHRASE_SETUP_END));
    bye("Настройки не менялись, терминал перезагружается.");
  });
  web.on("/reset", HTTP_POST, [] {
    Settings::forgetAll();
    Serial.println("[setup] back to the built-in settings");
    say(PHRASE_SAVED, sizeof(PHRASE_SAVED));
    bye("Настройки возвращены к прошивке, терминал перезагружается.");
  });
  web.on("/rescan", HTTP_GET, [] {
    nets = "";
    WiFi.scanNetworks(true);
    web.sendHeader("Location", "/");
    web.send(302);
  });
  web.onNotFound([] {                        // captive portal checks (generate_204, hotspot-detect...)
    web.sendHeader("Location", "http://192.168.4.1/");
    web.send(302);
  });
  web.begin();
  nets = "";
  WiFi.scanNetworks(true);
  activeAt = millis();
  AudioOut::flush();
  say(PHRASE_SETUP, sizeof(PHRASE_SETUP));
}

void Net::leavePortal() {
  if (!portal || restartAt) return;
  say(PHRASE_SETUP_END, sizeof(PHRASE_SETUP_END));
  restartAt = millis();
}
