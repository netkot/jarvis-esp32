#include "ota.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <mbedtls/aes.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>

#include "config.h"
#include "secrets.h"
#include "settings.h"
#include "led.h"

// Keep the bootloader's "pending verify" state: we decide ourselves (Ota::confirm).
// extern "C": the core's weak default lives in esp32-hal-misc.c; a C++ definition gets a
// mangled name, does not override it, and the core marks every new image valid at boot.
extern "C" bool verifyRollbackLater() { return true; }

namespace {
struct Offer {
  bool set = false;
  char version[32];
  char path[96];
  uint16_t port;
  size_t size;
  uint8_t iv[16];
  uint8_t hmac[32];
} offer_;

bool fromHex(const char *hex, uint8_t *out, size_t n) {
  if (strlen(hex) != n * 2) return false;
  for (size_t i = 0; i < n; i++) {
    unsigned v;
    if (sscanf(hex + 2 * i, "%2x", &v) != 1) return false;
    out[i] = v;
  }
  return true;
}

// SHA256(OTA_KEY + "|" + purpose): separate keys for the cipher and the signature (server/ota.py)
void subkey(const char *purpose, uint8_t out[32]) {
  mbedtls_sha256_context c;
  mbedtls_sha256_init(&c);
  mbedtls_sha256_starts(&c, 0);
  mbedtls_sha256_update(&c, (const uint8_t *)OTA_KEY, strlen(OTA_KEY));
  mbedtls_sha256_update(&c, (const uint8_t *)"|", 1);
  mbedtls_sha256_update(&c, (const uint8_t *)purpose, strlen(purpose));
  mbedtls_sha256_finish(&c, out);
  mbedtls_sha256_free(&c);
}

bool pendingVerify() {
  esp_ota_img_states_t st;
  return esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
         st == ESP_OTA_IMG_PENDING_VERIFY;
}
}  // namespace

namespace Ota {

bool offer(const uint8_t *json, size_t len) {
  JsonDocument doc;
  if (deserializeJson(doc, json, len)) return false;
  const char *ver = doc["version"] | "";
  const char *path = doc["path"] | "";
  if (!*ver || !*path || !strcmp(ver, FW_VERSION) || strlen(ver) >= sizeof(offer_.version) ||
      strlen(path) >= sizeof(offer_.path) || !fromHex(doc["hmac"] | "", offer_.hmac, 32) ||
      !fromHex(doc["iv"] | "", offer_.iv, 16))
    return false;
  strcpy(offer_.version, ver);
  strcpy(offer_.path, path);
  offer_.port = doc["port"] | 0;
  offer_.size = doc["size"] | 0;
  offer_.set = offer_.port && offer_.size;
  if (offer_.set) Serial.printf("[ota] offer %s (%u bytes)\n", ver, (unsigned)offer_.size);
  return offer_.set;
}

bool pending() { return offer_.set; }

void install() {
  offer_.set = false;
  char url[160];
  snprintf(url, sizeof(url), "http://%s:%u%s", Settings::serverHost(), offer_.port, offer_.path);
  Serial.printf("[ota] %s -> %s from %s\n", FW_VERSION, offer_.version, url);

  HTTPClient http;
  http.setTimeout(10000);
  if (!http.begin(url)) {
    Serial.println("[ota] bad url");
    return;
  }
  int code = http.GET();
  int len = http.getSize();
  if (code != HTTP_CODE_OK || len != (int)offer_.size) {
    Serial.printf("[ota] http %d, size %d (expected %u)\n", code, len, (unsigned)offer_.size);
    http.end();
    return;
  }
  if (!Update.begin(len, U_FLASH)) {
    Serial.printf("[ota] no room: %s\n", Update.errorString());
    http.end();
    return;
  }

  // The image comes encrypted (a plain one would hand OTA_KEY to anyone on the network):
  // HMAC over version + "\n" + iv + ciphertext, then AES-256-CTR decrypt into the slot.
  uint8_t k[32];
  mbedtls_md_context_t md;
  mbedtls_md_init(&md);
  mbedtls_md_setup(&md, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1);
  subkey("mac", k);
  mbedtls_md_hmac_starts(&md, k, 32);
  mbedtls_md_hmac_update(&md, (const uint8_t *)offer_.version, strlen(offer_.version));
  mbedtls_md_hmac_update(&md, (const uint8_t *)"\n", 1);
  mbedtls_md_hmac_update(&md, offer_.iv, 16);
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  subkey("enc", k);
  mbedtls_aes_setkey_enc(&aes, k, 256);
  memset(k, 0, sizeof(k));
  uint8_t ctr[16], stream[16];
  size_t ctrOff = 0;
  memcpy(ctr, offer_.iv, 16);

  NetworkClient *s = http.getStreamPtr();
  static uint8_t buf[4096];
  size_t got = 0;
  uint32_t lastData = millis(), lastLog = 0;
  bool ok = true;
  while (got < (size_t)len) {
    Led::absorb(got / (float)len);           // shows only when the frame changed
    size_t avail = s->available();
    if (!avail) {
      if (!http.connected() || millis() - lastData > 15000) {
        Serial.printf("[ota] stalled at %u/%d\n", (unsigned)got, len);
        ok = false;
        break;
      }
      delay(2);
      continue;
    }
    size_t n = s->readBytes(buf, min(avail, sizeof(buf)));
    mbedtls_md_hmac_update(&md, buf, n);
    mbedtls_aes_crypt_ctr(&aes, n, &ctrOff, ctr, stream, buf, buf);   // in place
    if (Update.write(buf, n) != n) {
      Serial.printf("[ota] write failed: %s\n", Update.errorString());
      ok = false;
      break;
    }
    got += n;
    lastData = millis();
    if (millis() - lastLog > 2000) {
      lastLog = millis();
      Serial.printf("[ota] %u%%\n", (unsigned)(got * 100 / len));
    }
  }
  http.end();
  uint8_t mac[32];
  mbedtls_md_hmac_finish(&md, mac);
  mbedtls_md_free(&md);
  mbedtls_aes_free(&aes);

  if (ok && memcmp(mac, offer_.hmac, 32) != 0) {
    Serial.println("[ota] HMAC mismatch: image rejected (wrong OTA_KEY or tampered)");
    ok = false;
  }
  if (!ok) {
    Update.abort();
    return;
  }
  if (!Update.end(true)) {                    // checks the image and switches the boot slot
    Serial.printf("[ota] finish failed: %s\n", Update.errorString());
    return;
  }
  Serial.printf("[ota] %s written, rebooting\n", offer_.version);
  delay(200);
  ESP.restart();
}

void confirm() {
  if (pendingVerify()) {
    esp_ota_mark_app_valid_cancel_rollback();
    Serial.printf("[ota] %s confirmed\n", FW_VERSION);
  }
}

void checkRollback() {
  static bool checked = false;
  if (checked || millis() < OTA_CONFIRM_MS) return;
  checked = true;
  if (pendingVerify()) {
    Serial.println("[ota] new firmware never reached the server: rolling back");
    delay(200);
    esp_ota_mark_app_invalid_rollback_and_reboot();
  }
}

}  // namespace Ota
