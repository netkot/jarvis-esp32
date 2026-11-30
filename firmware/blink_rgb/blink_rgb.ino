// Jarvis terminal — RGB blink smoke test for ESP32-S3-N16R8.
// Drives the on-board WS2812 ("RGB" on silk) via the core's RMT-backed
// neopixelWrite(). Default pin 48 is the usual spot on N16R8 clones;
// if the LED stays dark, try 38 (see LED_PIN below).

#ifndef LED_PIN
#define LED_PIN 48  // WS2812 on this N16R8 V1.3 clone; needs the "RGB" solder bridge closed
#endif

// Brightness cap so we don't blind anyone on the bench (0..255 per channel).
static const uint8_t L = 40;

struct Color { uint8_t r, g, b; const char *name; };

static const Color COLORS[] = {
  {L, 0, 0, "RED"},
  {0, L, 0, "GREEN"},
  {0, 0, L, "BLUE"},
  {L, L, L, "WHITE"},
  {0, 0, 0, "OFF"},
};

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.printf("\nJarvis RGB smoke test — WS2812 on GPIO%d\n", LED_PIN);
}

void loop() {
  for (const Color &c : COLORS) {
    Serial.printf("LED -> %s (%d,%d,%d)\n", c.name, c.r, c.g, c.b);
    neopixelWrite(LED_PIN, c.r, c.g, c.b);  // note: arg order is (pin, R, G, B)
    delay(600);
  }
}
