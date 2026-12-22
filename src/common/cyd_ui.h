// CYD touch dashboard: the "Cheap Yellow Display" (ESP32-2432S028) and LCDWiki's
// 2.8" ESP32-32E board, as a Classic Bluetooth node with a 320x240 touch screen.
// Built only with -DSS_CYD (env:cyd).
//
// First boot walks through: tap three targets (touch calibration), pick the board,
// check the colors. After that it shows the master's dashboard: latest alert,
// category tiles (tap to switch a category on/off for the whole cluster), the
// closest surveillance devices, and how the node itself is doing.
//
// If the screen stays blank or garbled: hold BOOT for 3 s to try the other display
// chip (ILI9341 / ST7789); the board reboots with it.
#pragma once

#include <Arduino.h>
#include <Preferences.h>
#include <SPI.h>

#include "ss_proto.h"

namespace ss {
namespace cyd {

// A node asking to join (master with a screen: the V8). state: 0 = too far, 1 = ready
// (code shown, ACCEPT works), 2 = accepted, joining.
struct PairCand {
  uint8_t mac[6] = {0};
  uint16_t id = 0;
  uint8_t hw = 0;
  int8_t rssi = -127;
  uint8_t state = 0;
  uint32_t code = 0;
};
// A tap on the PAIR screen for the master to act on
enum PairActionKind : uint8_t { PA_NONE = 0, PA_OPEN, PA_CLOSE, PA_ACCEPT, PA_IGNORE };
struct PairAction { uint8_t kind = PA_NONE; uint8_t mac[6] = {0}; };

// What the node itself is doing, for the header, footer and "no master" screen.
struct NodeState {
  uint16_t my_id = 0;
  bool paired = false;
  uint16_t master_id = 0;
  int8_t link_rssi = -127;
  bool configured = false;
  uint32_t classic_found = 0;
  uint32_t inquiries = 0;
  uint32_t wifi_frames = 0;
  uint8_t wifi_channels = 0;
  bool classic_on = false;
  const char* label = "";
  bool identify = false;        // master asked "which one is this?"
  bool screen_off = false;      // screen set off (a held touch wakes it for a while)
  bool stealth = false;         // off, LED dark, no beeps, alerts don't wake it (a held touch still does)
  uint8_t screen_auto = 0;      // ScreenAuto: off after so long untouched
  uint8_t alert_wake = 1;       // AlertWake: which alerts wake it
  bool unpaired = false;        // no cluster key: show how to pair
  bool pair_offer = false;      // a master offered: show the code
  uint32_t pair_code = 0;
  uint16_t pair_master = 0;
  uint8_t gps = 0;              // GpsState of this CYD's own GPS (0 = none)
  uint8_t gps_sats = 0;
  uint8_t sd = 0;               // SdState: the SD card log
  uint32_t sd_saved = 0;
  // Master with a screen (V8): pairing window and the nodes asking to join
  bool pair_open = false;
  uint16_t pair_left_s = 0;
  const PairCand* cands = nullptr;
  uint8_t n_cands = 0;
};

void begin(Preferences* prefs);
// One line on the boot screen while things start: "SD card ..... logging".
// ok: 1 = fine (green), 0 = missing / needs attention (amber), 2 = just information.
void bootStep(const char* what, const char* result, uint8_t ok);
// Call often (every loop). Reads touch, redraws what changed, runs the BOOT-button escape.
void loop(const NodeState& s, uint32_t now_ms);
void onDash(const Dash& d, uint32_t now_ms);
// Data for the screen that's open (DEVICES, a device, EVENTS, CLUSTER): MSG_DASH_VIEW payload.
void onView(const uint8_t* p, size_t n, uint32_t now_ms);
// A tap that the master should act on (category toggle, deployment).
bool takeCommand(DashCommand& out);
bool pendingCommand();
// SETTINGS > Pair with a master (confirmed): the node should forget its master.
bool wantsUnpair();
// Master with a screen: OPEN / CLOSE / ACCEPT / IGNORE tapped on the PAIR screen
bool takePairAction(PairAction& out);
// Serial: "cyd setup" | "cyd driver auto|ili9341|st7789" | "cyd invert on|off|auto" |
// "cyd screen landscape|portrait"
bool handleCommand(const String& line);
// Battery on the ESP32-32E (255 = none, 254 = probably on USB). Other boards: 255.
uint8_t batteryPercent();
#ifdef SS_V8
// Marauder V8 (the master's own screen): the battery comes from the fuel gauge, and the
// SD card shares the display's SPI bus. wantsUnpair() means "open pairing" there.
void setBattery(uint8_t pct);
SPIClass& bus();
#endif
// Short description for the status JSON: "ili9341" / "st7789", board, setup state.
void describe(Print& out);

}  // namespace cyd
}  // namespace ss
