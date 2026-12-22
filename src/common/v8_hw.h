// Marauder V8 (JCMK, ESP32-C5) as the master: what's on the board besides the screen.
//   I2C 5 (SDA) / 4 (SCL): the battery fuel gauge. JCMK's firmware probes a MAX17048
//   (0x36) and an IP5306 (0x75); this does the same and also lists anything else found.
//   GPS (ATGM336H) on Serial1, RX 14 / TX 13 (main.cpp, SS_GPS).
//   Screen, touch and SD card on one SPI bus (cyd_ui.cpp, cyd_sd.cpp).
// Built only with -DSS_V8 (env:v8).
#pragma once

#include <Arduino.h>

namespace ss {
namespace v8 {

void begin();
// 0-100 %, 254 = on the charger (USB), 255 = no gauge / no cell. Reads at most every 10 s.
uint8_t batteryPercent();
// Cell voltage in mV (0 = unknown)
uint16_t batteryMv();
int16_t batteryRate();   // the gauge's charge rate, 0.208 %/h per bit (+ charging)
const char* gaugeName();   // "MAX17048", "IP5306" or "none"
// One line for the boot log and "v8" on the serial console
void report(Print& out);

}  // namespace v8
}  // namespace ss
