#include "library.h"
#include <HTTPClient.h>
#include <NetworkUdp.h>
#include <Preferences.h>
#include <esp_random.h>
#include "config.h"
#include "settings.h"

namespace {

const int MAX_TRACKS = 1500;
const int MAX_PLAYLISTS = 16;
const size_t ARENA_CAP = 640 * 1024;       // names, URLs and search keys (~1.3 KB per track)
const int PAGE = 100;                      // items per Search request (~130 KB of escaped XML)
const int MAX_KEY = 64;                    // code points compared
// As server/library.py: the threshold, and which kind wins a tie (a playlist «для бега» over
// a song of that name)
const float LOOSE = 0.75f, HINT_BONUS = 0.05f;
const char *const KIND_ORDER[] = {"playlist", "artist", "album", "genre", "title"};

struct Track {
  const char *title, *artist, *album, *genre, *url;
  const char *kTitle, *kArtist, *kAlbum, *kGenre, *kArtistTitle;
  uint16_t number;
};
struct Playlist {
  const char *name, *key;
  uint16_t *tracks;
  int count;
};

Track *tracks = nullptr;
int trackCount = 0;
Playlist playlists[MAX_PLAYLISTS];
int playlistCount = 0;
char *arena = nullptr;
size_t arenaLen = 0;
uint16_t *plArena = nullptr;               // playlist track numbers
int plArenaLen = 0;
bool loaded = false, playing = false;   // playing: the player has a queue from it
uint32_t loadedAt = 0;
String serverName = "—", control;
Preferences prefs;

const char *keep(const String &s) {
  if (arenaLen + s.length() + 1 > ARENA_CAP) return "";
  char *p = arena + arenaLen;
  memcpy(p, s.c_str(), s.length() + 1);
  arenaLen += s.length() + 1;
  return p;
}

// ---- search keys: server/library.py key() and textnorm.translit -------------------------

// UTF-8 -> code points (up to max), lower case, ё -> е
int decode(const char *s, uint32_t *out, int max) {
  int n = 0;
  const uint8_t *p = (const uint8_t *)s;
  while (*p && n < max) {
    uint32_t c = *p++;
    if (c >= 0xC0) {
      int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
      c &= 0x3F >> more;
      while (more-- && (*p & 0xC0) == 0x80) c = c << 6 | (*p++ & 0x3F);
    }
    if (c >= 'A' && c <= 'Z') c += 32;
    else if (c >= 0x410 && c <= 0x42F) c += 32;                    // А-Я
    else if (c >= 0x400 && c <= 0x40F) c += 80;                    // Ё, Є, І, Ї...
    else if (c == 0x490) c = 0x491;                                // Ґ
    else if (c >= 0xC0 && c <= 0xFF && c != 0xD7 && c != 0xF7) {   // Latin-1 accents: the bare letter
      static const char base[] = "aaaaaaaceeeeiiiidnooooo ouuuuyts";
      c = base[(c - 0xC0) & 31];
    }
    if (c == 0x451) c = 0x435;                                     // ё -> е
    out[n++] = c;
  }
  return n;
}

void put(String &o, uint32_t c) {
  if (c < 0x80) o += (char)c;
  else if (c < 0x800) {
    o += (char)(0xC0 | c >> 6);
    o += (char)(0x80 | (c & 0x3F));
  } else {
    o += (char)(0xE0 | c >> 12);
    o += (char)(0x80 | ((c >> 6) & 0x3F));
    o += (char)(0x80 | (c & 0x3F));
  }
}

bool isWord(uint32_t c) { return c < 0x80 ? isalnum(c) || c == '_' : c >= 0x100; }

// Latin "as it reads" in Cyrillic, crude: so «Kino» meets «Кино»
void translit(const uint32_t *w, int n, String &o) {
  static const char *const DIGRAPHS[][2] = {{"sch", "ш"}, {"sh", "ш"}, {"ch", "ч"}, {"zh", "ж"}, {"kh", "х"},
                                             {"ph", "ф"}, {"th", "т"}, {"ts", "ц"}, {"ck", "к"}, {"qu", "кв"},
                                             {"oo", "у"}, {"ee", "и"}, {"ya", "я"}, {"yu", "ю"}, {"yo", "е"}};
  static const char *const LETTERS[26] = {"а", "б", "", "д", "е", "ф", "г", "х", "и", "дж", "к", "л", "м",
                                          "н", "о", "п", "к", "р", "с", "т", "у", "в", "в", "кс", "", "з"};
  for (int i = 0; i < n;) {
    bool hit = false;
    for (auto &d : DIGRAPHS) {
      int len = strlen(d[0]), k = 0;
      while (k < len && i + k < n && w[i + k] == (uint8_t)d[0][k]) k++;
      if (k == len) {
        o += d[1];
        i += len;
        hit = true;
        break;
      }
    }
    if (hit) continue;
    uint32_t c = w[i], nx = i + 1 < n ? w[i + 1] : 0;
    if (c == 'c') o += (nx == 'e' || nx == 'i' || nx == 'y') ? "с" : "к";
    else if (c == 'y') o += strchr("aeiou", nx) && nx ? "й" : "и";
    else o += LETTERS[c - 'a'];
    i++;
  }
}

String key(const char *s) {
  uint32_t cp[160];
  int n = decode(s, cp, 160);
  String o;
  for (int i = 0; i < n;) {
    if (!isWord(cp[i])) {                    // "&", punctuation: a space
      o += ' ';
      i++;
      continue;
    }
    int j = i;
    while (j < n && isWord(cp[j])) j++;
    if (j - i == 3 && cp[i] == 't' && cp[i + 1] == 'h' && cp[i + 2] == 'e') o += ' ';
    else
      for (int k = i; k < j;) {
        if (cp[k] >= 'a' && cp[k] <= 'z') {
          int e = k;
          while (e < j && cp[e] >= 'a' && cp[e] <= 'z') e++;
          translit(cp + k, e - k, o);
          k = e;
        } else put(o, cp[k++]);
      }
    i = j;
  }
  String r;                                  // single spaces, none at the ends
  for (size_t i = 0; i < o.length(); i++)
    if (o[i] != ' ' || (r.length() && r[r.length() - 1] != ' ')) r += o[i];
  r.trim();
  return r;
}

// Similarity 0..1 as difflib's ratio (2 * matched / total), by the longest common subsequence
float ratio(const uint32_t *a, int na, const uint32_t *b, int nb) {
  static uint8_t prev[MAX_KEY + 1], cur[MAX_KEY + 1];
  memset(prev, 0, nb + 1);
  for (int i = 1; i <= na; i++) {
    cur[0] = 0;
    for (int j = 1; j <= nb; j++)
      cur[j] = a[i - 1] == b[j - 1] ? prev[j - 1] + 1 : max(prev[j], cur[j - 1]);
    memcpy(prev, cur, nb + 1);
  }
  return na + nb ? 2.0f * prev[nb] / (na + nb) : 0;
}

// Words with the case ending cut: «аквариума» = «аквариум», «металлику» = «металлика»
int stems(const uint32_t *s, int n, uint32_t *out) {
  int m = 0;
  for (int i = 0; i < n;) {
    while (i < n && s[i] == ' ') i++;
    int j = i;
    while (j < n && s[j] != ' ') j++;
    int len = j - i, cut = len > 5 ? 2 : len > 3 ? 1 : 0;
    if (len) {
      if (m) out[m++] = ' ';
      for (int k = i; k < j - cut; k++) out[m++] = s[k];
    }
    i = j;
  }
  return m;
}

float score(const uint32_t *q, int nq, const char *k) {
  if (!nq || !*k) return 0;
  uint32_t kc[MAX_KEY];
  int nk = decode(k, kc, MAX_KEY);
  if (nq == nk && !memcmp(q, kc, nq * 4)) return 1;
  float r = ratio(q, nq, kc, nk);
  uint32_t qs[MAX_KEY], ks[MAX_KEY];
  int nqs = stems(q, nq, qs), nks = stems(kc, nk, ks);
  if (nqs == nks && !memcmp(qs, ks, nqs * 4)) r = max(r, 0.95f);
  // «ляписа» -> «ляпис трубецкой»: the query is the first words
  else if (nq >= 5 && nks > nqs && !memcmp(qs, ks, nqs * 4) && ks[nqs] == ' ') r = max(r, 0.85f);
  return r;
}

// ---- DLNA: discovery, SOAP, DIDL-Lite ----------------------------------------------------

struct Buf : Stream {                      // a growing PSRAM buffer for the server's answers
  char *p = nullptr;                         // (a Stream for HTTPClient::writeToStream; write-only)
  size_t len = 0, cap = 0;
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t *d, size_t n) override {
    if (len + n + 1 > cap) {
      size_t nc = max(cap * 2, len + n + 1 + 64 * 1024);
      char *np = (char *)ps_realloc(p, nc);
      if (!np) return 0;
      p = np;
      cap = nc;
    }
    memcpy(p + len, d, n);
    len += n;
    p[len] = 0;
    return n;
  }
  ~Buf() { free(p); }
};

bool get(const String &url, Buf &b) {
  HTTPClient http;
  http.setConnectTimeout(3000);
  http.setTimeout(8000);
  if (!http.begin(url)) return false;
  int code = http.GET();
  bool ok = code == 200 && http.writeToStream(&b) > 0;
  http.end();
  return ok;
}

// The server answering SSDP M-SEARCH for a MediaServer: its description URL, or ""
String discover() {
  NetworkUDP udp;
  if (!udp.begin(0)) return "";
  const char msg[] = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\n"
                     "ST: urn:schemas-upnp-org:device:MediaServer:1\r\n\r\n";
  for (int i = 0; i < 2; i++) {
    udp.beginPacket(IPAddress(239, 255, 255, 250), 1900);
    udp.write((const uint8_t *)msg, sizeof(msg) - 1);
    udp.endPacket();
  }
  char buf[1024];
  uint32_t until = millis() + 2500;
  while (millis() < until) {
    int n = udp.parsePacket();
    if (n <= 0) {
      delay(20);
      continue;
    }
    n = udp.read(buf, sizeof(buf) - 1);
    buf[n > 0 ? n : 0] = 0;
    String s = buf, low = s;
    low.toLowerCase();
    int i = low.indexOf("\nlocation:");
    if (i < 0) continue;
    int e = s.indexOf('\r', i + 10);
    String loc = s.substring(i + 10, e < 0 ? s.length() : e);
    loc.trim();
    udp.stop();
    return loc;
  }
  udp.stop();
  return "";
}

String between(const char *s, const char *open, const char *close, const char **after = nullptr) {
  const char *a = strstr(s, open);
  if (!a) return "";
  a += strlen(open);
  const char *e = strstr(a, close);
  if (!e) return "";
  if (after) *after = e + strlen(close);
  return String(a).substring(0, e - a);
}

String unescape(const String &s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    if (s[i] != '&') {
      o += s[i];
      continue;
    }
    int semi = s.indexOf(';', i);
    if (semi < 0 || semi - i > 8) {
      o += '&';
      continue;
    }
    String e = s.substring(i + 1, semi);
    if (e == "lt") o += '<';
    else if (e == "gt") o += '>';
    else if (e == "amp") o += '&';
    else if (e == "quot") o += '"';
    else if (e == "apos") o += '\'';
    else if (e[0] == '#') put(o, e[1] == 'x' ? strtol(e.c_str() + 2, nullptr, 16) : e.substring(1).toInt());
    else o += s.substring(i, semi + 1);
    i = semi;
  }
  return o;
}

// The description: our name for it and the ContentDirectory control URL
bool describe(const String &location) {
  Buf b;
  if (!get(location, b)) return false;
  serverName = unescape(between(b.p, "<friendlyName>", "</friendlyName>"));
  const char *cd = strstr(b.p, "ContentDirectory");
  String ctl = cd ? between(cd, "<controlURL>", "</controlURL>") : "";
  if (!ctl.length()) return false;
  if (ctl.startsWith("http")) control = ctl;
  else {
    int host = location.indexOf('/', 8);     // http://host:port | /path
    control = (ctl[0] == '/' ? location.substring(0, host) : location.substring(0, location.lastIndexOf('/') + 1)) + ctl;
  }
  return true;
}

// One ContentDirectory call; the DIDL-Lite comes escaped inside <Result>: left that way and
// read with escaped tags (one unescape of the values gives the XML text, a second the text).
bool soap(const char *action, const String &args, Buf &out, int &total) {
  HTTPClient http;
  http.setConnectTimeout(3000);
  http.setTimeout(8000);
  if (!http.begin(control)) return false;
  http.addHeader("Content-Type", "text/xml; charset=\"utf-8\"");
  http.addHeader("SOAPACTION", String("\"urn:schemas-upnp-org:service:ContentDirectory:1#") + action + "\"");
  String body = String("<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                       "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:") + action +
                " xmlns:u=\"urn:schemas-upnp-org:service:ContentDirectory:1\">" + args + "</u:" + action +
                "></s:Body></s:Envelope>";
  int code = http.POST(body);
  bool ok = code == 200 && http.writeToStream(&out) > 0;
  http.end();
  if (!ok) {
    Serial.printf("[library] %s: HTTP %d\n", action, code);
    return false;
  }
  total = between(out.p, "<TotalMatches>", "</TotalMatches>").toInt();
  return true;
}

String field(const char *item, const char *tag) {
  String open = String("&lt;") + tag + "&gt;", close = String("&lt;/") + tag + "&gt;";
  return unescape(unescape(between(item, open.c_str(), close.c_str())));
}

String resUrl(const char *item) {
  const char *r = strstr(item, "&lt;res ");
  if (!r) return "";
  return unescape(unescape(between(r, "&gt;", "&lt;/res&gt;")));
}

// Calls fn(item text) for every <item> (or <container>) of every page of the request
template <typename F>
bool each(const char *action, const String &args, const char *element, F fn) {
  String open = String("&lt;") + element + " ", close = String("&lt;/") + element + "&gt;";
  for (int start = 0;;) {
    Buf b;
    int total = 0;
    String a = args + "<Filter>*</Filter><StartingIndex>" + start + "</StartingIndex><RequestedCount>" + PAGE +
               "</RequestedCount><SortCriteria></SortCriteria>";
    if (!soap(action, a, b, total)) return false;
    int got = 0;
    for (char *p = strstr(b.p, open.c_str()); p; got++) {
      char *e = strstr(p, close.c_str());
      if (!e) break;
      *e = 0;                                // the item alone, for strstr in it
      fn((const char *)p);
      p = strstr(e + 1, open.c_str());
    }
    start += got;
    if (!got || start >= total) return true;
  }
}

bool readCatalogue() {
  trackCount = playlistCount = 0;
  arenaLen = plArenaLen = 0;
  bool ok = each("Search", "<ContainerID>0</ContainerID><SearchCriteria>upnp:class derivedfrom "
                 "&quot;object.item.audioItem&quot;</SearchCriteria>", "item", [](const char *it) {
    String url = resUrl(it);
    if (!url.length() || trackCount == MAX_TRACKS) return;
    Track &t = tracks[trackCount++];
    String title = field(it, "dc:title"), artist = field(it, "upnp:artist");
    if (!artist.length()) artist = field(it, "dc:creator");
    String album = field(it, "upnp:album"), genre = field(it, "upnp:genre");
    title.trim(); artist.trim(); album.trim(); genre.trim();
    t.title = keep(title); t.artist = keep(artist); t.album = keep(album); t.genre = keep(genre);
    t.url = keep(url);
    t.kTitle = keep(key(t.title)); t.kArtist = keep(key(t.artist)); t.kAlbum = keep(key(t.album));
    t.kGenre = keep(key(t.genre)); t.kArtistTitle = keep(key((artist + " " + title).c_str()));
    t.number = field(it, "upnp:originalTrackNumber").toInt();
  });
  if (!ok) return false;
  // Playlists (.m3u in the media folder): their items, matched to the tracks by URL
  struct Pl { String id, name; };
  static Pl found[MAX_PLAYLISTS];
  int nf = 0;
  each("Search", "<ContainerID>0</ContainerID><SearchCriteria>upnp:class derivedfrom "
       "&quot;object.container.playlistContainer&quot;</SearchCriteria>", "container", [&](const char *c) {
    if (nf == MAX_PLAYLISTS) return;
    found[nf].id = between(c, " id=\"", "\"");   // MiniDLNA leaves the attribute quotes unescaped
    found[nf++].name = field(c, "dc:title");
  });
  for (int i = 0; i < nf; i++) {
    Playlist &pl = playlists[playlistCount];
    pl.tracks = plArena + plArenaLen;
    pl.count = 0;
    each("Browse", "<ObjectID>" + found[i].id + "</ObjectID><BrowseFlag>BrowseDirectChildren</BrowseFlag>", "item",
         [&](const char *it) {
      String url = resUrl(it);
      for (int k = 0; k < trackCount && plArenaLen < MAX_TRACKS * 2; k++)
        if (url == tracks[k].url) {
          pl.tracks[pl.count++] = k;
          plArenaLen++;
          break;
        }
    });
    if (pl.count) {
      pl.name = keep(found[i].name);
      pl.key = keep(key(pl.name));
      playlistCount++;
    }
  }
  return trackCount > 0;
}

// ---- search ------------------------------------------------------------------------------

struct Best {
  float rank = -1, s = 0;
  int kindIdx = 99;
  int what = -1;                             // a track (artist / album / title), playlist or genre owner
  bool artistAlbum = false;
  String genreWord;
};

int kindIndex(const char *kind) {
  for (int i = 0; i < 5; i++)
    if (!strcmp(kind, KIND_ORDER[i])) return i;
  return 4;
}

void shuffle(uint16_t *a, int n) {
  for (int i = n - 1; i > 0; i--) {
    int j = esp_random() % (i + 1);
    uint16_t t = a[i];
    a[i] = a[j];
    a[j] = t;
  }
}

bool hasWord(const char *s, const String &w) {   // the genre key "русский рок" has the word "рок"
  const char *p = s;
  size_t n = w.length();
  while ((p = strstr(p, w.c_str()))) {
    if ((p == s || p[-1] == ' ') && (p[n] == 0 || p[n] == ' ')) return true;
    p++;
  }
  return false;
}

}  // namespace

bool Library::begin() {
  tracks = (Track *)ps_malloc(MAX_TRACKS * sizeof(Track));
  arena = (char *)ps_malloc(ARENA_CAP);
  plArena = (uint16_t *)ps_malloc(MAX_TRACKS * 2 * sizeof(uint16_t));
  prefs.begin("jarvis");
  return tracks && arena && plArena;
}

bool Library::load() {
  if (loaded && (playing || millis() - loadedAt < LIBRARY_REFRESH_MS)) return true;
  uint32_t t0 = millis();
  String loc = *Settings::dlna() ? String(Settings::dlna()) : prefs.getString("dlna_loc", "");
  bool ok = loc.length() && describe(loc);
  if (!ok && !*Settings::dlna()) {        // not there any more (or never found): look again
    loc = discover();
    ok = loc.length() && describe(loc);
    if (ok) prefs.putString("dlna_loc", loc);
  }
  if (!ok) {
    Serial.println("[library] no DLNA server");
    return loaded;                           // the last catalogue, if any, is better than none
  }
  ok = readCatalogue();
  loaded = ok;
  loadedAt = millis();
  Serial.printf("[library] %d tracks, %d playlists from %s (%s) in %u ms\n", trackCount, playlistCount,
                serverName.c_str(), loc.c_str(), (unsigned)(millis() - t0));
  return ok;
}

const char *Library::source() { return serverName.c_str(); }
int Library::size() { return loaded ? trackCount : 0; }
const char *Library::url(int t) { return tracks[t].url; }
bool Library::inUse() { return playing; }
void Library::setInUse(bool on) { playing = on; }

String Library::label(int t) {
  return *tracks[t].artist ? String(tracks[t].artist) + " — " + tracks[t].title : String(tracks[t].title);
}

bool Library::find(const char *query, const char *hint, Match &m, String *near) {
  if (!load()) return false;
  uint32_t q[MAX_KEY];
  String qk = key(query);
  int nq = decode(qk.c_str(), q, MAX_KEY);
  if (!nq) return false;
  Best best;
  // runner-ups for "not found, but there is...": the three closest names
  const int NEAR = 3;
  String nearName[NEAR];
  float nearScore[NEAR] = {0, 0, 0};
  auto offer = [&](const char *kind, const char *name, const char *k, int what, bool artistAlbum,
                   const String &genreWord) {
    float s = score(q, nq, k);
    int ki = kindIndex(kind);
    float rank = s + (hint && !strcmp(kind, hint) ? HINT_BONUS : 0);
    if (rank > best.rank || (rank == best.rank && ki < best.kindIdx)) {
      best.rank = rank;
      best.s = s;
      best.kindIdx = ki;
      best.what = what;
      best.artistAlbum = artistAlbum;
      best.genreWord = genreWord;
    }
    for (int i = 0; i < NEAR; i++) {
      if (nearName[i] == name) break;
      if (s > nearScore[i]) {
        for (int j = NEAR - 1; j > i; j--) {
          nearName[j] = nearName[j - 1];
          nearScore[j] = nearScore[j - 1];
        }
        nearName[i] = name;
        nearScore[i] = s;
        break;
      }
    }
  };
  for (int i = 0; i < playlistCount; i++) offer("playlist", playlists[i].name, playlists[i].key, i, false, "");
  for (int i = 0; i < trackCount; i++) {
    const Track &t = tracks[i];
    bool newArtist = *t.artist, newAlbum = *t.album;
    for (int j = 0; j < i && (newArtist || newAlbum); j++) {
      if (newArtist && !strcmp(tracks[j].artist, t.artist)) newArtist = false;
      if (newAlbum && !strcmp(tracks[j].album, t.album)) newAlbum = false;
    }
    if (newArtist) offer("artist", t.artist, t.kArtist, i, false, "");
    if (newAlbum) {
      offer("album", t.album, t.kAlbum, i, false, "");
      if (*t.artist) offer("album", t.album, key((String(t.artist) + " " + t.album).c_str()).c_str(), i, true, "");
    }
    if (*t.kGenre) {                         // «русский рок» whole, and «рок»: every genre with the word
      offer("genre", t.genre, t.kGenre, i, false, t.kGenre);
      String g = t.kGenre;
      for (int a = 0, b; a < (int)g.length(); a = b + 1) {
        b = g.indexOf(' ', a);
        if (b < 0) b = g.length();
        String w = g.substring(a, b);
        if (b < (int)g.length() || a) {      // a word of several
          if (w.length() >= 6) offer("genre", w.c_str(), w.c_str(), i, false, w);   // >= 3 letters (Cyrillic: 2 bytes)
        }
      }
    }
    if (!hint || !strcmp(hint, "title")) {
      offer("title", t.title, t.kTitle, i, false, "");
      if (*t.artist) offer("title", t.title, t.kArtistTitle, i, false, "");
    }
  }
  if (best.what < 0 || best.s < LOOSE) {
    if (near) {
      *near = "";
      for (int i = 0; i < NEAR; i++)
        if (nearScore[i] > 0.55f) *near += (near->length() ? ", " : "") + nearName[i];
    }
    return false;
  }
  m.kind = KIND_ORDER[best.kindIdx];
  m.score = best.s;
  m.count = 0;
  const Track &w = tracks[best.what];
  switch (best.kindIdx) {
    case 0: {                                // playlist: as it is, once
      const Playlist &pl = playlists[best.what];
      m.name = pl.name;
      for (int i = 0; i < pl.count; i++) m.tracks[m.count++] = pl.tracks[i];
      m.loop = false;
      break;
    }
    case 1:                                  // artist: shuffled, round and round
      m.name = w.artist;
      for (int i = 0; i < trackCount; i++)
        if (!strcmp(tracks[i].artist, w.artist)) m.tracks[m.count++] = i;
      m.loop = true;
      break;
    case 2: {                                // album: in order; a compilation without numbers shuffled
      m.name = w.album;
      bool numbered = false;
      for (int i = 0; i < trackCount; i++)
        if (!strcmp(tracks[i].album, w.album)) {
          m.tracks[m.count++] = i;
          numbered |= tracks[i].number;
        }
      auto before = [](const Track &a, const Track &b) {
        int na = a.number ? a.number : 999, nb = b.number ? b.number : 999;
        return na != nb ? na < nb : strcmp(a.title, b.title) < 0;
      };
      for (int i = 1; i < m.count; i++)       // insertion sort: an album is short
        for (int j = i; j > 0 && before(tracks[m.tracks[j]], tracks[m.tracks[j - 1]]); j--) {
          uint16_t x = m.tracks[j];
          m.tracks[j] = m.tracks[j - 1];
          m.tracks[j - 1] = x;
        }
      m.loop = !numbered;
      break;
    }
    case 3:                                  // genre: named as it was asked for
      m.name = query;
      for (int i = 0; i < trackCount; i++)
        if (hasWord(tracks[i].kGenre, best.genreWord)) m.tracks[m.count++] = i;
      m.loop = true;
      break;
    default: {                               // a song, then the rest of its artist shuffled
      m.name = label(best.what);
      m.tracks[m.count++] = best.what;
      int first = m.count;
      if (*w.artist)
        for (int i = 0; i < trackCount; i++)
          if (i != best.what && !strcmp(tracks[i].artist, w.artist)) m.tracks[m.count++] = i;
      shuffle(m.tracks + first, m.count - first);
      m.loop = false;
    }
  }
  return m.count > 0;
}

bool Library::everything(Match &m) {
  if (!load() || !trackCount) return false;
  m.kind = "all";
  m.name = "";
  m.count = 0;
  for (int i = 0; i < trackCount && i < MAX_MATCH; i++) m.tracks[m.count++] = i;
  m.loop = true;
  m.score = 1;
  return true;
}
