#include "wake.h"
#include <esp_wn_iface.h>
#include <esp_wn_models.h>
#include <esp_vadn_models.h>
#include <model_path.h>
#include "config.h"

namespace {
const esp_wn_iface_t *wn = nullptr;
model_iface_data_t *wnData = nullptr;
char *wnName = nullptr;
int16_t *chunk = nullptr;     // WakeNet wants fixed-size chunks
int chunkLen = 0, chunkFill = 0;
srmodel_list_t *models = nullptr;

const esp_vadn_iface_t *vn = nullptr;
model_iface_data_t *vnData = nullptr;
int16_t *vChunk = nullptr;
int vChunkLen = 0, vChunkFill = 0;
bool vSpeech = false;
}

namespace Wake {

bool begin() {
  models = esp_srmodel_init("model");
  if (!models) return false;
  wnName = esp_srmodel_filter(models, ESP_WN_PREFIX, nullptr);
  if (!wnName) return false;
  wn = esp_wn_handle_from_name(wnName);
  if (!wn) return false;
  wnData = wn->create(wnName, DET_MODE_95);
  if (!wnData) return false;
  // The Jarvis model is trained on synthetic speech (wn9_jarvis_tts) and its stock
  // threshold (~0.63) missed a live voice entirely; lower = more sensitive.
  float stock = wn->get_det_threshold(wnData, 1);
  wn->set_det_threshold(wnData, WAKE_THRESHOLD, 1);
  chunkLen = wn->get_samp_chunksize(wnData);
  chunk = (int16_t *)malloc(chunkLen * sizeof(int16_t));
  Serial.printf("[wake] %s, word '%s', %d Hz, chunk %d, threshold %.3f (stock %.3f)\n", wnName,
                word(), wn->get_samp_rate(wnData), chunkLen, wn->get_det_threshold(wnData, 1), stock);
  return chunk != nullptr;
}

const char *word() { return wnData ? wn->get_word_name(wnData, 1) : "?"; }

void setThreshold(float t) {
  if (wnData) wn->set_det_threshold(wnData, t, 1);
}

float threshold() { return wnData ? wn->get_det_threshold(wnData, 1) : 0; }

bool feed(const int16_t *samples, size_t n) {
  if (!wnData) return false;
  bool hit = false;
  while (n) {
    size_t m = min((size_t)(chunkLen - chunkFill), n);
    memcpy(chunk + chunkFill, samples, m * sizeof(int16_t));
    chunkFill += m;
    samples += m;
    n -= m;
    if (chunkFill == chunkLen) {
      chunkFill = 0;
      if (wn->detect(wnData, chunk) == WAKENET_DETECTED) hit = true;
    }
  }
  return hit;
}

void reset() {
  // Only our own buffer: wn->clean() crashes on wakenet9l models in esp-sr 2.4.6
  // (LoadProhibited in dl_convq_queue_bzero). The detector forgets old audio by itself
  // within its ~1-2 s window.
  chunkFill = 0;
}

}  // namespace Wake

namespace Vad {

bool begin() {
  if (!models) return false;
  char *name = esp_srmodel_filter(models, ESP_VADN_PREFIX, nullptr);
  if (!name) return false;
  vn = esp_vadn_handle_from_name(name);
  if (!vn) return false;
  // Mode 0 = least strict about calling something speech; the min_* debounce is short
  // because terminal.ino times the pause itself (VAD_END_SILENCE_MS).
  vnData = vn->create(name, VAD_MODE_0, 1, 64, 64);
  if (!vnData) return false;
  vChunkLen = vn->get_samp_chunksize(vnData);
  vChunk = (int16_t *)malloc(vChunkLen * sizeof(int16_t));
  Serial.printf("[vad] %s, chunk %d, threshold %.3f\n", name, vChunkLen, vn->get_det_threshold(vnData));
  return vChunk != nullptr;
}

bool feed(const int16_t *samples, size_t n) {
  if (!vnData) return false;
  while (n) {
    size_t m = min((size_t)(vChunkLen - vChunkFill), n);
    memcpy(vChunk + vChunkFill, samples, m * sizeof(int16_t));
    vChunkFill += m;
    samples += m;
    n -= m;
    if (vChunkFill == vChunkLen) {
      vChunkFill = 0;
      vSpeech = vn->detect(vnData, vChunk) == VAD_SPEECH;
    }
  }
  return vSpeech;
}

void reset() {
  vChunkFill = 0;                            // no vn->clean(): see Wake::reset()
  vSpeech = false;
}

}  // namespace Vad
