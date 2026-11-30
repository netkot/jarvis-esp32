// Finds where a button is wired: every free GPIO gets INPUT_PULLUP and any
// level change is printed. Also reports pins that sit LOW from the start
// (a button shorted to GND / wrong legs of a 4-pin tact switch).
// Pins 4-7,15-17 (I2S), 19/20 (USB), 26-37 (flash/PSRAM), 48 (RGB) are skipped.

static const int PINS[] = {0, 1, 2, 3, 8, 9, 10, 11, 12, 13, 14, 18, 21,
                           38, 39, 40, 41, 42, 43, 44, 45, 46, 47};
static const int N = sizeof(PINS) / sizeof(PINS[0]);
int last[N];

void setup() {
  Serial.begin(115200);
  delay(1500);
  for (int i = 0; i < N; i++) pinMode(PINS[i], INPUT_PULLUP);
  delay(10);
  Serial.println("\npin_watch: press the button");
  for (int i = 0; i < N; i++) {
    last[i] = digitalRead(PINS[i]);
    if (last[i] == LOW) Serial.printf("GPIO%d is LOW at start\n", PINS[i]);
  }
}

void loop() {
  static uint32_t t = 0;
  for (int i = 0; i < N; i++) {
    int v = digitalRead(PINS[i]);
    if (v != last[i]) {
      Serial.printf("GPIO%d -> %s\n", PINS[i], v == LOW ? "LOW (pressed)" : "HIGH (released)");
      last[i] = v;
    }
  }
  if (millis() - t > 2000) {
    t = millis();
    Serial.printf("alive, GPIO2=%d\n", digitalRead(2));
  }
  delay(5);
}
