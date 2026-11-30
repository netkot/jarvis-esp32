// Jarvis terminal — WS2812 pin finder for ESP32-S3-N16R8.
// We don't know which GPIO the on-board addressable RGB sits on, so sweep the
// usual candidates. Each candidate gets a UNIQUE color. A WS2812 latches the
// last value it received, so the moment the sweep hits the real data pin the
// LED lights up and STAYS lit in that pin's color. User reports the color ->
// we map it back to the GPIO via the legend below.

static const uint8_t L = 50;  // per-channel brightness cap

struct Cand { uint8_t pin; uint8_t r, g, b; const char *color; };

static const Cand CANDS[] = {
  {48,  L,   0,   0,   "RED"},
  {38,  0,   L,   0,   "GREEN"},
  {47,  0,   0,   L,   "BLUE"},
  {21,  L,   L,   0,   "YELLOW"},
  {45,  0,   L,   L,   "CYAN"},
  {18,  L,   0,   L,   "MAGENTA"},
  {39,  L,   L,   L,   "WHITE"},
  { 8,  L,   18,  0,   "ORANGE"},
};
static const int N = sizeof(CANDS) / sizeof(CANDS[0]);

void setup() {
  Serial.begin(115200);
  delay(400);
  Serial.println("\nJarvis WS2812 pin finder — legend (color -> GPIO):");
  for (int i = 0; i < N; i++)
    Serial.printf("  %-8s -> GPIO%d\n", CANDS[i].color, CANDS[i].pin);
  Serial.println("Watch the RGB LED: it will light & stay in ONE color. Report that color.");
}

void loop() {
  for (int i = 0; i < N; i++) {
    Serial.printf("trying GPIO%d (%s)\n", CANDS[i].pin, CANDS[i].color);
    neopixelWrite(CANDS[i].pin, CANDS[i].r, CANDS[i].g, CANDS[i].b);
    delay(1500);
  }
}
