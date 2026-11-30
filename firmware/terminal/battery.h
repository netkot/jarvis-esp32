// Battery charge (hardware/battery.md): the cells' voltage at TP4056 OUT+ through a 1 MOhm / 1 MOhm
// divider on GPIO1 (ADC1, works with Wi-Fi on). There is no mains sense (the IN+ divider was
// dropped, 2026-11-14): on the mains the cells are being charged, so the voltage and the percent
// read high until the charge ends.
#pragma once
#include <Arduino.h>

namespace Battery {
// Before anything else in setup(): after a sleep for a flat battery it goes straight back to
// sleep unless the cells are being charged (no return then). Also frees the amp's SD pin hold.
void begin();
void loop(bool idle);        // idle = nothing playing, no turn. Samples every BAT_SAMPLE_MS; says "садится" and puts the terminal to sleep
bool present();              // the divider reads a battery (no batteries / no divider: false)
float volts();               // smoothed, after calibration; 0 when not present
int percent();               // 0..100 by the Li-ion curve, -1 when not present
bool low();                  // at or below BAT_LED_PCT (with 5 % hysteresis): the strip shows it
String describe();           // a sentence for the cloud model ("Заряд батареи ...")
// USB serial "bat": prints a reading; "bat 3.97" = calibrate to a multimeter's volts at OUT+
// (kept in NVS), "bat 0" = drop the calibration.
void command(const char *arg);
}
