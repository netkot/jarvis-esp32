// Firmware update over the air, from server/ota.py.
//
// The server sends an OTA frame {"version", "port", "path", "size", "iv", "hmac"} when the
// terminal is idle and its firmware is older. The image is fetched from
// http://SERVER_HOST:port/path into the other app slot. It travels encrypted (AES-256-CTR):
// the firmware contains OTA_KEY, so a plain image would give the key away. HMAC-SHA256 over
// version + "\n" + iv + ciphertext is computed on the fly and must match, otherwise the slot
// is discarded. Keys: SHA256(OTA_KEY + "|enc") and SHA256(OTA_KEY + "|mac"). Then reboot.
//
// A new image boots "pending verify" (bootloader rollback is on in the core): it is marked
// valid once it has reached the server (Ota::confirm). No server within OTA_CONFIRM_MS, or
// a crash before that -> the bootloader goes back to the previous firmware.
#pragma once
#include <Arduino.h>

namespace Ota {
// Remember an update offer (JSON payload of the OTA frame). false = malformed / same version.
bool offer(const uint8_t *json, size_t len);
// An offer is waiting to be installed.
bool pending();
// Download, verify and reboot. Returns only on failure (logged, pending offer dropped).
void install();
// Call after a successful connection to the server: the running image is good.
void confirm();
// Running a fresh image not confirmed yet and OTA_CONFIRM_MS has passed: roll back.
void checkRollback();
}  // namespace Ota
