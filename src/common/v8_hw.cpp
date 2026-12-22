#ifdef SS_V8
#include "v8_hw.h"

#include <Wire.h>

namespace ss {
namespace v8 {

static constexpr int kSda = 5, kScl = 4;
static constexpr uint8_t kMax17048 = 0x36, kIp5306 = 0x75;

enum Gauge : uint8_t { G_NONE, G_MAX17048, G_IP5306 };
static Gauge gauge_ = G_NONE;
static uint8_t found_[8];
static uint8_t nFound_ = 0;
static uint8_t pct_ = 255;
static uint16_t mv_ = 0;
static int16_t crate_ = 0;   // the gauge's charge rate, 0.208 %/h per bit: + charging, - draining
static bool onUsb_ = false;  // charging seen, and not draining since
static uint8_t drainReads_ = 0;
// Leaving USB takes a real drain: about -3 %/h, three reads running (the board on battery
// draws far more). After a top-up on USB the cell settles and the gauge reads a small dip,
// which at -1 %/h flipped USB / 91 % a few times an hour.
static constexpr int16_t kDrainRate = -14;   // x 0.208 %/h
static constexpr uint8_t kDrainReads = 3;
// ...and the voltage down from where it sat on USB: the cell sat at 4115-4120 mV on USB for
// days, yet the gauge once read -3 %/h for three reads. Unplugged, the load pulls it down
// at once (tens of mV) and it keeps falling.
static constexpr uint16_t kDrainSagMv = 25;
static uint16_t usbPeakMv_ = 0;
static uint32_t lastRead_ = 0;

static bool present(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

static bool read16(uint8_t addr, uint8_t reg, uint16_t& v) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(addr, (uint8_t)2) != 2) return false;
  v = (uint16_t)(Wire.read() << 8);
  v |= (uint16_t)Wire.read();
  return true;
}

static bool read8(uint8_t addr, uint8_t reg, uint8_t& v) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(addr, (uint8_t)1) != 1) return false;
  v = (uint8_t)Wire.read();
  return true;
}

void begin() {
  Wire.begin(kSda, kScl, 100000);
  nFound_ = 0;
  for (uint8_t a = 0x08; a < 0x78; ++a)
    if (present(a) && nFound_ < sizeof(found_)) found_[nFound_++] = a;
  if (present(kMax17048)) gauge_ = G_MAX17048;
  else if (present(kIp5306)) gauge_ = G_IP5306;
  lastRead_ = 0;
  batteryPercent();
}

uint8_t batteryPercent() {
  const uint32_t now = millis();
  if (lastRead_ && now - lastRead_ < 10000) return pct_;
  lastRead_ = now ? now : 1;
  if (gauge_ == G_MAX17048) {
    uint16_t vcell = 0, soc = 0, crate = 0;
    if (read16(kMax17048, 0x02, vcell) && read16(kMax17048, 0x04, soc)) {
      mv_ = (uint16_t)((uint32_t)vcell * 78125 / 1000000);   // 78.125 uV per bit
      crate_ = read16(kMax17048, 0x16, crate) ? (int16_t)crate : 0;
      // The voltage alone can't tell USB from battery: a freshly charged cell reads 4.1 V+
      // on its own (it said "USB" unplugged). USB: the charge seen rising (over about
      // +1 %/h), and it stays USB until the charge clearly falls (under about -1 %/h, two
      // reads running). A full cell on USB only gets top-ups, so the rate hovers near 0 and
      // a one-way test flipped between USB and 96 % every few minutes.
      if (crate_ >= 5 && mv_ >= 3300) { onUsb_ = true; drainReads_ = 0; }
      else if (crate_ <= kDrainRate) {
        if (++drainReads_ >= kDrainReads && mv_ + kDrainSagMv < usbPeakMv_) onUsb_ = false;
      } else drainReads_ = 0;
      if (!onUsb_) usbPeakMv_ = 0;
      else if (mv_ > usbPeakMv_) usbPeakMv_ = mv_;
      if (mv_ < 2500) pct_ = 255;
      else if (onUsb_) pct_ = 254;
      else {
        // The gauge's model takes 4.20 V as full, but the V8's charger stops near 4.12 V
        // (the gauge's 91 to 92 %). Scaled so 4.13 V (about 92 % raw) shows 99 %, capped at 100.
        const uint32_t scaled = ((uint32_t)soc * 99 + 92 * 128) / (92 * 256);
        pct_ = (uint8_t)(scaled > 100 ? 100 : scaled);
      }
    }
  } else if (gauge_ == G_IP5306) {
    uint8_t lv = 0;
    if (read8(kIp5306, 0x78, lv)) {   // four charge LEDs: bits 7..4 lit from the top down
      const uint8_t bits = (uint8_t)(lv & 0xF0);
      pct_ = bits == 0x00 ? 100 : bits == 0x80 ? 75 : bits == 0xC0 ? 50 : bits == 0xE0 ? 25 : 0;
    }
  } else {
    pct_ = 255;
  }
  return pct_;
}

int16_t batteryRate() { return crate_; }

uint16_t batteryMv() { return mv_; }

const char* gaugeName() { return gauge_ == G_MAX17048 ? "MAX17048" : gauge_ == G_IP5306 ? "IP5306" : "none"; }

void report(Print& out) {
  out.printf("[v8] I2C (SDA %d, SCL %d):", kSda, kScl);
  if (!nFound_) out.print(" nothing answered");
  for (uint8_t i = 0; i < nFound_; ++i) out.printf(" 0x%02X", found_[i]);
  out.printf("; battery gauge %s", gaugeName());
  if (pct_ <= 100) out.printf(", %u%% (%u mV)", pct_, mv_);
  else if (pct_ == 254) out.printf(", charging (%u mV)", mv_);
  if (gauge_ == G_MAX17048 && pct_ != 255) out.printf(", rate %+.1f %%/h", crate_ * 0.208f);
  else if (gauge_ != G_NONE) out.printf(", no cell (%u mV)", mv_);
  out.println();
}

}  // namespace v8
}  // namespace ss
#endif  // SS_V8
