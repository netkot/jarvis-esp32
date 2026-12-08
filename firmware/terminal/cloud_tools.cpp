#include "cloud_tools.h"
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <Preferences.h>
#include "config.h"
#include "settings.h"
#include "cloud_ca.h"
#include "audio_out.h"
#include "led.h"
#include "music.h"
#include "tuya.h"
#include "battery.h"
#include "timer.h"

namespace {

Preferences prefs;          // NVS: notes; LED settings (the keys link_local.cpp uses)
bool changed = false;
// Web search over HTTPS. The connection is closed after every search: kept open it holds ~50 KB
// of internal RAM (the largest free block fell from 102 to 35 KB, too little to reconnect the
// cloud safely), and the next search 46 s later was only 0.2 s faster with it.
NetworkClientSecure searchTls;
HTTPClient searchHttp;

const char DEFINITIONS[] = R"([
{"type":"function","name":"get_time",
 "description":"Текущее время и дата. Вызывай, когда спрашивают, который час, сколько времени, или нужно точное время.",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"battery_state",
 "description":"Заряд батареи терминала в процентах («сколько заряда», «как батарея»). Назови только проценты, напряжение — если спросят.",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"set_light",
 "description":"Включить или выключить свет («включи свет», «погаси свет»).",
 "parameters":{"type":"object","properties":{
  "on":{"type":"boolean","description":"true — включить, false — выключить."}},
  "required":["on"]}},
{"type":"function","name":"light_state",
 "description":"Горит ли сейчас свет («свет включён?», «горит ли свет»).",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"get_weather",
 "description":"Погода сейчас и прогноз до 10 дней, восход и закат. Вызывай при любом вопросе о погоде, температуре, осадках, ветре, о том, что надеть, о восходе или закате.",
 "parameters":{"type":"object","properties":{
  "city":{"type":"string","description":"Город по-русски в именительном падеже, например «Берлин». Не указывай, если город не назван: тогда домашний город."},
  "first_day":{"type":"integer","description":"С какого дня: 0 — сегодня, 1 — завтра, 2 — послезавтра и так далее, до 9. День недели считай от текущей даты."},
  "days":{"type":"integer","description":"Сколько дней, 1–10. На «какая погода?» без уточнений — 2: сегодня и завтра."}}}},
{"type":"function","name":"web_search",
 "description":"Поиск в интернете: новости, курсы валют, цены, результаты матчей, события, факты о людях, местах и вещах, в которых ты не уверен или которые могли измениться. Не для погоды — для неё get_weather.",
 "parameters":{"type":"object","properties":{
  "query":{"type":"string","description":"Поисковый запрос, понятный без разговора: с именами, городом, датой, если они важны. «Какой курс?» после разговора о долларе — «курс доллара к евро сегодня»."},
  "topic":{"type":"string","enum":["general","news"],"description":"news — для новостей и свежих событий, иначе general."}},
  "required":["query"]}},
{"type":"function","name":"set_led_brightness",
 "description":"Яркость светодиодной ленты терминала. Обычная — 25 процентов, минимум — 5, максимум — 100, 0 — выключить ленту.",
 "parameters":{"type":"object","properties":{
  "percent":{"type":"integer","description":"Новая яркость, 0–100, если названо число или «обычная / минимум / максимум»."},
  "change":{"type":"string","enum":["brighter","dimmer"],"description":"Или «ярче» / «тусклее» без числа."}}}},
{"type":"function","name":"next_led_effect",
 "description":"Переключить эффект ленты под музыку на следующий («переключи эффект»).",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"play_music",
 "description":"Включить музыку из домашней библиотеки: исполнителя, альбом, песню, жанр или плейлист («включи Кино», «поставь альбом Сестра Хаос», «включи песню Группа крови», «включи рок»). Без запроса («включи музыку») — всю библиотеку вперемешку.",
 "parameters":{"type":"object","properties":{
  "query":{"type":"string","description":"Что искать, как это пишется: иностранные исполнители и песни — латиницей в оригинале («Daft Punk», «Metallica»), русские — кириллицей в именительном падеже («Кино», «Аквариум»). Можно с исполнителем: «Аквариум Сестра Хаос»."},
  "kind":{"type":"string","enum":["artist","album","title","genre","playlist"],"description":"Если сказано, что это: группа / исполнитель, альбом, песня, жанр, плейлист."}}}},
{"type":"function","name":"play_radio",
 "description":"Включить интернет-радио, только когда просят радио: станцию по названию или жанр. «Включи радио» без уточнений — без аргументов, заиграет станция по умолчанию.",
 "parameters":{"type":"object","properties":{
  "name":{"type":"string","description":"Название станции в именительном падеже: «Хит FM», «Kiss FM», «Радио Roks», «Наше Радио», «Мелодия FM», «Radio Jazz», «Шлягер FM»."},
  "genre":{"type":"string","description":"Или жанр — английский тег каталога в нижнем регистре: jazz, rock, classical, pop, dance, electronic, house, trance, retro, disco, lounge, chillout, relax, blues, metal, ambient, lofi, hip-hop, reggae, country, chanson, folk, news, kids."}}}},
{"type":"function","name":"next_track",
 "description":"Следующая песня или станция («следующая», «дальше», «переключи», «другую»).",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"previous_track",
 "description":"Предыдущая песня или станция — та, что играла перед этой («предыдущая», «прошлую», «назад», «верни прошлую»).",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"set_timer",
 "description":"Поставить таймер («поставь таймер на 5 минут», «засеки полчаса», «таймер на 1 час 20 минут»). Когда время выйдет, колонка зазвенит сама. Если время не назвали — спроси, на сколько.",
 "parameters":{"type":"object","properties":{
  "seconds":{"type":"integer","description":"Длительность в секундах: 5 минут = 300, полчаса = 1800, полторы минуты = 90."}},
  "required":["seconds"]}},
{"type":"function","name":"timer_state",
 "description":"Сколько осталось на таймерах («сколько осталось?», «сколько на таймере?»).",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"cancel_timer",
 "description":"Отменить все таймеры («отмени таймер», «выключи таймер»).",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"now_playing",
 "description":"Что сейчас играет: песня с исполнителем или станция («что играет?», «что за песня?»).",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"pause_music",
 "description":"Поставить музыку или радио на паузу, чтобы потом продолжить с того же места («пауза», «поставь на паузу», «приостанови»). Не путай со стопом.",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"resume_music",
 "description":"Продолжить музыку, стоящую на паузе («продолжи», «играй дальше», «сними с паузы»; «включи музыку», пока она на паузе).",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"stop_music",
 "description":"Выключить музыку или радио («стоп», «хватит», «выключи музыку»).",
 "parameters":{"type":"object","properties":{}}},
{"type":"function","name":"set_volume",
 "description":"Громкость: музыки и радио или твоего голоса. «Громче» / «тише» — на шаг; число — в процентах. Чью громкость менять, решает сама функция, если не уточнили.",
 "parameters":{"type":"object","properties":{
  "target":{"type":"string","enum":["music","voice"],"description":"Только если уточнили: music — «музыку тише», «радио громче»; voice — «говори тише», «твой голос громче». Без уточнения не указывай: тогда музыка, если играет, иначе голос."},
  "percent":{"type":"integer","description":"Громкость 5–100, если названо число или «на максимум» (100)."},
  "change":{"type":"string","enum":["louder","quieter"],"description":"Или «громче» / «тише» без числа."}}}},
{"type":"function","name":"remember",
 "description":"Запомнить надолго короткий факт о пользователе или доме, когда просят запомнить или когда пользователь сообщает о себе то, что пригодится потом.",
 "parameters":{"type":"object","properties":{
  "note":{"type":"string","description":"Факт одной короткой фразой, от третьего лица: «Пользователя зовут Иван»."}},
  "required":["note"]}},
{"type":"function","name":"forget",
 "description":"Забыть заметку, когда просят забыть или она устарела.",
 "parameters":{"type":"object","properties":{
  "number":{"type":"integer","description":"Номер заметки из списка в инструкциях."}},
  "required":["number"]}}
])";

const int MAX_NOTES = 15;
const size_t MAX_NOTE = 200, MAX_NOTES_BYTES = 1500;   // all of them go into every request

// ---- weather: Open-Meteo, no key; plain HTTP, so no second TLS session next to the cloud's ----

// The home city: HOME_CITY_* in secrets.h (HOME_* in .env for the prototype), see config.h
const float HOME_LAT = HOME_CITY_LAT, HOME_LON = HOME_CITY_LON;
const char HOME_CITY[] = HOME_CITY_NAME;

const char *const WEEKDAYS[] = {"понедельник", "вторник", "среда", "четверг", "пятница", "суббота",
                                "воскресенье"};
const char *const MONTHS[] = {"января", "февраля", "марта", "апреля", "мая", "июня", "июля",
                              "августа", "сентября", "октября", "ноября", "декабря"};

// WMO weather code -> description (the same table as prototype/assistant_tools.py)
const char *wmo(int code) {
  switch (code) {
    case 0: return "ясно";
    case 1: return "преимущественно ясно";
    case 2: return "переменная облачность";
    case 3: return "пасмурно";
    case 45: return "туман";
    case 48: return "туман с изморозью";
    case 51: return "лёгкая морось";
    case 53: return "морось";
    case 55: return "сильная морось";
    case 56: return "ледяная морось";
    case 57: return "сильная ледяная морось";
    case 61: return "небольшой дождь";
    case 63: return "дождь";
    case 65: return "сильный дождь";
    case 66: return "ледяной дождь";
    case 67: return "сильный ледяной дождь";
    case 71: return "небольшой снег";
    case 73: return "снег";
    case 75: return "сильный снег";
    case 77: return "снежная крупа";
    case 80: return "кратковременный дождь";
    case 81: return "ливень";
    case 82: return "сильный ливень";
    case 85: return "снегопад";
    case 86: return "сильный снегопад";
    case 95: return "гроза";
    case 96: return "гроза с градом";
    case 99: return "сильная гроза с градом";
    default: return "без осадков";
  }
}

bool httpJson(const String &url, JsonDocument &doc, JsonDocument &filter) {
  HTTPClient http;
  http.setTimeout(4000);
  http.setConnectTimeout(3000);
  if (!http.begin(url)) return false;
  int code = http.GET();
  bool ok = code == 200 &&
            !deserializeJson(doc, http.getString(), DeserializationOption::Filter(filter));
  if (!ok) Serial.printf("[tool] HTTP %d: %s\n", code, url.c_str());
  http.end();
  return ok;
}

String urlEncode(const char *s) {
  String out;
  char hex[4];
  for (; *s; s++) {
    uint8_t c = *s;
    if (isalnum(c) || c == '-' || c == '_' || c == '.') out += (char)c;
    else {
      snprintf(hex, sizeof(hex), "%%%02X", c);
      out += hex;
    }
  }
  return out;
}

bool geocode(const char *city, float &lat, float &lon, String &name) {
  JsonDocument filter, doc;
  filter["results"][0]["name"] = true;
  filter["results"][0]["latitude"] = true;
  filter["results"][0]["longitude"] = true;
  String url = "http://geocoding-api.open-meteo.com/v1/search?count=1&language=ru&format=json&name=";
  url += urlEncode(city);
  if (!httpJson(url, doc, filter) || !doc["results"][0]["name"].is<const char *>()) return false;
  lat = doc["results"][0]["latitude"];
  lon = doc["results"][0]["longitude"];
  name = (const char *)doc["results"][0]["name"];
  return true;
}

String deg(float t) { return String((int)lroundf(t)) + "°"; }

// "четверг, 29 октября" from "2026-10-29"
String dayName(const char *iso) {
  struct tm t = {};
  t.tm_year = atoi(iso) - 1900;
  t.tm_mon = atoi(iso + 5) - 1;
  t.tm_mday = atoi(iso + 8);
  t.tm_hour = 12;
  mktime(&t);                               // fills in tm_wday
  return String(WEEKDAYS[(t.tm_wday + 6) % 7]) + ", " + t.tm_mday + " " + MONTHS[t.tm_mon];
}

String weather(JsonDocument &args) {
  float lat = HOME_LAT, lon = HOME_LON;
  String name = HOME_CITY;
  const char *city = args["city"] | "";
  if (*city && strcmp(city, HOME_CITY) && !geocode(city, lat, lon, name))
    return String("Город «") + city + "» не найден.";
  int first = constrain((int)(args["first_day"] | 0), 0, 9);
  int days = constrain((int)(args["days"] | 2), 1, 10 - first);

  char url[400];
  snprintf(url, sizeof(url),
           "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&timezone=auto"
           "&forecast_days=%d&wind_speed_unit=ms"
           "&current=temperature_2m,apparent_temperature,weather_code,wind_speed_10m"
           "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,"
           "sunrise,sunset",
           lat, lon, first + days);
  JsonDocument filter, d;
  filter["current"] = true;
  filter["daily"] = true;
  if (!httpJson(url, d, filter)) return "Погоду узнать не удалось.";

  JsonObject day = d["daily"];
  String s = "Погода, " + name + ": ";
  if (first == 0) {
    JsonObject cur = d["current"];
    s += String("сейчас ") + wmo(cur["weather_code"]) + ", " + deg(cur["temperature_2m"]) +
         ", ощущается как " + deg(cur["apparent_temperature"]) + ", ветер " +
         (int)lroundf(cur["wind_speed_10m"].as<float>()) + " метров в секунду; ";
  }
  const char *const REL[] = {"сегодня", "завтра", "послезавтра"};
  for (int i = first; i < first + days; i++) {
    const char *iso = day["time"][i] | "";
    if (!*iso) break;
    if (i < 3) s += String(REL[i]) + " (" + dayName(iso) + ")";
    else s += dayName(iso);
    s += String(": ") + wmo(day["weather_code"][i]) + ", от " + deg(day["temperature_2m_min"][i]) +
         " до " + deg(day["temperature_2m_max"][i]);
    int rain = day["precipitation_probability_max"][i] | 0;
    if (rain) s += String(", вероятность осадков ") + rain + " процентов";
    if (days <= 3) {                        // in a 10-day forecast sunrise and sunset are noise
      const char *rise = day["sunrise"][i] | "";
      const char *set = day["sunset"][i] | "";
      if (strlen(rise) >= 16 && strlen(set) >= 16)
        s += String(", восход ") + (rise + 11) + ", закат " + (set + 11);
    }
    s += i + 1 < first + days ? "; " : ".";
  }
  return s;
}

// ---- web search: Tavily, made for LLMs (a short answer plus snippets) ---------------------

const size_t SNIPPET_BYTES = 300, RESULT_BYTES = 2500;   // all of it is read by the model on every turn

// Cuts at a character boundary, so the JSON sent back stays valid UTF-8
String clip(const char *s, size_t bytes) {
  size_t n = strlen(s);
  if (n <= bytes) return s;
  while (bytes && ((uint8_t)s[bytes] & 0xC0) == 0x80) bytes--;
  return String(s).substring(0, bytes) + "…";
}

String search(JsonDocument &args) {
  if (!*Settings::tavilyKey()) return "Поиск не настроен: в терминале нет ключа.";
  const char *q = args["query"] | "";
  if (!*q) return "Пустой запрос.";
  JsonDocument req;
  req["query"] = q;
  req["search_depth"] = "basic";
  req["max_results"] = 5;
  req["include_answer"] = "basic";
  if (args["topic"] == "news") {
    req["topic"] = "news";
    req["days"] = 3;
  }
  String body;
  serializeJson(req, body);

  searchHttp.setReuse(false);
  searchHttp.setTimeout(8000);
  searchHttp.setConnectTimeout(5000);
  if (!searchHttp.begin(searchTls, "https://api.tavily.com/search")) return "Поиск не удался.";
  searchHttp.addHeader("Content-Type", "application/json");
  searchHttp.addHeader("Authorization", String("Bearer ") + Settings::tavilyKey());
  int code = searchHttp.POST(body);
  JsonDocument filter, doc;
  filter["answer"] = true;
  filter["results"][0]["title"] = true;
  filter["results"][0]["content"] = true;
  bool ok = code == 200 &&
            !deserializeJson(doc, searchHttp.getString(), DeserializationOption::Filter(filter));
  searchHttp.end();
  searchTls.stop();                         // frees the TLS session's memory
  if (!ok) {
    char err[100] = "";
    searchTls.lastError(err, sizeof(err));
    Serial.printf("[tool] search HTTP %d %s (heap %u)\n", code, err, (unsigned)ESP.getFreeHeap());
    return "Поиск не удался.";
  }
  String s;
  const char *answer = doc["answer"] | "";
  if (*answer) s += String("Краткий ответ поиска: ") + clip(answer, 600) + "\n";
  s += "Найдено:";
  int i = 0;
  for (JsonObject r : doc["results"].as<JsonArray>()) {
    String one = String("\n") + ++i + ". " + clip(r["title"] | "", 120) + ": " +
                 clip(r["content"] | "", SNIPPET_BYTES);
    if (s.length() + one.length() > RESULT_BYTES) break;
    s += one;
  }
  if (!i && !*answer) return "Ничего не найдено.";
  return s;
}

// ---- LED -----------------------------------------------------------------------------

// "Brighter" / "dimmer" double or halve it (the eye is logarithmic), never below 5 %:
// only an explicit 0 switches the strip off, as the server's "яркость на минимум" is 5 %.
String brightness(JsonDocument &args) {
  int now = Led::brightness(), pct;
  if (args["percent"].is<int>()) pct = args["percent"];
  else if (args["change"] == "dimmer") pct = max(5, now / 2);
  else pct = max(10, now * 2);
  Led::setBrightness(constrain(pct, 0, 100));
  prefs.putUChar("led_bright", Led::brightness());
  return String("Яркость ленты ") + Led::brightness() + " процентов.";
}

String nextEffect() {
  Led::setMusicEffect(Led::musicEffect() + 1);
  prefs.putUChar("led_fx", Led::musicEffect());
  return String("Эффект ленты: ") + Led::musicEffectName() + ". Он виден под музыку.";
}

// ---- music (music.cpp, library.cpp): it starts once the answer about it has been said ---

String playMusic(JsonDocument &args) {
  static Library::Match m;                   // 4 KB of track numbers: not on the stack
  const char *query = args["query"] | "";
  const char *kind = args["kind"] | "";
  String near;
  bool found = *query ? Library::find(query, *kind ? kind : nullptr, m, &near) : Library::everything(m);
  if (!Library::size()) return "Домашняя библиотека недоступна: DLNA-сервер не ответил. Можно включить радио.";
  if (!found) {
    Serial.printf("[library] «%s»: nothing close; near: %s\n", query, near.c_str());
    return String("В библиотеке нет «") + query + "»." + (near.length() ? " Похожее: " + near + "." : "");
  }
  Serial.printf("[library] «%s» -> %s «%s» (%.2f), %d tracks%s\n", query, m.kind, m.name.c_str(), m.score,
                m.count, m.loop ? ", shuffled" : "");
  String first = Music::playTracks(m);
  if (!first.length()) return "Не включилось: песни не открываются.";
  static const char *const KINDS[][2] = {{"artist", "исполнитель"}, {"album", "альбом"}, {"title", "песня"},
                                         {"genre", "жанр"}, {"playlist", "плейлист"}};
  String what = "вся библиотека";
  for (auto &k : KINDS)
    if (!strcmp(m.kind, k[0])) what = String(k[1]) + " «" + m.name + "»";
  return "Включено: " + what + " (" + m.count + " песен" + (m.loop ? ", вперемешку" : "") + ").";
}

String playRadio(JsonDocument &args) {
  String why;
  String name = Music::playRadio(args["name"] | "", args["genre"] | "", &why);
  if (!name.length()) return "Не включилось: " + why + ".";
  return "Станция «" + name + "» включена.";
}

String nextTrack() {
  if (!Music::on()) return "Музыка не играет.";
  bool radio = Music::radio();
  String name = Music::next();
  if (!name.length()) return radio ? "Других станций по этому запросу нет, радио выключено."
                                   : "Песни кончились, музыка выключена.";
  return (radio ? "Включена станция «" : "Включена песня «") + name + "».";
}

String previousTrack() {
  if (!Music::on()) return "Музыка не играет.";
  bool radio = Music::radio();
  String name = Music::previous();
  if (!name.length()) return radio ? "Станция не открылась, радио выключено." : "Песня не открылась, музыка выключена.";
  return (radio ? "Включена станция «" : "Включена песня «") + name + "».";
}

String setTimer(JsonDocument &args) {
  long sec = args["seconds"] | 0L;
  if (sec <= 0 || sec > 24L * 3600) return "Не поставлен: нужна длительность от секунды до суток.";
  if (!Timer::add(sec)) return "Не поставлен: уже идут " + String(Timer::MAX) + " таймеров.";
  return "Таймер на " + Timer::spoken(sec) + " поставлен. Скажи коротко: «Поставил таймер на …», время словами.";
}

String cancelTimer() {
  int n = Timer::cancel();
  return n ? "Отменено таймеров: " + String(n) + "." : "Таймеров не было.";
}

String pauseMusic() {
  if (!Music::on()) return "Музыка не играет.";
  if (Music::held()) return "Музыка и так на паузе.";
  Music::hold();
  return "На паузе. Скажи только «Пауза.»";
}

String resumeMusic() {
  if (!Music::on()) return "Музыка не играет: продолжать нечего.";
  if (!Music::held()) return "Музыка и не стояла на паузе.";
  Music::release();
  return "Музыка продолжится после ответа. Ничего не говори или скажи одно слово «Продолжаю.»";
}

String nowPlaying() {
  if (!Music::on()) return "Сейчас ничего не играет.";
  return (Music::radio() ? "Играет станция «" : "Играет песня «") + Music::nowPlaying() + "».";
}

String stopMusic() {
  return Music::stop() ? "Музыка выключена." : "Музыка и так не играла.";
}

// Not said whose: the music's while it is on, else the voice's.
String setVolume(JsonDocument &args) {
  bool louder = args["change"] != "quieter";
  if (args["target"] == "music" || (args["target"] != "voice" && Music::on())) {
    int was = Music::volume();
    int pct = args["percent"].is<int>() ? Music::setVolume(args["percent"]) : Music::changeVolume(louder);
    String s = String("Громкость музыки ") + pct + " процентов";
    if (pct == was && !args["percent"].is<int>()) s += louder ? " — громче нельзя" : " — тише нельзя";
    else if (pct == 100) s += " — это максимум";
    if (!Music::on()) s += "; сейчас музыка не играет, громкость будет при включении";
    return s + ".";
  }
  int was = AudioOut::voice();
  int pct = args["percent"].is<int>() ? AudioOut::setVoice(args["percent"]) : AudioOut::changeVoice(louder);
  Serial.printf("[voice] volume %d%%\n", pct);
  String s = String("Громкость голоса ") + pct + " процентов";
  if (pct == was && !args["percent"].is<int>()) s += louder ? " — громче нельзя" : " — тише нельзя";
  else if (pct == 100) s += " — это максимум";
  return s + ".";
}

// ---- notes: newline-separated in NVS ---------------------------------------------------

int splitNotes(String all, String out[]) {
  int n = 0;
  while (all.length() && n < MAX_NOTES) {
    int nl = all.indexOf('\n');
    String one = nl < 0 ? all : all.substring(0, nl);
    all = nl < 0 ? "" : all.substring(nl + 1);
    if (one.length()) out[n++] = one;
  }
  return n;
}

void saveNotes(String list[], int n) {
  String all;
  for (int i = 0; i < n; i++) all += list[i] + "\n";
  prefs.putString("notes", all);
  changed = true;
}

String remember(JsonDocument &args) {
  String note = args["note"] | "";
  note.replace("\n", " ");
  note.trim();
  if (!note.length()) return "Нечего запоминать.";
  if (note.length() > MAX_NOTE) note = note.substring(0, MAX_NOTE);
  String list[MAX_NOTES];
  int n = splitNotes(prefs.getString("notes", ""), list);
  size_t bytes = note.length();
  for (int i = 0; i < n; i++) bytes += list[i].length() + 1;
  if (n == MAX_NOTES || bytes > MAX_NOTES_BYTES) return "Память заполнена: сначала что-нибудь забудь.";
  list[n++] = note;
  saveNotes(list, n);
  return "Запомнил.";
}

String forget(JsonDocument &args) {
  String list[MAX_NOTES];
  int n = splitNotes(prefs.getString("notes", ""), list);
  int k = (int)(args["number"] | 0) - 1;
  if (k < 0 || k >= n) return "Такой заметки нет.";
  for (int i = k; i < n - 1; i++) list[i] = list[i + 1];
  saveNotes(list, n - 1);
  return "Забыл.";
}

}  // namespace

void Tools::begin() {
  prefs.begin("jarvis");
  searchTls.setCACert(SEARCH_CA);
  searchTls.setHandshakeTimeout(10);        // seconds
}

const char *Tools::definitions() { return DEFINITIONS; }

String Tools::notes() {
  String list[MAX_NOTES];
  int n = splitNotes(prefs.getString("notes", ""), list);
  if (!n) return "Что ты помнишь о пользователе: пока ничего.";
  String s = "Что ты помнишь о пользователе (номер — для forget):";
  for (int i = 0; i < n; i++) s += String("\n") + (i + 1) + ". " + list[i];
  return s;
}

String Tools::clock(bool withTime) {
  static const char *const WEEKDAYS[] = {"воскресенье", "понедельник", "вторник", "среда", "четверг",
                                         "пятница", "суббота"};
  static const char *const MONTHS[] = {"января", "февраля", "марта", "апреля", "мая", "июня", "июля",
                                       "августа", "сентября", "октября", "ноября", "декабря"};
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  if (t.tm_year + 1900 < 2025) return "";
  char buf[96];
  int n = snprintf(buf, sizeof(buf), "%s, %d %s %d года", WEEKDAYS[t.tm_wday], t.tm_mday, MONTHS[t.tm_mon],
                   t.tm_year + 1900);
  if (withTime) snprintf(buf + n, sizeof(buf) - n, ", %02d:%02d", t.tm_hour, t.tm_min);
  return buf;
}

String Tools::call(const char *name, const char *argsJson) {
  JsonDocument args;
  deserializeJson(args, argsJson ? argsJson : "{}");   // bad JSON -> no arguments, defaults apply
  if (!strcmp(name, "get_time")) {
    String s = clock(true);
    return s.length() ? "Сейчас " + s + "." : "Точное время неизвестно: нет связи с сервером времени.";
  }
  if (!strcmp(name, "set_light")) {
    bool on = args["on"] | true;
    String err;
    if (Tuya::set(on, err)) return on ? "Свет включён." : "Свет выключен.";
    return "Не вышло: " + err + ".";
  }
  if (!strcmp(name, "light_state")) {
    String err;
    int st = Tuya::state(err);
    return st < 0 ? "Не удалось узнать: " + err + "." : st ? "Свет горит." : "Свет выключен.";
  }
  if (!strcmp(name, "battery_state")) return Battery::describe();
  if (!strcmp(name, "get_weather")) return weather(args);
  if (!strcmp(name, "web_search")) return search(args);
  if (!strcmp(name, "set_led_brightness")) return brightness(args);
  if (!strcmp(name, "next_led_effect")) return nextEffect();
  if (!strcmp(name, "play_music")) return playMusic(args);
  if (!strcmp(name, "play_radio")) return playRadio(args);
  if (!strcmp(name, "next_track")) return nextTrack();
  if (!strcmp(name, "previous_track")) return previousTrack();
  if (!strcmp(name, "pause_music")) return pauseMusic();
  if (!strcmp(name, "resume_music")) return resumeMusic();
  if (!strcmp(name, "set_timer")) return setTimer(args);
  if (!strcmp(name, "timer_state")) return Timer::describe();
  if (!strcmp(name, "cancel_timer")) return cancelTimer();
  if (!strcmp(name, "now_playing")) return nowPlaying();
  if (!strcmp(name, "stop_music")) return stopMusic();
  if (!strcmp(name, "set_volume")) return setVolume(args);
  if (!strcmp(name, "remember")) return remember(args);
  if (!strcmp(name, "forget")) return forget(args);
  return String("Нет такой функции: ") + name;
}

bool Tools::notesChanged() {
  bool c = changed;
  changed = false;
  return c;
}
