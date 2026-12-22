// SkySentinel firmware: one image for every board. The board's job is a setting
// saved in flash, chosen on first run (web UI today, the V8 screen later) and
// changeable any time without reflashing:
//
//   standalone  one board does everything: hops channels, keeps the device table,
//               streams JSON over USB. What a lone C5 dev board should run.
//   master      the Core: pairs nodes over ESP-NOW, hands out work, merges every
//               node's sightings into one table. Stays on the home channel; its own
//               radio also listens (BLE + Wi-Fi on the home channel) as "slot 0".
//   node        a sensor: listens, batches sightings, reports to the master.
//
// Until a role is chosen the board runs as standalone and reports "setup":false so
// the web UI can show the setup screen.
//
// Serial commands (115200, one per line):
//   role standalone|master|node     save the role and reboot into it
//   setup <role> [key]              first-run setup: role + cluster key, one reboot
//   setup done | setup reset        mark first-run setup finished / show it again
//   key <text> | key -              cluster key, must match on every board (reboots)
//   cats all | cats surv | cats <hex>   enabled categories (standalone, master)
//   mode split | mode mirror        how a master spreads work (master)
//   local on | local off            master's own radio listens too (master)
//   core <mac> | core -             pin a node to one master (node)
//   aps <id>                        networks grouped under access point <id> (web UI)
//   info <id>                       router make / model, networks a phone looked for (web UI)
//   probes on|off                   collect the networks phones look for (memory only; off forgets)
//   scan active|passive             BLE: also ask devices for their scan response (names)
//   deploy stationary|mobile|portable   following alerts when moving, lingering when not
//   screens on|off                  master: node screens (Heltec) on or off
//   screen on|off                   this board's own screen (Heltec as standalone / master)
//   wake alerts all|critical|none   master: which alerts wake sleeping screens (whole cluster)
//   myscreen on|off|stealth         the V8's own screen;  myautooff never|30s|1m|5m|15m
//   node <ID> screen on|off|stealth|auto, node <ID> autooff never|30s|1m|5m|15m
//   inspect <mac>|off               stream one device's raw adverts (web UI detail view)
//   query <mac> r|p                 connect to ONE device, read its name/maker/model/battery
//   wifi on|off <password|-> <name> Wi-Fi access point serving the web UI (reboots)
//   devices | status | reboot | factory
//   json on|off | ui on|off         JSON stream / web UI device list
#include <Arduino.h>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_mac.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <esp_heap_caps.h>
#include <sdkconfig.h>
#include <esp32-hal-psram.h>   // after this, CONFIG_SPIRAM is only set with BOARD_HAS_PSRAM
#if CONFIG_IDF_TARGET_ESP32C5 && (CONFIG_SPIRAM || CONFIG_SPIRAM_SUPPORT)
#include <esp_psram.h>
#include <esp_private/esp_psram_mspi.h>
// From esp_private/esp_psram_extram.h (not included: Arduino.h declares the test differently)
extern "C" esp_err_t esp_psram_extram_add_to_heap_allocator(void);
extern "C" bool ssPsramTest(void) __asm__("esp_psram_extram_test");
#define SS_PSRAM_RESCUE 1
#endif
// Note: the Arduino core hides CONFIG_SPIRAM unless BOARD_HAS_PSRAM is defined (and then
// never starts PSRAM at all), so every C5 build defines it (platformio.ini).
// SS_NO_PSRAM: a C5 with no PSRAM fitted (Stamp-C5). There, asking the core to start
// PSRAM makes it probe a missing chip a second time, which can leave the flash cache in a
// state that crashes the USB serial interrupt during boot.
#if CONFIG_IDF_TARGET_ESP32C5 && !defined(SS_PSRAM_RESCUE) && !defined(SS_NO_PSRAM)
#error "C5 build without PSRAM support: add -DBOARD_HAS_PSRAM"
#endif

#include "core_common.h"
#include "logger.h"
#include "espnow_link.h"
#include "ss_batch.h"
#include "ss_channels.h"
#include "ss_classify.h"
#include "ss_gps.h"
#include "zb_node.h"
#include "ss_154.h"
#include "ss_devices.h"
#include "ss_lora.h"
#include "ss_nodes.h"
#include "ss_proto.h"
#include "pairing.h"
#include "web_portal.h"
#ifdef SS_LORA
#include "lora_node.h"  // 915 MHz LoRa listener (Heltec Wireless Tracker)
#endif
#ifdef SS_HAS_DISPLAY
#include "node_display.h"  // the Heltec's little status screen, the T-Embed's screen and jog wheel
#endif
#include "ss_version.h"
#include "ss_linkchan.h"
#include "ss_subghz.h"
#ifdef SS_SUBGHZ
#include "subghz_node.h"  // T-Embed CC1101: sub-GHz band watch
#endif
#ifdef SS_V8
#include "cyd_sd.h"   // the V8's SD card (shares the screen's SPI bus)
#include "cyd_ui.h"   // the CYD's touch dashboard, on the V8's own screen
#include "v8_hw.h"    // battery gauge, I2C
#endif

using namespace ss;

#ifndef SS_FW_VERSION
#define SS_FW_VERSION 0x0001
#endif
#ifndef SS_HW_TYPE
#define SS_HW_TYPE HW_C5_DEVKIT
#endif

// Board role (not to be confused with a node's scan role, ROLE_BLE/WIFI/BOTH).
enum RunRole : uint8_t { RUN_STANDALONE = 0, RUN_MASTER = 1, RUN_NODE = 2 };
static const char* runRoleName(uint8_t r) {
  return r == RUN_MASTER ? "master" : r == RUN_NODE ? "node" : "standalone";
}

static constexpr uint32_t kHelloEveryMs = 1000;
static constexpr uint32_t kHeartbeatEveryMs = 5000;
static constexpr uint32_t kCoreLostMs = 20000;    // node: no CONFIG / WELCOME refresh, re-pair
static constexpr uint32_t kNodeTimeoutMs = 15000; // master: node silent this long = offline
static constexpr uint32_t kListenWindowMs = 60;   // node: listen this long for the master's reply
static constexpr uint32_t kBeatListenMs = 1000; // the master answers each heartbeat; the listen ends once it has
// Node: no CONFIG for this long, check in every second with a longer listen, instead of the
// usual 5 s, before kCoreLostMs gives up. A T-Embed scanning Bluetooth full time lost the
// master in bursts (about 45 min every 4 h) while a re-pair always worked at once.
static constexpr uint32_t kQuietCheckMs = 8000, kQuietBeatMs = 1000, kQuietListenMs = 1500;
static constexpr uint32_t kHelloListenMs = 150;   // ...and after a hello, for the WELCOME    // ...longer after a heartbeat (the master may be busy
                                                  //    streaming to a browser before it answers)
static constexpr uint32_t kUnconfiguredBeatMs = 1000;  // node: check in this often until it has a CONFIG
static constexpr uint32_t kStatusEveryMs = 1000;
static constexpr uint8_t kMasterLocalDuty = 30;   // master's own BLE scan share (leaves air time for ESP-NOW)
static constexpr uint8_t kLocalSlot = 0;
static constexpr uint8_t kApMaxBleDuty = 50;      // standalone + AP: keep half the air time for Wi-Fi          // master's own radio in the device table
static constexpr size_t kQueueDepth = 128;

// ---------------------------------------------------------------------------
// State

struct RxItem {        // classified hit, produced in radio callbacks
  Sighting s;
  uint8_t name_len;
  char name[kMaxName + 1];
  uint8_t what;        // NameWhat: NAME_PROBE = a network a phone asked for
  bool has_ap;
  ApMeta ap;           // access point details (beacons, probe responses)
  bool note_only;      // extra details about a device already reported (Remote ID): no hit
};

#ifdef SS_WIFI_TRIM
// ESP32-C5 boards without PSRAM run short of memory as the master (16 KB free with
// everything going). Wi-Fi's receive buffers are the biggest thing we can trim: by
// default a burst can take 32 x 1.6 KB. Cap it, and keep fewer fixed buffers. A burst
// past the cap drops frames instead of starving the rest of the board.
extern "C" esp_err_t __real_esp_wifi_init(const wifi_init_config_t* config);
extern "C" esp_err_t __wrap_esp_wifi_init(const wifi_init_config_t* config) {
  wifi_init_config_t c = *config;
  if (c.static_rx_buf_num > 6) c.static_rx_buf_num = 6;
  if (c.dynamic_rx_buf_num > 16) c.dynamic_rx_buf_num = 16;
  if (c.dynamic_tx_buf_num > 16) c.dynamic_tx_buf_num = 16;
  c.ampdu_rx_enable = 0;   // only matters for phones on our access point: the page is small
  c.ampdu_tx_enable = 0;
  return __real_esp_wifi_init(&c);
}
#endif

static EspNowLink espLink;  // (not "link": POSIX link() lives in unistd.h)
static Preferences prefs;
static QueueHandle_t hitQueue;
static SightingBatch<96> batch;
static NameTracker<64> names;
static NameTracker<64> probeNames;
static NameTracker<16> liveNames(2000);
static FloodMonitor flood;
static portMUX_TYPE floodMux = portMUX_INITIALIZER_UNLOCKED;

static RunRole runRole = RUN_STANDALONE;
static bool setupDone = false;
static uint8_t myMac[6];
static uint16_t myId;
static String clusterKey;
static pairing::NodePair nodePair;     // node with no cluster key: asking to join
static pairing::MasterPair masterPair; // master: the ADD NODE window
static bool unpaired = false;          // node: no cluster key yet

// Standalone + master: the device table and the user's category choice.
static DeviceTable* table = nullptr;
static CatMask userCats = kDefaultCategoriesMask;

// Master
static NodeRegistry nodes;
static AssignMode assignMode = ASSIGN_SPLIT;
static bool localScan = true;

// Where the board lives: stationary, mobile (vehicle) or portable (handheld).
// Mobile/portable watch for devices that stay with us as we move.
static FollowMonitor follow;

// BLE scan style. Passive (default) only listens. Active also sends a scan request,
// so devices answer with their scan response, where many keep their name.
static bool activeScan = false;

// "inspect <mac>": stream one device's raw adverts to the web UI's detail view.
struct InspectBuf {
  uint8_t mac[6];
  uint8_t data[255];
  uint8_t len;
  int8_t rssi;
  bool random;
  bool connectable;
};
static InspectBuf inspectWant;       // which MAC (only mac[] used)
static volatile bool inspectOn = false;
static InspectBuf inspectHit;        // latest matching advert, filled in the BLE callback
static volatile bool inspectReady = false;
static portMUX_TYPE inspectMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t inspectLastMs = 0;

// "query <mac> r|p": briefly connect to ONE device and read what it publishes about
// itself (name, maker, model, firmware, battery). Runs in its own task; scanning
// pauses for the few seconds it takes. The device can see the connection.
static volatile bool queryBusy = false;
static uint32_t bleRestarts = 0;          // BLE scan found stopped and started again
// C5: Bluetooth scans with full-time windows only (part-time ones hear next to nothing)
#if defined(CONFIG_IDF_TARGET_ESP32C5)
#define SS_BLE_FULL_WINDOWS 1
#else
#define SS_BLE_FULL_WINDOWS 0
#endif
static volatile bool bleOffBand = false;  // C5 sharing: Bluetooth off while Wi-Fi is on 5 GHz
static uint32_t bleBlocks = 0;            // C5 sharing: Bluetooth blocks started
static uint32_t zbBlocks = 0;             // C5 node: 802.15.4 (Smart home) blocks started

// ---------------------------------------------------------------------------
// USB serial self-heal (C5 / S3 built-in USB). Seen twice on the master: after the web
// page reconnected, the board still read commands but nothing came back out until a
// reset; scanning and the cluster carried on. If the computer has sent us something,
// we've written since, and 3 s later nothing has gone out, wake the USB transmitter up;
// if that doesn't do it, start its send buffer over (what was waiting is dropped).
#if ARDUINO_USB_MODE && ARDUINO_USB_CDC_ON_BOOT
#include "hal/usb_serial_jtag_ll.h"
static volatile uint32_t usbTxMs = 0, usbRxMs = 0;
static uint32_t usbKicks = 0, usbResets = 0;
static void usbEvent(void*, esp_event_base_t, int32_t id, void*) {
  if (id == ARDUINO_HW_CDC_TX_EVENT) usbTxMs = millis() | 1;
  else if (id == ARDUINO_HW_CDC_RX_EVENT) usbRxMs = millis() | 1;
}
static void usbWatchBegin() { Serial.onEvent(usbEvent); }
static void usbWatch(uint32_t now) {
  // Stuck = the USB send buffer stays (nearly) full for 10 s while the cable is in: we keep
  // writing and nothing drains. (Version 1 waited for the computer to send something, so a
  // logger that only reads never set it off; version 2 used the driver's "sent" events,
  // which don't come for every send, and fired 83 times in 3 h on a healthy link.)
  // A kick is harmless when nobody is reading: it only re-arms the transmitter.
  static uint32_t fullSince = 0, lastKick = 0;
  static uint8_t tries = 0;
  if (now < 60000) return;   // the first minute: the computer may not be reading yet (just flashed)
  const bool full = Serial.availableForWrite() < 256;
  if (!full) {
    if (fullSince && tries) {
      Out.printf("[usb] output resumed after %lu s stuck (kicks %lu, restarts %lu)\n",
                 (unsigned long)((now - fullSince) / 1000), (unsigned long)usbKicks, (unsigned long)usbResets);
    }
    fullSince = 0;
    tries = 0;
    return;
  }
  if (!fullSince) { fullSince = now; return; }
  if (now - fullSince < 10000 || now - lastKick < 10000 || !HWCDC::isPlugged()) return;
  lastKick = now;
  if (++tries <= 2) {
    ++usbKicks;
    usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
    usb_serial_jtag_ll_txfifo_flush();
  } else if (tries == 3) {
    // Kicks didn't do it: start the send buffer over (what was waiting is dropped).
    ++usbResets;
    usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
    Serial.setTxBufferSize(8192);
    usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
    usb_serial_jtag_ll_txfifo_flush();
  } else if (tries > 6) {
    tries = 0;   // nobody reading, most likely: keep trying, gently
  }
}
#else
static void usbWatchBegin() {}
static void usbWatch(uint32_t) {}
static const uint32_t usbKicks = 0, usbResets = 0;
#endif
static volatile bool bleHeld = false;  // node: BLE paused so the radio can hear the master

// Status for the node's own screen and the master's NODES panel
static int8_t masterRssi = -127;      // node: how well we hear the master
static char nodeLabel[kMaxLabel + 1] = {0};  // node: the name it was given on the master
static char myLabel[kMaxLabel + 1] = {0};    // master / standalone: its own name ("label <name>")
static uint32_t identifyUntil = 0;    // node: flash screen / LED until then
static uint32_t sightingsSent = 0;    // node: sightings reported to the master
static uint8_t battPct = 255;         // 0-100 %, 254 = on USB from a computer, 255 = no battery / can't tell
#ifdef SS_GPS
// Heltec Wireless Tracker V1.1: UC6580 GNSS on UART, powered by Vext (Meshtastic's variant)
#ifndef SS_GPS_RX
#define SS_GPS_RX 33      // board RX <- GPS TX
#define SS_GPS_TX 34
#define SS_GPS_RESET 35   // active low
#define SS_GPS_VEXT 3
#endif
static Nmea gps;
#ifndef SS_GPS_BAUD
#define SS_GPS_BAUD 115200
#endif
// Receivers that ship at another speed (the V8's ATGM336H: 9600, or 115200 once Marauder
// has switched it): with no good sentence for 3 s, try the next speed.
static const uint32_t kGpsBauds[] = {SS_GPS_BAUD, 9600, 115200, 38400};
static uint8_t gpsBaudIdx = 0;
static uint32_t gpsBaudSince = 0, gpsGoodAt = 0;
static void gpsBegin() {
#ifdef SS_GPS_VEXT
  pinMode(SS_GPS_VEXT, OUTPUT);
  digitalWrite(SS_GPS_VEXT, HIGH);
#endif
#ifdef SS_GPS_RESET
  pinMode(SS_GPS_RESET, OUTPUT);
  digitalWrite(SS_GPS_RESET, HIGH);
#endif
  Serial1.setRxBufferSize(2048);  // the node listens for the master up to 200 ms at a time
  Serial1.begin(SS_GPS_BAUD, SERIAL_8N1, SS_GPS_RX, SS_GPS_TX);
  gpsBaudSince = millis();
}
static void gpsPoll(uint32_t now) {
  while (Serial1.available()) gps.feed((char)Serial1.read(), now);
  if (gps.sentences() != gpsGoodAt) { gpsGoodAt = gps.sentences(); gpsBaudSince = now; return; }
#ifdef SS_GPS_BAUD_SEARCH
  if (gps.sentences() == 0 && now - gpsBaudSince > 3000) {   // nothing readable yet: next speed
    gpsBaudIdx = (uint8_t)((gpsBaudIdx + 1) % (sizeof(kGpsBauds) / sizeof(kGpsBauds[0])));
    Serial1.updateBaudRate(kGpsBauds[gpsBaudIdx]);
    gpsBaudSince = now;
  }
#endif
}
static uint32_t gpsBaud() { return kGpsBauds[gpsBaudIdx]; }
// GPS jamming / spoofing watch: a snapshot a second; an alarm waits here for flushReports.
static GpsWatch gpsWatch;
static Event gpsEvent;
static bool gpsEventReady = false;
static void gpsWatchTick(uint32_t now) {
  static uint32_t last = 0;
  if (now - last < 1000) return;
  last = now;
  GpsSnap s;
  gpsSnapshot(gps, now, s);
  Event ev;
  if (gpsWatch.update(s, now, ev)) {
    memcpy(ev.src, myMac, 6);
    gpsEvent = ev;
    gpsEventReady = true;
    if (ev.type == EV_GPS_JAM)
      Out.printf("[gps] JAMMING: satellites dropped %u dB under normal (%u tracked, now %u)\n", ev.count, ev.channel, ev.dst[0]);
    else
      Out.printf("[gps] SPOOFING suspected: %s (%u)\n", gpsSpoofWhyName(ev.channel), ev.count);
  }
}
static uint8_t gpsState(uint32_t now) { return gps.state(now); }
#else
static uint8_t gpsState(uint32_t) { return GPS_NONE; }
#endif
#ifdef SS_HAS_DISPLAY
// On USB the battery pin shows the charger's output (about 4.1 V with or without a cell),
// so a percentage would be made up: report "USB" instead.
static uint8_t readBattery() {
#if ARDUINO_USB_MODE && !defined(SS_DISPLAY_TEMBED)   // the T-Embed's fuel gauge is right on USB too
  if (HWCDC::isPlugged()) return 254;
#endif
  return display::batteryPercent();
}
#endif
static bool nodeScreens = true;       // master: node screens on (sent in CONFIG)
static uint8_t alertWake = AW_CRITICAL;   // master: which alerts wake sleeping screens (sent in CONFIG)
static uint8_t myScreen = SS_ON;      // this board's own screen when it isn't a node (V8): on / off / stealth
static uint8_t myAuto = SA_NEVER;     //   and its auto-off
static uint8_t parseScreenAuto(const String& v) {
  return v == "30s" ? SA_30S : v == "1m" ? SA_1MIN : v == "5m" ? SA_5MIN : v == "15m" ? SA_15MIN : SA_NEVER;
}
static bool linkLr = false;
static uint32_t readmits = 0;
static String psramNote = "none";
static size_t psramTotal() { return heap_caps_get_total_size(MALLOC_CAP_SPIRAM); }
static String bootMemLog;   // free KB after each piece started at boot ("mem")
// Master pass timing: a node waits only ~200 ms for the master's answer, so a slow pass
// means missed answers. The longest pass since the last status, and a breakdown of any
// pass over kSlowPassMs ("[master] slow pass").
static constexpr uint32_t kSlowPassMs = 250;
// Under a flood (a beacon / BLE spam tool next to the cluster) every fake is a new
// device, and filing them stalled the master for ~1 s per pass: its queue from the
// nodes overflowed (419 frames) and every node's loss spiked. Filing sightings now
// gets this much of each pass; past it, sighting frames are skipped and counted, while
// heartbeats and the rest are still handled, so the nodes keep the master.
static constexpr uint32_t kIngestBudgetMs = 40;
static uint32_t passStartMs = 0;
static uint32_t shedFrames = 0, shedSightings = 0, shedLogged = 0, shedLogAt = 0;
static inline bool overBudget() { return millis() - passStartMs > kIngestBudgetMs; }
// Where the master's time on node frames goes, since the last status line (reported as
// "rxt": receive+decrypt, heartbeats incl. their CONFIG / dashboard replies, sightings
// filed, everything else; then frame counts for those three; then passes over budget).
enum RxCost : uint8_t { RXC_POLL, RXC_HB, RXC_SIGHT, RXC_OTHER, RXC_COUNT };
static uint32_t rxUs[RXC_COUNT], rxN[RXC_COUNT], rxOverBudget = 0;
// Over budget, the ordinary sightings are skipped (they come round again in seconds);
// these are always filed: strong matches, 50%+ confidence, sub-GHz bursts (often once).
static inline bool mustFile(const Sighting& x) { return x.conf >= 50 || (x.flags & SF_STRONG_MATCH) || x.kind == KIND_SUBGHZ; }
static size_t keepImportant(Sighting* x, size_t n) {
  size_t k = 0;
  for (size_t i = 0; i < n; ++i)
    if (mustFile(x[i])) x[k++] = x[i];
  shedSightings += n - k;
  return k;
}
// Node: a full report buffer sends at once, but no more often than this (a flood
// otherwise had every node sending non-stop). What doesn't fit is dropped and counted.
static constexpr uint32_t kMinReportGapMs = 100;
static uint32_t loopMaxMs = 0, slowPasses = 0;
enum LoopPhase : uint8_t { LP_SERIAL, LP_WEB, LP_HITS, LP_RADIO, LP_REPORT, LP_MAINTAIN, LP_LOG, LP_OUTPUT, LP_SCREEN, LP_COUNT };
static const char* const kPhaseNames[LP_COUNT] = {"serial", "web", "hits", "radio", "ingest", "maintain", "log", "output", "screen"};
static uint32_t phaseMs[LP_COUNT];
// Slow passes by the phase that took longest in them ("slowby" in the status, same order
// as kPhaseNames), and the free-memory low point with the pass it happened in, so a slow
// or memory-hungry spell can be pinned down from the status alone (2.1.8: the 2.1.7
// master had 2304 slow passes and a 20 KB low while nothing was logging it).
static uint32_t slowBy[LP_COUNT];
static uint32_t heapLowKb = 0, heapLowAt = 0;
static uint8_t heapLowPhase = 0xFF;
// A failed allocation is what a memory dip turns into: keep the last one (size, kind of
// memory, who asked) for the status and a log line, so the next logs say what ran short.
static uint32_t lastFailLog = 0;
static volatile uint32_t allocFails = 0, allocFailSize = 0, allocFailCaps = 0;
static const char* volatile allocFailFn = nullptr;
static void onAllocFail(size_t size, uint32_t caps, const char* fn) {
  ++allocFails;
  allocFailSize = size;
  allocFailCaps = caps;
  allocFailFn = fn;
}

static uint32_t phaseMark = 0;
static inline void phaseEnd(LoopPhase p) { const uint32_t t = millis(); phaseMs[p] += t - phaseMark; phaseMark = t; }          // master: offline nodes taken back on their own frames           // master: Long Range link to nodes that can do it
static bool localScreen = true;       // this board's own screen, when it isn't a node
static volatile bool queryDone = false;
static char queryMacStr[18];
static uint8_t queryAddrType = 0;
static String queryJson;          // result, built in the task, printed by loop()
// The last ASK, for the screens' detail page (the V8's own, a CYD's): which device, and what
// it said. askNext is filled by the task; loop() copies it over when the task is done.
struct AskResult {
  uint8_t addr[6] = {0};
  uint8_t state = AS_NONE;
  char maker[kDashAskText + 1] = {0}, model[kDashAskText + 1] = {0}, fw[kDashAskFw + 1] = {0};
  uint8_t batt = 255, svcs = 0;
};
static AskResult askLast, askNext;
static void askCopy(char* dst, size_t cap, const std::string& v) {
  size_t n = 0;
  for (unsigned char c : v) {
    if (n + 1 >= cap) break;
    if (c >= 0x20 && c < 0x7F) dst[n++] = (char)c;   // the screens' font: plain ASCII
  }
  while (n && dst[n - 1] == ' ') --n;
  dst[n] = '\0';
}
// RING: connect to a tracker and ask it to play its sound (shares queryBusy with "query")
static uint8_t ringMac[6];
static uint8_t ringAddrType = 0;
static volatile bool ringDone = false;
static Event ringEv;              // the result, built in the task, sent / shown by loop()
static bool startRing(const uint8_t mac[6], bool random);
static Name queryName;            // device name to put in the table, if one came back
static bool needAssign = false;
static uint32_t badAuth = 0, badFrames = 0;

// Wi-Fi access point (standalone, master): phone/laptop UI with no cable
static bool apOn = false;           // saved setting
static bool apActive = false;       // actually running (never on a node)
static String apName, apPass;

// Node
static uint8_t pinnedCore[6];
static bool corePinned = false;
static bool paired = false;
static uint8_t coreMac[6];
static uint32_t lastCoreContact = 0;
static uint32_t quietChecks = 0, quietSaves = 0;   // node: quiet spells, and those a check-in ended
// How long the master takes to answer a heartbeat (the CONFIG back): the listen after a
// heartbeat ends 40 ms after it comes, so a long window costs Bluetooth time only when needed.
static uint32_t beatSentMs = 0, beatLastMs = 0, beatMaxMs = 0, configAtMs = 0;
static bool quietNow = false;
// Health, reported in every heartbeat so the master can show why a node dropped out.
static constexpr uint32_t kNoMasterRebootMs = 5 * 60 * 1000;  // node: restart after this long alone
// ...but a sudden loss with a strong link has always been this node's radio getting stuck
// (it hears nothing, and comes back within 2 s of a restart), so the first few times in a
// row it restarts after just 60 s. If restarting doesn't find the master either (the
// master really is off), it settles back to every 5 minutes.
static constexpr uint32_t kNoMasterQuickMs = 60 * 1000;
static constexpr uint8_t kNoMasterQuickTries = 3;
// A node at the edge of range (weak link when it lost the master) lost it to distance, not
// to a stuck radio: restarting every minute doesn't help, and keeps it off the air while
// it reboots. It skips the quick restarts and keeps calling (in both modes if it uses
// Long Range), restarting only after kNoMasterRebootMs.
static constexpr int8_t kEdgeRssi = -78;
static bool edgeLoss = false;
static constexpr uint32_t kSelfRestartTag = 0x55AA0006;
static constexpr uint32_t kRadioRestartTag = 0x55AA0009;
static constexpr uint32_t kStuckTxRestartTag = 0x55AA000A;
static constexpr uint32_t kRadioDeadMs = 90000;   // master / standalone: no Wi-Fi frame at all this long = radio didn't start
RTC_NOINIT_ATTR static uint32_t rtcRestartTag;  // survives a software restart, not power loss
RTC_NOINIT_ATTR static uint32_t rtcNoMasterRuns;  // quick no-master restarts in a row
static uint32_t txWaitMax = 0;   // longest wait for the driver that did finish (status: tx_wait_max)
RTC_NOINIT_ATTR static uint32_t rtcStuckMs;   // how long the frames were stuck before a stuck_tx restart
// What the radio was doing when frames last stuck (saved through the restart, logged at
// boot): channel, link channel, ms since the last channel switch / send / finished frame,
// Bluetooth scanning, frames waiting. stuckCtx[0] = magic when valid.
RTC_NOINIT_ATTR static uint32_t rtcStuckCtx[9];
static constexpr uint32_t kStuckCtxMagic = 0x53435458;
static uint16_t lastStuckMs = 0;              // ... read back at boot (heartbeat: stuck_ms)
static uint8_t bootWhy = RW_UNKNOWN;
static uint16_t linkLosses = 0;
static uint32_t lostSince = 0;
static uint32_t bootTagSeen = 0;          // for the boot log: what the last run left behind
static int bootRawReason = 0;
static uint8_t readResetWhy() {
  const esp_reset_reason_t r = esp_reset_reason();
  bootTagSeen = rtcRestartTag;
  bootRawReason = (int)r;
  const bool self = rtcRestartTag == kSelfRestartTag, radio = rtcRestartTag == kRadioRestartTag,
             stuck = rtcRestartTag == kStuckTxRestartTag;
  rtcRestartTag = 0;
  if (r == ESP_RST_SW && radio) return RW_RADIO;
  if (r == ESP_RST_SW && stuck) {
    lastStuckMs = (uint16_t)(rtcStuckMs > 0xFFFF ? 0xFFFF : rtcStuckMs);
    return RW_STUCK_TX;
  }
  switch (r) {
    case ESP_RST_POWERON: case ESP_RST_EXT: return RW_POWER;
    case ESP_RST_SW: return self ? RW_NO_MASTER : RW_SOFTWARE;
    case ESP_RST_PANIC: return RW_CRASH;
    case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: return RW_WATCHDOG;
    case ESP_RST_BROWNOUT: return RW_BROWNOUT;
    case ESP_RST_DEEPSLEEP: return RW_DEEPSLEEP;
#if ESP_IDF_VERSION_MAJOR >= 5
    case ESP_RST_USB: case ESP_RST_JTAG: return RW_USB;
#endif
    default: return RW_UNKNOWN;
  }
}
static uint8_t nodeSlot = 0xFF;

// Local scanner (every role)
static Config cfg;                         // current scan assignment
static volatile CatMask catMask = 0;      // read in radio callbacks
static volatile int8_t rssiFloor = -95;
// The cluster's link channel (ESP-NOW and the Wi-Fi page): 1, 6 or 11, saved as "lch".
// The master can move it (automatically, or from the page); nodes follow, and a node that
// lost the master looks for it on each in turn (ss_linkchan.h).
static uint8_t homeChannel = kLinkChannelDefault;
static uint8_t savedChannel = kLinkChannelDefault;
static uint8_t moveTo = 0;          // a move in progress: to this channel ...
static uint32_t moveAt = 0;         // ... at this time
static uint32_t searchStep = 0, searchAt = 0;   // node looking for the master: which channel next
static constexpr uint32_t kSearchDwellMs = 3000;     // listen this long on each channel
static constexpr uint32_t kNodeMoveDelayMs = 4000;   // node: follow a move this long after hearing it
static constexpr uint32_t kMasterMoveDelayMs = 6000; // master: tell everyone, then move
static volatile uint8_t curChannel = kLinkChannelDefault;
// Master: automatic (survey and move when another channel is clearly better) or fixed by hand
static bool lchAuto = true;
static LinkSurvey lchSurvey;               // latest survey (refreshed every minute)
static LinkChooser lchChooser;             // averages the surveys, wants a streak, remembers measured loss
static uint32_t lchSurveyAt = 0, lchDecideAt = 0, lchMovedAt = 0;
static uint8_t lchFrom = 0;                // last move: from this channel ...
static char lchWhy[8] = "";                // ... and why ("auto" / "manual")
static constexpr uint32_t kLchFirstLookMs = 10 * 60 * 1000;   // auto: survey this long before the first move
static constexpr uint32_t kLchDecideMs = 10 * 60 * 1000;      // ... then decide this often
static constexpr uint32_t kLchHoldMs = 6UL * 60 * 60 * 1000;  // ... and move at most once in this long
static uint8_t hopCursor = kChannelCount - 1;
static volatile uint32_t wifiFrames = 0, bleAdvs = 0, queueDrops = 0;

// Bluetooth listening time, for the status line's "ble_min" (the last full minute):
// how much of it the scan really ran, how often it was stopped and started, and by what.
static volatile bool bleOn = false;
static volatile uint32_t bleOnSince = 0, bleOnAcc = 0, bleStartsN = 0, bleStopsN = 0, bleTalkStops = 0,
                         bleSelfEnds = 0;
static void bleMarkOn() {
  if (bleOn) return;
  bleOn = true;
  bleOnSince = millis();
  ++bleStartsN;
}
static void bleMarkOff() {
  if (!bleOn) return;
  bleOn = false;
  bleOnAcc += millis() - bleOnSince;
  ++bleStopsN;
}
static uint32_t bleOnTotal(uint32_t now) { return bleOnAcc + (bleOn ? now - bleOnSince : 0); }
struct BleMinute { uint8_t on_pct = 0; uint32_t adv = 0, starts = 0, stops = 0, talk = 0, ends = 0; bool valid = false; };
static BleMinute bleMin;
static void bleMinuteTick(uint32_t now) {
  static uint32_t t0 = 0, on0 = 0, adv0 = 0, st0 = 0, sp0 = 0, tk0 = 0, en0 = 0;
  if (!t0) { t0 = now; on0 = bleOnTotal(now); adv0 = bleAdvs; st0 = bleStartsN; sp0 = bleStopsN; tk0 = bleTalkStops; en0 = bleSelfEnds; return; }
  if (now - t0 < 60000) return;
  const uint32_t on = bleOnTotal(now);
  bleMin.on_pct = (uint8_t)((uint64_t)(on - on0) * 100 / (now - t0));
  bleMin.adv = bleAdvs - adv0;
  bleMin.starts = bleStartsN - st0;
  bleMin.stops = bleStopsN - sp0;
  bleMin.talk = bleTalkStops - tk0;
  bleMin.ends = bleSelfEnds - en0;
  bleMin.valid = true;
  t0 = now; on0 = on; adv0 = bleAdvs; st0 = bleStartsN; sp0 = bleStopsN; tk0 = bleTalkStops; en0 = bleSelfEnds;
}

static uint32_t lastHop = 0, lastReport = 0, lastHeartbeat = 0, lastHello = 0;
static uint32_t lastStatus = 0, lastMaintain = 0, droppedShown = 0;

static Name pendingNames[8];
static uint8_t nPendingNames = 0;

static bool hasTable() { return runRole != RUN_NODE; }
static bool roleWantsBle() { return cfg.role == ROLE_BLE || cfg.role == ROLE_BOTH; }
static bool roleWantsWifi() { return cfg.role == ROLE_WIFI || cfg.role == ROLE_BOTH; }
// Probed network names only while someone turned them on (they're chatty: phones rotate
// their address and ask again every few seconds).
static bool probesWanted() { return runRole == RUN_NODE ? (cfg.node_flags & NF_PROBES) != 0 : g_probesOn; }

// ---------------------------------------------------------------------------
// Radio callbacks: classify, filter, enqueue. Keep them short.

static void enqueue(const Sighting& s, const char* name, uint8_t name_len, uint8_t what = NAME_DEVICE,
                    const ApMeta* ap = nullptr, bool note_only = false) {
  RxItem it;
  it.s = s;
  it.note_only = note_only;
  it.name_len = name_len;
  it.what = what;
  it.has_ap = ap != nullptr;
  if (ap) it.ap = *ap;
  if (name_len) memcpy(it.name, name, name_len);
  it.name[name_len] = '\0';
  if (xQueueSend(hitQueue, &it, 0) != pdTRUE) queueDrops = queueDrops + 1;
#ifdef SS_DISPLAY_TEMBED
  if (!note_only && kindIsBle(s.kind)) display::onSighting(s, it.name);   // HUNT: what this board hears itself
#endif
}

#ifdef SS_LORA
static void loraSink(const Sighting& s, const char* name, uint8_t name_len, uint8_t what) { enqueue(s, name, name_len, what); }
#endif

// Wi-Fi clients heard in their own traffic: at most one report per client every few
// seconds (a busy client sends hundreds of frames a second). Wi-Fi task only.
static bool clientDue(const uint8_t mac[6], uint32_t now) {
  static uint8_t macs[48][6];
  static uint32_t at[48];
  static uint8_t used = 0;
  size_t oldest = 0;
  for (size_t i = 0; i < used; ++i) {
    if (memcmp(macs[i], mac, 6) == 0) {
      if (now - at[i] < 3000) return false;
      at[i] = now;
      return true;
    }
    if (at[i] < at[oldest]) oldest = i;
  }
  const size_t slot = used < 48 ? used++ : oldest;
  memcpy(macs[slot], mac, 6);
  at[slot] = now;
  return true;
}

// Remote ID: the drone's serial, where it is and where its pilot is, as notes on it.
static void enqueueRemoteId(const Sighting& s, const RemoteId& r) {
  char t[kMaxName + 1];
  auto e7 = [](char* o, size_t n, int32_t v) {
    const long a = labs((long)v);
    return snprintf(o, n, "%s%ld.%07ld", v < 0 ? "-" : "", a / 10000000, a % 10000000);
  };
  int l;
  if (r.has_id) {
    l = snprintf(t, sizeof(t), "%s|%u|%u", r.id, r.id_type, r.ua_type);
    enqueue(s, t, (uint8_t)(l < (int)kMaxName ? l : (int)kMaxName), NAME_RID_ID, nullptr, true);
  }
  if (r.has_loc) {
    l = e7(t, sizeof(t), r.lat_e7); t[l++] = ',';
    l += e7(t + l, sizeof(t) - l, r.lon_e7);
    l += snprintf(t + l, sizeof(t) - l, ",%d", r.alt_m);
    enqueue(s, t, (uint8_t)(l < (int)kMaxName ? l : (int)kMaxName), NAME_POS, nullptr, true);
    l = snprintf(t, sizeof(t), "%d,%u,%u,%u", r.height_m, r.speed_cms, r.dir, r.status);
    enqueue(s, t, (uint8_t)l, NAME_RID_MOVE, nullptr, true);
  }
  if (r.has_op) {
    l = e7(t, sizeof(t), r.op_lat_e7); t[l++] = ',';
    l += e7(t + l, sizeof(t) - l, r.op_lon_e7);
    enqueue(s, t, (uint8_t)(l < (int)kMaxName ? l : (int)kMaxName), NAME_RID_OP, nullptr, true);
  }
  if (r.text[0]) enqueue(s, r.text, (uint8_t)strlen(r.text), NAME_RID_TEXT, nullptr, true);
}

static void onWifiData(const wifi_promiscuous_pkt_t* pkt) {
  const int len = pkt->rx_ctrl.sig_len - 4;
  const int8_t rssi = (int8_t)pkt->rx_ctrl.rssi;
  if (len < 24 || !roleWantsWifi() || rssi < rssiFloor) return;
  WifiFrame f;
  // Only frames a client sends to its access point: the signal is the client's own.
  if (!parseWifiFrame(pkt->payload, (size_t)len, f) || !f.to_ds || f.from_ds) return;
  if (macIsMulticast(f.addr2) || macIsMulticast(f.addr1) || memcmp(f.addr1, f.addr2, 6) == 0) return;
  if (!clientDue(f.addr2, millis())) return;
  const Match m = classifyWifi(f);
  if (!(catMask & catBit(m.category))) return;
  char bssid[18];
  formatMac(f.addr1, bssid);
  enqueue(makeWifiSighting(f, m, curChannel, rssi), bssid, 17, NAME_LINK);   // and which network it's on
}

static void onPromisc(void* buf, wifi_promiscuous_pkt_type_t type) {
  if (type == WIFI_PKT_DATA) { onWifiData((const wifi_promiscuous_pkt_t*)buf); return; }
  if (type != WIFI_PKT_MGMT) return;
  const wifi_promiscuous_pkt_t* pkt = (const wifi_promiscuous_pkt_t*)buf;
  wifiFrames = wifiFrames + 1;
  int len = pkt->rx_ctrl.sig_len - 4;  // strip FCS
  if (len < 24) return;
  const int8_t rssi = (int8_t)pkt->rx_ctrl.rssi;

  WifiFrame f;
  if (!parseWifiFrame(pkt->payload, (size_t)len, f)) return;
  const uint8_t ch = curChannel;

  if (f.kind == KIND_WIFI_OTHER) {  // deauth / disassoc floods
    if (catMask & catBit(CAT_PENTEST)) {
      portENTER_CRITICAL(&floodMux);
      flood.onFrame(f, ch, millis());
      portEXIT_CRITICAL(&floodMux);
    }
    // Action frames that say who sent them: AWDL (Apple) and Wi-Fi Direct
    if ((f.awdl || f.p2p) && roleWantsWifi() && rssi >= rssiFloor && !macIsMulticast(f.addr2)) {
      const Match m = classifyWifi(f);
      if (catMask & catBit(m.category)) enqueue(makeWifiSighting(f, m, ch, rssi), nullptr, 0);
    }
    return;
  }
  if (!roleWantsWifi() || rssi < rssiFloor || macIsMulticast(f.addr2)) return;
  if ((f.kind == KIND_WIFI_BEACON || f.kind == KIND_WIFI_PROBE_RESP) && (catMask & catBit(CAT_PENTEST))) {
    portENTER_CRITICAL(&floodMux);
    flood.onApFrame(f, ch, millis());
    portEXIT_CRITICAL(&floodMux);
  }
  const Match m = classifyWifi(f);
  if (!(catMask & catBit(m.category))) return;
  const Sighting s = makeWifiSighting(f, m, ch, rssi);
  const bool apFrame = f.kind == KIND_WIFI_BEACON || f.kind == KIND_WIFI_PROBE_RESP;
  const bool hasName = f.has_ssid && f.ssid_len && f.ssid[0];
  if (apFrame) {
    // An access point's SSID becomes its name (hidden networks send an empty or zeroed
    // one), plus what its beacon says about it.
    ApMeta ap;
    ap.sec = f.sec; ap.gen = f.gen; ap.width = f.width; ap.util = f.util; ap.sta = f.sta;
    if (f.tsf && f.tsf < 157680000ull * 1000000ull) ap.up_s = (uint32_t)(f.tsf / 1000000ull);   // < 5 years: plausible
    strncpy(ap.wps, f.wps, kMaxWps);
    ap.wps[kMaxWps] = '\0';
    enqueue(s, hasName ? f.ssid : nullptr, hasName ? f.ssid_len : 0, NAME_DEVICE, &ap);
    RemoteId rid;
    if (f.rid && decodeRemoteIdWifi(f.rid, f.rid_len, rid)) enqueueRemoteId(s, rid);
  } else if (f.kind == KIND_WIFI_PROBE_REQ && hasName && probesWanted()) {
    enqueue(s, f.ssid, f.ssid_len, NAME_PROBE);   // a network this phone is looking for
  } else {
    enqueue(s, nullptr, 0);
  }
}

class ScanCallbacks : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* dev) override {
    bleAdvs = bleAdvs + 1;
    const int rssi = dev->getRSSI();
    if (rssi < rssiFloor) return;
    BleAdv a;
    const uint8_t* le = dev->getAddress().getVal();  // NimBLE stores LSB first
    for (int i = 0; i < 6; ++i) a.addr[i] = le[5 - i];
    a.addr_type = dev->getAddress().getType() == BLE_ADDR_PUBLIC ? SS_ADDR_PUBLIC : SS_ADDR_RANDOM;
    a.rssi = (int8_t)rssi;
    a.connectable = dev->isConnectable();
    const std::vector<uint8_t>& payload = dev->getPayload();
    parseBleAdv(payload.data(), payload.size(), a);
    if (inspectOn && !inspectReady && memcmp(a.addr, inspectWant.mac, 6) == 0) {
      portENTER_CRITICAL(&inspectMux);
      memcpy(inspectHit.mac, a.addr, 6);
      inspectHit.len = (uint8_t)(payload.size() > sizeof(inspectHit.data) ? sizeof(inspectHit.data) : payload.size());
      memcpy(inspectHit.data, payload.data(), inspectHit.len);
      inspectHit.rssi = a.rssi;
      inspectHit.random = a.addr_type != SS_ADDR_PUBLIC;
      inspectHit.connectable = a.connectable;
      inspectReady = true;
      portEXIT_CRITICAL(&inspectMux);
    }
    if (!a.name_len) a.name_len = bleModelName(a, a.name);  // e.g. "AirPods Pro (2nd gen)"
    const Match m = classifyBle(a);
    Sighting s = makeBleSighting(a, m, 0);
    if (!(catMask & catBit(m.category))) {
      // Pentest on: still forward fakeable adverts so BLE spam can be spotted,
      // flagged so they stay out of the (disabled) category's counts.
      if (!(catMask & catBit(CAT_PENTEST)) || !isSpoofableSig(m.sig_id)) return;
      s.flags |= SF_SPAM_PROBE;
    }
    enqueue(s, a.name, a.name_len);
    RemoteId rid;
    if (m.sig_id == SIG_REMOTE_ID_BLE && remoteIdFromBle(a, rid)) enqueueRemoteId(s, rid);
  }
  void onScanEnd(const NimBLEScanResults&, int) override {
    // Restart if the stack stopped us (e.g. after a duty change).
    if (bleOn) ++bleSelfEnds;   // ended without us asking
    bleMarkOff();
    if (queryBusy || bleHeld || bleOffBand) return;  // paused on purpose
    if (roleWantsBle() && cfg.ble_duty_pct > 0) {
      NimBLEDevice::getScan()->start(0, true, false);
      if (NimBLEDevice::getScan()->isScanning()) bleMarkOn();
    }
  }
};
static ScanCallbacks scanCallbacks;

// ---------------------------------------------------------------------------
// Local scan plan

// Pause / resume BLE scanning from this (Arduino loop) task.
// Not NimBLEScan::stop() / start(..., isContinue=false): those free NimBLE's internal
// list of half-received adverts from this task while NimBLE's own task may be using
// it, a race that crashed the Heltec (heap corruption in NimBLEScan::clearResults)
// when it was stopping and starting the scan several times a second looking for a
// lost master. NimBLE cleans that list up itself, in its own task.
static void bleStop() {
  ble_gap_disc_cancel();
  bleMarkOff();
}
static void bleStart() {
  NimBLEDevice::getScan()->start(0, true, false);
  if (NimBLEDevice::getScan()->isScanning()) bleMarkOn();
}

// HUNT on a Bluetooth device (T-Embed): listen full-time while it lasts, so its signal
// strength updates with every advert it sends.
static bool huntBleFull = false;
static void applyBleDuty() {
  NimBLEScan* scan = NimBLEDevice::getScan();
  const uint8_t duty = huntBleFull ? 100 : roleWantsBle() ? cfg.ble_duty_pct : 0;   // hunting: on whatever the job
  bleStop();
  if (duty == 0) return;
  // NimBLE takes milliseconds: 100 ms interval, window = duty share of it. On a C5 the
  // window is always the whole interval: part-time windows hear next to nothing there
  // (see hop() for how its Bluetooth share is given instead).
  const uint16_t interval = 100;
#if SS_BLE_FULL_WINDOWS
  const uint16_t window = interval;
#else
  uint16_t window = (uint16_t)((interval * duty) / 100);
  if (window < 10) window = 10;
  if (window > interval) window = interval;
#endif
  scan->setInterval(interval);
  scan->setWindow(window);
  if (!bleOffBand) bleStart();   // C5 sharing: the next Bluetooth block starts it
}

// Remembered across restarts: was the master's last word "use Long Range"? A node that
// restarts out at the edge (no master for a while) would otherwise call for it at normal
// speed only, which may not reach.
static bool lrRemembered = false;
static void rememberLr(bool lr, bool fast) {
  if (lr != lrRemembered) prefs.putBool("lrlink", lr);
  if (lr && fast != prefs.getBool("lrfast", true)) prefs.putBool("lrfast", fast);
  lrRemembered = lr;
}

static void applyConfig(const Config& c) {
#if defined(SS_DISPLAY_TEMBED)
  if (runRole == RUN_NODE && c.cfg_version)
    display::setRules(c.node_flags & NF_DISPLAY_OFF, c.node_flags & NF_STEALTH, c.screen_auto, c.alert_wake);
#endif
  // (Heltec: heltecScreen() below follows the same rules every loop)
  // Long Range link to the master, when the master turned it on
  if (runRole == RUN_NODE && paired && c.cfg_version) {
    espLink.setLrFast((c.node_flags & NF_LR_FAST) != 0);
    espLink.setPeerLongRange(coreMac, (c.node_flags & NF_LONG_RANGE) != 0);
    rememberLr((c.node_flags & NF_LONG_RANGE) != 0, (c.node_flags & NF_LR_FAST) != 0);
  }
#ifdef SS_LORA
  // What the LoRa radio listens to: the master's choice for this node
  if (runRole == RUN_NODE && c.cfg_version) lora::setMode(c.lora_mode, c.lora_slot);
#endif
  const bool bleChanged = c.ble_duty_pct != cfg.ble_duty_pct || c.role != cfg.role;
  cfg = c;
  catMask = c.category_mask;
  rssiFloor = c.rssi_floor;
  if (bleChanged) applyBleDuty();
  Out.printf("[%s] scan plan v%u role=%s cats=0x%05lX channels=%u dwell=%u report=%u ble=%u%%\n",
                runRoleName(runRole), c.cfg_version, roleName(c.role), (unsigned long)c.category_mask,
                channelCount(c.channel_mask), c.dwell_ms, c.report_ms, c.ble_duty_pct);
}

// Node before the master assigns anything: listen to everything on the home channel.
static void nodeDefaultConfig() {
  Config c;
  c.cfg_version = 0;
  // Unpaired: nothing to report to, so keep the radio on the home channel listening for
  // a master's pairing offer (no Bluetooth scanning taking turns with it).
  c.role = unpaired ? ROLE_WIFI : ROLE_BOTH;
  c.category_mask = kDefaultCategoriesMask;
  c.channel_mask = 0;
  c.ble_duty_pct = unpaired ? 0 : 70;
  c.report_ms = 1000;
  applyConfig(c);
}

// Standalone: the whole plan on this one radio, same rules as a single node.
// Master: its own radio never leaves the home channel (it must hear the nodes),
// so it gets BLE at a modest duty plus Wi-Fi on the home channel only.
static void applyLocalPlan() {
  Config c;
  c.cfg_version = (uint8_t)(cfg.cfg_version + 1);
  c.category_mask = userCats;
  c.report_ms = 1000;
  if (runRole == RUN_MASTER) {
    const ScanPlan plan = planForCategories(userCats);
    c.channel_mask = 0;
    c.ble_duty_pct = localScan && plan.ble_duty_pct ? kMasterLocalDuty : 0;
    c.role = !localScan ? ROLE_BLE : (!plan.channel_mask ? ROLE_BLE : (!plan.ble_duty_pct ? ROLE_WIFI : ROLE_BOTH));
    if (!localScan) c.category_mask = 0;
  } else if (apActive) {
    // Standalone serving its own Wi-Fi: an access point can't hop, so Wi-Fi listens
    // on the AP's channel only, and BLE leaves the radio enough air time for the phone.
    const ScanPlan plan = planForCategories(userCats);
    c.channel_mask = 0;
    c.ble_duty_pct = plan.ble_duty_pct > kApMaxBleDuty ? kApMaxBleDuty : plan.ble_duty_pct;
    c.role = !plan.channel_mask ? ROLE_BLE : (!plan.ble_duty_pct ? ROLE_WIFI : ROLE_BOTH);
  } else {
    const ScanPlan plan = planForCategories(userCats);
    c.channel_mask = plan.channel_mask;
    c.ble_duty_pct = plan.ble_duty_pct;
    c.dwell_ms = plan.dwell_ms;
    c.role = !plan.channel_mask ? ROLE_BLE : (!plan.ble_duty_pct ? ROLE_WIFI : ROLE_BOTH);
  }
  applyConfig(c);
}

static void goHome() {
  if (curChannel != homeChannel) {
    setRadioChannel(homeChannel);
    curChannel = homeChannel;
    // Let the radio settle on the channel before sending: every T-Embed stuck restart
    // (Nov 16) began with a send 3 ms after hopping home.
    if (runRole == RUN_NODE) delay(5);
  }
}

// ---------------------------------------------------------------------------
// Settings

static void saveAndReboot(const char* why) {
  Out.printf("{\"t\":\"ack\",\"cmd\":\"%s\",\"reboot\":true}\n", why);
  Out.printf("[%s] %s saved, rebooting\n", runRoleName(runRole), why);
  Serial.flush();
  delay(300);
  ESP.restart();
}

static void setCats(CatMask m) {
  userCats = m & kAllCategoriesMask;
  prefs.putULong("catm", userCats);
  if (runRole == RUN_MASTER) needAssign = true;
  applyLocalPlan();
}

// Moves this board's link to `ch` now (radio, and the Wi-Fi page's access point with it).
static void applyLinkChannel(uint8_t ch, uint32_t now);


static void saveLinkChannel(uint8_t ch) {
  if (ch == savedChannel || !linkChannelValid(ch)) return;
  savedChannel = ch;
  prefs.putUChar("lch", ch);
}


// Node / unpaired board looking for the master: each link channel in turn, the last known first.
static void searchLinkChannel(uint32_t now) {
  if (searchAt && now - searchAt < kSearchDwellMs) return;
  searchAt = now ? now : 1;
  homeChannel = linkSearchChannel(savedChannel, searchStep++);
  setRadioChannel(homeChannel);
  curChannel = homeChannel;
}

// ---------------------------------------------------------------------------
// Node side of the link


// A node that was told to use Long Range calls for a lost master in both modes, in
// turns, so a master that has since switched LR off (or a new one) still hears it.
static void helloRate() {
  static bool lr = false;
  const bool want = ((cfg.node_flags & NF_LONG_RANGE) || lrRemembered) && espLink.lrCapable();
  lr = want ? !lr : false;
  espLink.setBroadcastLongRange(lr);
}

static void sendHello() {
  helloRate();
  Hello h;
  memcpy(h.mac, myMac, 6);
  h.fw_version = SS_FW_VERSION;
  h.hw = SS_HW_TYPE;
  h.caps = CAP_WIFI24 | CAP_BLE;
#if SOC_WIFI_SUPPORT_5G
  h.caps |= CAP_WIFI5;
#endif
#ifdef SS_LORA
  if (lora::ready()) h.caps |= CAP_LORA_915;
#endif
#ifdef SS_GPS
  h.caps |= CAP_GPS;
#endif
  h.role_pref = ROLE_AUTO;
  uint8_t buf[32];
  h.auth = espLink.authTag(buf, helloAuthInput(h, buf, sizeof(buf)));
  const size_t n = encodeHello(h, buf, sizeof(buf));
  // Broadcast, signed with the cluster key (not encrypted): the master can't decrypt a
  // node it hasn't met yet. Everything after WELCOME is encrypted.
  espLink.send(nullptr, MSG_HELLO, myId, buf, n);
}

static void sendHeartbeat() {
  beatSentMs = millis() | 1;
  Heartbeat hb;
  hb.uptime_s = millis() / 1000;
  hb.cfg_version = cfg.cfg_version;
  hb.channel = curChannel;
  const uint32_t dropped = batch.takeDropped() + queueDrops;
  hb.dropped = (uint16_t)(dropped > 0xFFFF ? 0xFFFF : dropped);
  queueDrops = 0;
  hb.wifi_frames = wifiFrames;
  hb.ble_adv = bleAdvs;
  hb.batt_pct = battPct;
  hb.reset = bootWhy;
  hb.heap_kb = (uint16_t)(ESP.getFreeHeap() / 1024);
  hb.heap_min_kb = (uint16_t)(ESP.getMinFreeHeap() / 1024);
  hb.losses = linkLosses;
  hb.link = (espLink.lrCapable() ? HL_LR_CAPABLE : 0) | (paired && espLink.peerLongRange(coreMac) ? HL_LR_ON : 0);
  hb.tx_wait_ms = (uint16_t)(txWaitMax > 0xFFFF ? 0xFFFF : txWaitMax);
  hb.stuck_ms = lastStuckMs;
  hb.release = ssReleaseCode();
  hb.build = ssBuildStamp;
#ifdef SS_DISPLAY_TEMBED
  hb.wants = HBW_ALERTS;   // the ALERTS page
#endif
  hb.gps = gpsState(millis());
#ifdef SS_GPS
  hb.gps_sats = gps.sats();
  {
    double la, lo;
    if (hb.gps >= GPS_FIX_2D && gps.position(la, lo)) {
      hb.has_pos = true;
      hb.lat_e7 = (int32_t)(la * 1e7);
      hb.lon_e7 = (int32_t)(lo * 1e7);
    }
    gps.utc(millis(), hb.utc);
  }
#endif
  uint8_t buf[64];
  espLink.send(coreMac, MSG_HEARTBEAT, myId, buf, encodeHeartbeat(hb, buf, sizeof(buf)));
#ifdef SS_GPS
  // Fix details and satellites for the web page's GPS window (every heartbeat, 5 s)
  if (hb.gps) {
    static GpsInfo gi;
    fillGpsInfo(gps, millis(), gi);
    uint8_t gb[kMaxPayload];
    espLink.send(coreMac, MSG_GPS, myId, gb, encodeGpsInfo(gi, gb, sizeof(gb)));
  }
#endif
}

// Forget the cluster (key and master) and come back up asking to be paired.
static void unpairAndRestart() {
  prefs.remove("key");
  prefs.remove("core");
  prefs.remove("lrlink");
  Out.println("{\"t\":\"ack\",\"cmd\":\"pair\",\"reboot\":true}");
  Out.println("[pair] cluster key dropped, restarting to pair again");
  Serial.flush();
  delay(200);
  ESP.restart();
}

static void pairRequestNow() { nodePair.request(); }

static void nodeHandlePacket(const RxPacket& p) {
  Header h;
  const uint8_t* pl;
  size_t n;
  if (!decodeFrame(p.data, p.len, h, &pl, &n)) return;
  if (unpaired) { nodePair.handle(p, h, pl, n, millis()); return; }  // only pairing until we have a key
  if (h.type == MSG_PAIR_REQ || h.type == MSG_PAIR_OFFER || h.type == MSG_PAIR_KEY) return;
  if (corePinned && memcmp(p.src, pinnedCore, 6) != 0) return;
  if (paired && memcmp(p.src, coreMac, 6) == 0) masterRssi = p.rssi;

  if (h.type == MSG_WELCOME) {
    Welcome w;
    if (!decodeWelcome(pl, n, w)) return;
    if (espLink.hasKey()) {
      uint8_t buf[32];
      if (w.auth != espLink.authTag(buf, welcomeAuthInput(w, myMac, buf, sizeof(buf)))) {
        Out.println("[node] WELCOME with bad auth ignored");
        return;
      }
    }
    if (!paired || memcmp(coreMac, p.src, 6) != 0) {
      memcpy(coreMac, p.src, 6);
      espLink.addPeer(coreMac);
      paired = true;
      rtcNoMasterRuns = 0;
      lostSince = 0;
      edgeLoss = false;
      char s[18];
      formatMac(coreMac, s);
      Out.printf("[node] paired with master %s as node %u\n", s, w.node_index);
    }
    nodeSlot = w.node_index;
    lastCoreContact = millis();
    saveLinkChannel(homeChannel);   // found it here: look here first next time
    searchStep = 0;
    searchAt = 0;
  } else if (h.type == MSG_COMMAND) {
    if (!paired || memcmp(coreMac, p.src, 6) != 0) return;
    NodeCommand c;
    if (!decodeCommand(pl, n, c)) return;
    if (c.cmd == NC_REBOOT) {
      Out.println("[node] reboot requested by the master");
      Serial.flush();
      delay(100);
      ESP.restart();
    } else if (c.cmd == NC_IDENTIFY) {
      static uint32_t identifyStarted = 0;
      // The master repeats a request for ~16 s: one flash per request.
      if (!identifyStarted || millis() - identifyStarted > 20000) {
        identifyStarted = millis();
        identifyUntil = millis() + (uint32_t)(c.arg ? c.arg : 10) * 1000;
        Out.println("[node] identify requested by the master");
      }
    } else if (c.cmd == NC_RING && c.len == 6) {
      // The master repeats a command for ~16 s: ring once per tracker
      static uint8_t last[6];
      static uint32_t lastMs = 0;
      if (memcmp(last, c.text, 6) != 0 || millis() - lastMs > 30000) {
        memcpy(last, c.text, 6);
        lastMs = millis();
        Out.println("[node] RING requested by the master");
        if (!startRing((const uint8_t*)c.text, c.arg)) {
          Event ev;
          ev.type = EV_RING;
          memcpy(ev.src, c.text, 6);
          ev.channel = RING_BUSY;
          uint8_t buf[32];
          espLink.send(coreMac, MSG_EVENT, myId, buf, encodeEvent(ev, buf, sizeof(buf)));
        }
      }
    } else if (c.cmd == NC_LABEL && strcmp(nodeLabel, c.text) != 0) {
      memcpy(nodeLabel, c.text, sizeof(nodeLabel));
      Out.printf("[node] the master calls this node \"%s\"\n", nodeLabel);
    } else if (c.cmd == NC_UNPAIR) {
      Out.println("[node] the master forgot this node");
      unpairAndRestart();
    } else if (c.cmd == NC_CHANNEL) {   // repeated for a while: act on the first
      if (linkChannelValid(c.arg) && c.arg != homeChannel && c.arg != moveTo) {
        moveTo = c.arg;
        moveAt = millis() + kNodeMoveDelayMs;
        Out.printf("[node] the cluster is moving to channel %u, following in %lu s\n", c.arg, (unsigned long)(kNodeMoveDelayMs / 1000));
      }
    }
#ifdef SS_DISPLAY_TEMBED
  } else if (h.type == MSG_DASH) {   // the ALERTS page: the cluster's summary and latest alert
    if (!paired || memcmp(coreMac, p.src, 6) != 0) return;
    static Dash d;
    if (decodeDash(pl, n, d)) display::onDash(d);
  } else if (h.type == MSG_DASH_VIEW) {   // ... and its recent events
    if (!paired || memcmp(coreMac, p.src, 6) != 0 || dashViewOf(pl, n) != DV_EVENTS) return;
    static DashEvents e;
    if (decodeDashEvents(pl, n, e)) display::onEvents(e);
#endif
  } else if (h.type == MSG_CONFIG) {
    if (!paired || memcmp(coreMac, p.src, 6) != 0) return;
    Config c;
    if (!decodeConfig(pl, n, c)) return;
    if (quietNow) {
      quietNow = false;
      ++quietSaves;
      const uint32_t q = (millis() - lastCoreContact) / 1000;
      if (q >= 12)   // the short ones are counted in the status ("quiet"), not logged one by one
        Out.printf("[node] the master answered after %lu s quiet (%lu of %lu quiet spells ended this way)\n",
                   (unsigned long)q, (unsigned long)quietSaves, (unsigned long)quietChecks);
    }
    lastCoreContact = millis();
    configAtMs = lastCoreContact | 1;
    if (beatSentMs) {
      beatLastMs = configAtMs - beatSentMs;
      if (beatLastMs > beatMaxMs) beatMaxMs = beatLastMs;
      beatSentMs = 0;
    }
    if (strcmp(nodeLabel, c.label) != 0) {  // the name you gave it on the master
      memcpy(nodeLabel, c.label, sizeof(nodeLabel));
      Out.printf("[node] the master calls this node \"%s\"\n", nodeLabel);
    }
    uint8_t a[kMaxConfigSize], b[kMaxConfigSize];
    const size_t la = encodeConfig(c, a, sizeof(a)), lb = encodeConfig(cfg, b, sizeof(b));
    if (la != lb || memcmp(a, b, la) != 0) applyConfig(c);  // only on a real change
  }
}

// ---------------------------------------------------------------------------
// Master side of the link

static void sendCommand(int slot, const NodeCommand& c) {
  uint8_t buf[40];
  espLink.send(nodes.at(slot).mac, MSG_COMMAND, myId, buf, encodeCommand(c, buf, sizeof(buf)));
}

// A node only hears the master while it isn't scanning Bluetooth, i.e. right after it
// checks in. So a command (identify, reboot) is held and repeated with each reply to
// its heartbeat for a while, and dropped once the node says hello again (it rebooted).
static constexpr uint32_t kCommandHoldMs = 16000;
static NodeCommand pendingCmd[kMaxNodes];
static uint32_t pendingUntil[kMaxNodes];
static void queueCommand(int slot, const NodeCommand& c) {
  pendingCmd[slot] = c;
  pendingUntil[slot] = millis() + kCommandHoldMs;
  sendCommand(slot, c);  // and try right away too
}
static void sendPending(int slot) {
  if (pendingUntil[slot] && (int32_t)(pendingUntil[slot] - millis()) > 0) sendCommand(slot, pendingCmd[slot]);
  else pendingUntil[slot] = 0;
}

// One line per sub-GHz burst (fob press, sensor, remote), page or not, so a logger's
// master.log keeps a timeline of them: {"t":"burst","node":"FA6C","mhz":915.00,"rssi":-66,"n":1}.
// The device list only holds one row per band; this is every time it went off.
static void logBursts(const Sighting* s, size_t n, uint16_t node_id) {
  if (!g_jsonOn) return;
  for (size_t i = 0; i < n; ++i) {
    if (s[i].kind != KIND_SUBGHZ) continue;
    const uint32_t khz = subGhzKhz(s[i].addr);
    if (!khz) continue;
    Out.printf("{\"t\":\"burst\",\"node\":\"%04X\",\"mhz\":%lu.%02lu,\"rssi\":%d,\"n\":%u}\n", node_id,
               (unsigned long)(khz / 1000), (unsigned long)((khz % 1000) / 10), s[i].rssi_max, s[i].hits ? s[i].hits : 1);
  }
}

// Link channel, master side. The survey: every Wi-Fi router and device the cluster heard
// on 2.4 GHz in the last 15 minutes, weighed by how much each would disturb the link
// on 1, 6 and 11 (ss_linkchan.h). The cluster's own radios aren't in the table.
static void surveyLink(uint32_t now) {
  LinkSurvey s;
  if (table) {
    table->forEach([&](const Device& d) {
      if (!kindIsWifi(d.kind) || d.channel < 1 || d.channel > 13 || now - d.last_ms > 15UL * 60 * 1000) return;
      if (d.alias_of || d.spoofed) return;   // one router's other networks share its radio; fakes aren't real radios
      ChanHeard h;
      h.channel = d.channel;
      int8_t best = -127;   // the board that hears it best lately (others may catch a weak copy next door)
      h.rssi = bestNode(d, now, 10UL * 60 * 1000, &best) >= 0 ? best : d.rssi_last;
      h.ap = d.ap_sec != 0 || d.kind == KIND_WIFI_BEACON;
      h.util = d.ap_util;
      s.add(h);
    });
  }
  lchSurvey = s;
  lchChooser.survey(s);
  lchSurveyAt = now ? now : 1;
}

// The link's loss lately, averaged over the nodes online (tenths of a percent)
static uint16_t linkLossLately(uint32_t now) {
  uint32_t sum = 0, n = 0;
  for (int i = 0; i < kMaxNodes; ++i) {
    const NodeInfo& x = nodes.at(i);
    uint16_t pm; uint32_t span;
    if (x.used && x.online && x.loss.over(now, 600000, x.frames, x.lost, pm, span)) { sum += pm; ++n; }
  }
  return n ? (uint16_t)(sum / n) : 0;
}

// Tell every node, then move ourselves a few seconds later. A node that misses it loses
// the master, looks on each channel and finds it there.
static void startLinkMove(uint8_t to, const char* why, uint32_t now) {
  if (!linkChannelValid(to) || to == homeChannel) return;
  strncpy(lchWhy, why, sizeof(lchWhy) - 1);
  lchWhy[sizeof(lchWhy) - 1] = 0;
  NodeCommand c;
  c.cmd = NC_CHANNEL;
  c.arg = to;
  for (int i = 0; i < kMaxNodes; ++i)
    if (nodes.at(i).used && nodes.at(i).online) queueCommand(i, c);
  moveTo = to;
  moveAt = now + kMasterMoveDelayMs;
  Out.printf("[link] moving the cluster from channel %u to %u (%s) in %lu s\n", homeChannel, to, why,
             (unsigned long)(kMasterMoveDelayMs / 1000));
}

// Every 10 minutes: note the link's loss on this channel (once it has been here 10
// minutes, so the window is all this channel), and in automatic mode decide. `force`
// (SURVEY NOW on the page) skips the waits and the streak.
static void linkDecide(uint32_t now, bool force) {
  if (force) surveyLink(now);
  lchDecideAt = now ? now : 1;
  const uint16_t loss = linkLossLately(now);
  if (!force && (!lchMovedAt || now - lchMovedAt >= kLchDecideMs)) lchChooser.noteLoss(homeChannel, loss);
  if (!lchAuto || moveTo) return;
  if (!force && lchMovedAt && now - lchMovedAt < kLchHoldMs) return;
  const uint8_t to = lchChooser.decide(homeChannel, loss, force);
  if (to) startLinkMove(to, "auto", now);
}

static void linkTick(uint32_t now) {
  if (moveTo && (int32_t)(now - moveAt) >= 0) applyLinkChannel(moveTo, now);
  if (!lchSurveyAt || now - lchSurveyAt >= 60000) surveyLink(now);
  if (now >= kLchFirstLookMs && (!lchDecideAt || now - lchDecideAt >= kLchDecideMs)) linkDecide(now, false);
}

static DashAlerts dashAlerts;

static void applyLinkChannel(uint8_t ch, uint32_t now) {
  const uint8_t from = homeChannel;
  homeChannel = ch;
  saveLinkChannel(ch);
  if (apActive) {   // the Wi-Fi page's access point moves too (connected phones reconnect)
    wifi_config_t ap = {};
    if (esp_wifi_get_config(WIFI_IF_AP, &ap) == ESP_OK) {
      ap.ap.channel = ch;
      esp_wifi_set_config(WIFI_IF_AP, &ap);
    }
  }
  setRadioChannel(ch);
  curChannel = ch;
  moveTo = 0;
  Out.printf("[link] now on channel %u (was %u)\n", ch, from);
  if (runRole == RUN_MASTER) {
    lchMovedAt = now ? now : 1;
    lchFrom = from;
    char t[kDashAlertText + 1];
    snprintf(t, sizeof(t), "Link moved to ch %u", ch);
    dashAlerts.note(0, CAT_NONE, t, now);
    if (g_jsonOn) Out.printf("{\"t\":\"linkch\",\"from\":%u,\"to\":%u,\"why\":\"%s\"}\n", from, ch, lchWhy);
  }
}
// Latest GPS details from each GPS node (MSG_GPS), for "gps <ID>" / the web page's GPS window
static GpsInfo gpsInfo[kMaxNodes];
static uint32_t gpsInfoMs[kMaxNodes] = {0};

// ---------------------------------------------------------------------------
// Remote SD card downloads (MSG_FILE_REQ / MSG_FILE), one at a time. The master asks a
// node for a window of chunks, passes each one to the page as base64, and asks again
// from where it got to. A lost frame only means asking again after a short wait.
static constexpr uint32_t kFileRetryMs = 350;
static constexpr uint8_t kFileTries = 40;   // ~14 s of silence: give up
static struct {
  bool on = false;
  int slot = -1;
  uint16_t id = 0;
  uint8_t req = 0, op = 0, tries = 0;
  char name[kMaxFileName + 1] = "";
  uint32_t next = 0, total = 0, winEnd = 0;   // read: bytes; list: entries
  uint32_t lastAsk = 0, started = 0;
  String list;
} xfer;

static const char* fileErrText(uint32_t e) {
  switch (e) {
    case FE_NO_CARD: return "no SD card in that node";
    case FE_NOT_FOUND: return "that file isn't on the card";
    case FE_BAD_NAME: return "bad file name";
    case FE_READ: return "the card stopped reading";
    case 99: return "cancelled";
    default: return "the node stopped answering";
  }
}

static void xferAsk(uint32_t now) {
  FileReq q;
  q.req = xfer.req; q.op = xfer.op; q.off = xfer.next; q.count = kFileWindow;
  memcpy(q.name, xfer.name, sizeof(q.name));
  xfer.winEnd = xfer.next + (uint32_t)kFileWindow * kFileChunk;
  uint8_t buf[64];
  espLink.send(nodes.at(xfer.slot).mac, MSG_FILE_REQ, myId, buf, encodeFileReq(q, buf, sizeof(buf)));
  xfer.lastAsk = now;
}

static void xferEnd(bool ok, uint32_t err) {
  if (xfer.op == FO_LIST) {
    if (ok) Out.printf("{\"t\":\"sd_ls\",\"node\":\"%04X\",\"files\":[%s],\"mounted\":true}\n", xfer.id, xfer.list.c_str());
    else Out.printf("{\"t\":\"sd_ls\",\"node\":\"%04X\",\"files\":[],\"mounted\":%s,\"err\":\"%s\"}\n", xfer.id,
                    err == FE_NO_CARD ? "false" : "true", fileErrText(err));
  } else {
    const uint32_t ms = millis() - xfer.started;
    Out.printf("{\"t\":\"rfile_end\",\"node\":\"%04X\",\"name\":\"%s\",\"ok\":%s,\"bytes\":%lu,\"ms\":%lu%s%s%s}\n", xfer.id,
               xfer.name, ok ? "true" : "false", (unsigned long)xfer.next, (unsigned long)ms,
               ok ? "" : ",\"err\":\"", ok ? "" : fileErrText(err), ok ? "" : "\"");
    Out.printf("[master] SD file %s from node %04X: %s, %lu bytes in %lu ms\n", xfer.name, xfer.id,
               ok ? "done" : fileErrText(err), (unsigned long)xfer.next, (unsigned long)ms);
  }
  xfer.on = false;
  xfer.list = "";
}

static bool xferStart(int slot, uint8_t op, const char* name, uint32_t off) {
  if (xfer.on && xfer.slot != slot) {   // the same node: the page is restarting or resuming it
    Out.printf("{\"t\":\"error\",\"msg\":\"Another SD download is running (%s from %04X). Wait for it, or cancel it.\"}\n",
               xfer.op == FO_LIST ? "file list" : xfer.name, xfer.id);
    return false;
  }
  xfer.on = true;
  xfer.slot = slot;
  xfer.id = nodes.at(slot).id;
  xfer.op = op;
  if (++xfer.req == 0) xfer.req = 1;
  xfer.tries = 0;
  xfer.next = off;
  xfer.total = 0;
  xfer.started = millis();
  xfer.list = "";
  memset(xfer.name, 0, sizeof(xfer.name));
  if (name) strncpy(xfer.name, name, kMaxFileName);
  xferAsk(millis());
  return true;
}

static void base64Out(const uint8_t* d, size_t n) {
  static const char k[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  char out[4 * ((kFileChunk + 2) / 3) + 1];
  size_t o = 0;
  for (size_t i = 0; i < n; i += 3) {
    const uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
    out[o++] = k[(v >> 18) & 63];
    out[o++] = k[(v >> 12) & 63];
    out[o++] = i + 1 < n ? k[(v >> 6) & 63] : '=';
    out[o++] = i + 2 < n ? k[v & 63] : '=';
  }
  out[o] = 0;
  Out.print(out);
}

static void xferOnChunk(int slot, const FileChunk& c, uint32_t now) {
  if (!xfer.on || slot != xfer.slot || c.req != xfer.req) return;   // stale: an old or cancelled request
  if (c.kind == FK_ERROR) { xferEnd(false, c.off); return; }
  xfer.tries = 0;
  if (xfer.op == FO_LIST && c.kind == FK_LIST) {
    if (c.off != xfer.next) return;
    xfer.total = c.total;
    uint32_t got = 0;
    for (size_t i = 0; i < c.len;) {
      const uint8_t l = c.data[i];
      if (i + 1 + l + 4 > c.len) break;
      char nm[kMaxFileName + 1];
      memcpy(nm, c.data + i + 1, l);
      nm[l] = 0;
      const uint8_t* z = c.data + i + 1 + l;
      const uint32_t size = (uint32_t)z[0] << 24 | (uint32_t)z[1] << 16 | (uint32_t)z[2] << 8 | z[3];
      if (fileNameOk(nm)) {
        char e[72];
        snprintf(e, sizeof(e), "%s{\"n\":\"%s\",\"b\":%lu}", xfer.list.length() ? "," : "", nm, (unsigned long)size);
        xfer.list += e;
      }
      i += 1 + l + 4;
      ++got;
    }
    xfer.next += got;
    if (xfer.next >= xfer.total || !got || xfer.list.length() > 12000) xferEnd(true, 0);
    else xferAsk(now);
  } else if (xfer.op == FO_READ && c.kind == FK_DATA) {
    xfer.total = c.total;
    if (c.off == xfer.next && c.len) {
      Out.printf("{\"t\":\"rfile\",\"node\":\"%04X\",\"name\":\"%s\",\"off\":%lu,\"total\":%lu,\"b64\":\"", xfer.id, xfer.name,
                 (unsigned long)c.off, (unsigned long)c.total);
      base64Out(c.data, c.len);
      Out.print("\"}\n");
      xfer.next += c.len;
    }
    if (xfer.next >= xfer.total) xferEnd(true, 0);
    else if (xfer.next >= xfer.winEnd || (c.off == xfer.next && !c.len)) xferAsk(now);
  }
}

static void xferTick(uint32_t now) {
  if (!xfer.on || (int32_t)(now - xfer.lastAsk) < (int32_t)kFileRetryMs) return;
  if (!nodes.at(xfer.slot).used || ++xfer.tries > kFileTries) { xferEnd(false, 0); return; }
  xferAsk(now);
}

static void emitGpsInfo(uint16_t id, const GpsInfo& g, uint32_t age_ms) {
  Out.printf("{\"t\":\"gps\",\"id\":\"%04X\",\"age\":%lu,\"st\":\"%s\",\"used\":%u,\"hdop\":%.1f", id,
             (unsigned long)(age_ms / 1000), gpsStateName(g.state), g.sats_used, g.hdop10 / 10.0);
  if (g.has_pos) Out.printf(",\"lat\":%.7f,\"lon\":%.7f", g.lat_e7 / 1e7, g.lon_e7 / 1e7);
  if (g.has_alt) Out.printf(",\"alt\":%d", g.alt_m);
  if (g.has_motion) Out.printf(",\"kmh\":%.1f,\"course\":%.1f", g.kmh10 / 10.0, g.course10 / 10.0);
  if (g.utc) Out.printf(",\"utc\":%lu", (unsigned long)g.utc);
  Out.print(",\"sats\":[");
  for (uint8_t i = 0; i < g.n_sat; ++i) {
    const auto& s = g.sat[i];
    Out.printf("%s[%u,%u,%u,%u,%u,%u]", i ? "," : "", s.sys, s.prn, s.elev, s.az2 * 2, s.snr, s.used ? 1 : 0);
  }
  Out.println("]}");
}
// LOCATE / stealth from a dashboard (the V8's own screen or a CYD): the same as the web
// page's IDENTIFY and SCREEN buttons, through the console command they use.
static void handleLine(String line, uint32_t now);
static void dashNodeCmd(const DashCommand& dc, uint32_t now) {
  if (runRole != RUN_MASTER || !dc.id || dc.id > 0xFFFF) return;
  char b[40];
  static const char* const kSet[4] = {"auto", "on", "off", "stealth"};
  const char* autoName = screenAutoName(dc.arg < SA_COUNT ? dc.arg : SA_NEVER);
  if (dc.id == myId) {   // the master's own screen (the V8's SETTINGS > Screen)
    if (dc.cmd == DC_NODE_SCREEN && dc.arg >= SS_ON && dc.arg <= SS_STEALTH) snprintf(b, sizeof(b), "myscreen %s", kSet[dc.arg]);
    else if (dc.cmd == DC_NODE_AUTO) snprintf(b, sizeof(b), "myautooff %s", autoName);
    else return;
  } else if (dc.cmd == DC_IDENTIFY) snprintf(b, sizeof(b), "node %04X identify", (unsigned)dc.id);
  else if (dc.cmd == DC_NODE_AUTO) snprintf(b, sizeof(b), "node %04X autooff %s", (unsigned)dc.id, autoName);
  else snprintf(b, sizeof(b), "node %04X screen %s", (unsigned)dc.id, kSet[dc.arg & 3]);
  Out.printf("[master] from a screen: %s\n", b);
  handleLine(String(b), now);
}

// The screen each dashboard node has open (DC_VIEW), so its data rides along with the dashboard.
struct DashViewState { uint8_t view; uint16_t offset; uint32_t id; };
static DashViewState dashView[kMaxNodes];

static void fillNodeRow(DashNode& r, const NodeInfo& n, uint32_t now) {
  (void)now;
  r.id = n.id;
  r.hw = n.hw;
  r.flags = (uint8_t)((n.online ? DN_ONLINE : 0) | (n.hb.cfg_version == n.cfg.cfg_version ? DN_ACK : 0) |
                      ((n.cfg.node_flags & NF_DISPLAY_OFF) ? DN_DARK : 0));
  const uint8_t set = n.screen < 0 ? SS_FOLLOW : n.screen == 1 ? SS_ON : n.screen == 0 ? SS_OFF : SS_STEALTH;
  r.scr = (uint8_t)(set | (n.screen_auto << 2));
  r.caps = n.caps;
  r.chans = channelCount(n.cfg.channel_mask);
  r.duty = n.cfg.ble_duty_pct;
  r.link = n.link_rssi;
  const uint32_t tot = n.frames + n.lost;
  const uint32_t loss = tot ? n.lost * 1000 / tot : 0;
  r.loss_pct = (uint8_t)(loss > 255 ? 255 : loss);
  r.batt = n.hb.batt_pct;
  r.gps = n.hb.gps;
  r.sats = n.hb.gps_sats;
  r.reset = n.hb.reset;
  r.heap_kb = n.hb.heap_kb;
  r.losses = n.hb.losses;
  r.up_s = n.hb.uptime_s;
  snprintf(r.label, sizeof(r.label), "%s", n.label);
}

// The open dashboard screen's data (MSG_DASH_VIEW payload). For a node's screen, or the
// master's own (Marauder V8).
static size_t buildView(const DashViewState& v, uint8_t* buf, size_t cap, uint32_t now) {
  size_t len = 0;
  if (v.view == DV_DEVICES) {
    DashDevices dv;
    buildDeviceView(*table, now, userCats, v.offset, dv);
    len = encodeDashDevices(dv, buf, cap);
  } else if (v.view == DV_DETAIL) {
    DashDetail dd;
    buildDetail(*table, v.id, now, dd);
    if (dd.found && askLast.state != AS_NONE && !memcmp(dd.addr, askLast.addr, 6)) {   // its ASK
      dd.ask = askLast.state;
      memcpy(dd.ask_maker, askLast.maker, sizeof(dd.ask_maker));
      memcpy(dd.ask_model, askLast.model, sizeof(dd.ask_model));
      memcpy(dd.ask_fw, askLast.fw, sizeof(dd.ask_fw));
      dd.ask_batt = askLast.batt;
      dd.ask_svcs = askLast.svcs;
    }
    len = encodeDashDetail(dd, buf, cap);
  } else if (v.view == DV_EVENTS) {
    DashEvents ev;
    dashAlerts.page(v.offset, now, ev);
    len = encodeDashEvents(ev, buf, cap);
  } else if (v.view == DV_NODES) {
    // This master first, then every node it knows (online or not)
    DashNode all[kMaxNodes + 1];
    uint8_t total = 0;
    DashNode& me = all[total++];
    me.id = myId;
    me.hw = SS_HW_TYPE;
    me.flags = DN_ONLINE | DN_MASTER | DN_ACK;
    me.caps = CAP_WIFI24 | CAP_BLE;
#if SOC_WIFI_SUPPORT_5G
    me.caps |= CAP_WIFI5;
#endif
    me.duty = localScan ? cfg.ble_duty_pct : 0;
    me.chans = localScan ? 1 : 0;
    me.link = 0;
    me.batt = battPct;
    me.gps = gpsState(now);
    me.reset = bootWhy;
    me.heap_kb = (uint16_t)(ESP.getFreeHeap() / 1024);
    me.up_s = now / 1000;
    memcpy(me.label, myLabel, sizeof(me.label) < sizeof(myLabel) ? sizeof(me.label) : sizeof(myLabel));
    me.label[sizeof(me.label) - 1] = 0;
    for (int i = 0; i < kMaxNodes && total < kMaxNodes + 1; ++i)
      if (nodes.at(i).used) fillNodeRow(all[total++], nodes.at(i), now);
    DashNodes dn;
    dn.total = total;
    dn.offset = (uint8_t)(v.offset < total ? v.offset : 0);
    for (uint8_t i = dn.offset; i < total && dn.n < kDashNodes; ++i) dn.nodes[dn.n++] = all[i];
    len = encodeDashNodes(dn, buf, cap);
  }
  return len;
}
static void sendView(int slot, uint32_t now) {
  const NodeInfo& n = nodes.at(slot);
  uint8_t buf[kMaxPayload];
  const size_t len = buildView(dashView[slot], buf, sizeof(buf), now);
  if (len) espLink.send(n.mac, MSG_DASH_VIEW, myId, buf, len);
}
// Every detection-log record goes to the dashboard nodes too, for their SD cards.
#ifdef SS_V8
static void v8Report();
static void v8Record(const LogRec& r);
static inline void v8Lock();
static inline void v8Unlock();
#endif
static void sendLogRecord(const LogRec& r) {
#ifdef SS_V8
  v8Record(r);   // the master's own card (written by the screen task)
#endif
  uint8_t buf[80];
  const size_t len = encodeLogRec(r, buf, sizeof(buf));
  if (!len) return;
  for (int i = 0; i < kMaxNodes; ++i) {
    const NodeInfo& n = nodes.at(i);
    if (n.used && n.online && (n.caps & CAP_DASH)) espLink.send(n.mac, MSG_LOG, myId, buf, len);
  }
}

// Dashboard nodes (CYD) get the summary right after each CONFIG, which they're
// listening for anyway. They check in every second, so it's about 1 Hz.
// Nodes that only want the alerts (HBW_ALERTS in their heartbeat: the T-Embed's ALERTS
// page) get the same summary plus the recent events, at their own report rate.
static void sendDash(int slot) {
  const NodeInfo& n = nodes.at(slot);
  const bool alertsOnly = !(n.caps & CAP_DASH) && (n.hb.wants & HBW_ALERTS);
  if (!table || (!(n.caps & CAP_DASH) && !alertsOnly)) return;
  if (alertsOnly) dashView[slot] = DashViewState{DV_EVENTS, 0, 0};
  const uint32_t now = millis();
  Dash d;
  buildDash(*table, now, userCats, d);
  d.deploy = follow.deployment();
  d.nodes_online = nodes.onlineCount();
  for (int i = 0; i < kMaxNodes; ++i) if (nodes.at(i).used) ++d.nodes_total;
  dashAlerts.fill(d.alert, now);
  uint8_t buf[kMaxPayload];
  espLink.send(n.mac, MSG_DASH, myId, buf, encodeDash(d, buf, sizeof(buf)));
  sendView(slot, now);
}

static void setDeployment(uint8_t m) {
  follow.setDeployment(m);
  prefs.putUChar("deploy", m);
  Out.printf("[%s] deployment: %s\n", runRoleName(runRole), deploymentName(m));
}

static void sendConfig(int slot) {
  uint8_t buf[kMaxConfigSize];
  const NodeInfo& n = nodes.at(slot);
  // The node's name rides inside every CONFIG (the keep-alive the node must keep
  // hearing anyway), so it can't get lost on its own.
  Config c = n.cfg;
  memcpy(c.label, n.label, sizeof(c.label));
  espLink.send(n.mac, MSG_CONFIG, myId, buf, encodeConfig(c, buf, sizeof(buf)));
  sendPending(slot);
  sendDash(slot);
}

// What you set for a node on the master, kept by node id: job, screen, name.
// Kept per node on the master. Grows at the end; an older, shorter record still loads.
struct NodePrefs {
  uint8_t force_role; int8_t screen; char label[kMaxLabel + 1];
  uint8_t lora_mode; uint8_t lora_slot;   // added Nov 2026
  int8_t link_mode;                       // added Nov 2026
  uint8_t screen_auto;                    // added Dec 2026 (2.2.1)
};
constexpr size_t kNodePrefsV1 = offsetof(NodePrefs, lora_mode);
constexpr size_t kNodePrefsV2 = offsetof(NodePrefs, link_mode);
constexpr size_t kNodePrefsV3 = offsetof(NodePrefs, screen_auto);
static void nodePrefsKey(uint16_t id, char* key) { snprintf(key, 12, "nd_%04X", id); }
static void loadNodePrefs(int slot) {
  NodeInfo& n = nodes.at(slot);
  char key[12];
  nodePrefsKey(n.id, key);
  NodePrefs p;
  memset(&p, 0, sizeof(p));
  p.link_mode = -1;
  const size_t len = prefs.isKey(key) ? prefs.getBytesLength(key) : 0;
  if ((len == sizeof(p) || len == kNodePrefsV1 || len == kNodePrefsV2 || len == kNodePrefsV3) && prefs.getBytes(key, &p, len) == len) {
    n.force_role = p.force_role;
    n.screen = p.screen;
    memcpy(n.label, p.label, sizeof(n.label));
    n.label[kMaxLabel] = '\0';
    n.lora_mode = p.lora_mode < LM_COUNT ? p.lora_mode : LM_AUTO;
    n.lora_slot = p.lora_slot;
    n.link_mode = p.link_mode >= -1 && p.link_mode <= 2 ? p.link_mode : -1;
    n.screen_auto = p.screen_auto < SA_COUNT ? p.screen_auto : SA_NEVER;
    if (n.screen < -1 || n.screen > 2) n.screen = -1;
  }
}
static void saveNodePrefs(int slot) {
  const NodeInfo& n = nodes.at(slot);
  char key[12];
  nodePrefsKey(n.id, key);
  NodePrefs p;
  p.force_role = n.force_role;
  p.screen = n.screen;
  memcpy(p.label, n.label, sizeof(p.label));
  p.lora_mode = n.lora_mode;
  p.lora_slot = n.lora_slot;
  p.link_mode = n.link_mode;
  p.screen_auto = n.screen_auto;
  prefs.putBytes(key, &p, sizeof(p));
}

static void sendWelcome(int slot, uint32_t now) {
  const NodeInfo& n = nodes.at(slot);
  Welcome w;
  memcpy(w.core_mac, myMac, 6);
  w.node_index = (uint8_t)slot;
  w.core_ms = now;
  uint8_t buf[32];
  w.auth = espLink.authTag(buf, welcomeAuthInput(w, n.mac, buf, sizeof(buf)));
  // Broadcast, signed for this node only: it can't decrypt us until it has added us.
  // Normal and Long Range in turns: a node out at the edge only hears the LR one, and it
  // keeps calling until a WELCOME gets through.
  static bool lr = false;
  lr = espLink.lrCapable() && !lr;
  espLink.setBroadcastLongRange(lr);
  espLink.send(nullptr, MSG_WELCOME, myId, buf, encodeWelcome(w, buf, sizeof(buf)));
}

static void reassign() {
  nodes.assign(userCats, assignMode);
  for (int i = 0; i < kMaxNodes; ++i)
    if (nodes.at(i).used) {
      const NodeInfo& n = nodes.at(i);
      const bool on = n.screen < 0 ? nodeScreens : n.screen == 1;  // per-node setting wins (2 = stealth)
      const bool stealth = n.screen == 2;
      // The link: the node's own LINK setting, or else the master's Long Range switch and speed
      // Before its first heartbeat we don't know yet: assume it can (every current board
      // can), so a node that only reaches us over LR gets its orders; a heartbeat saying
      // otherwise reassigns it.
      const bool canLr = espLink.lrCapable() && (n.hb.uptime_s == 0 || (n.hb.link & HL_LR_CAPABLE));
      const bool lr = canLr && (n.link_mode < 0 ? linkLr : n.link_mode > 0);
      const bool fast = n.link_mode == 1 ? false : n.link_mode == 2 ? true : espLink.lrFast();
      nodes.at(i).cfg.node_flags = (on ? 0 : NF_DISPLAY_OFF) | (stealth ? NF_STEALTH : 0) | (lr ? NF_LONG_RANGE : 0) |
                                   (lr && fast ? NF_LR_FAST : 0) | (g_probesOn ? NF_PROBES : 0);
      nodes.at(i).cfg.screen_auto = n.screen_auto;
      nodes.at(i).cfg.alert_wake = alertWake;
      nodes.at(i).cfg.lora_mode = n.lora_mode;
      nodes.at(i).cfg.lora_slot = n.lora_slot;
      espLink.setPeerLongRange(n.mac, lr, n.link_mode > 0 ? (int8_t)(fast ? 1 : 0) : (int8_t)-1);
    }
  for (int i = 0; i < kMaxNodes; ++i)
    if (nodes.at(i).used && nodes.at(i).online) sendConfig(i);
  needAssign = false;
}

static void masterHandlePacket(const RxPacket& p, uint32_t now) {
  Header h;
  const uint8_t* pl;
  size_t n;
  if (!decodeFrame(p.data, p.len, h, &pl, &n)) { ++badFrames; return; }
  if (h.type == MSG_PAIR_REQ || h.type == MSG_PAIR_OFFER || h.type == MSG_PAIR_KEY) { masterPair.handle(p, h, pl, n, now); return; }

  if (h.type == MSG_HELLO) {
    Hello hello;
    if (!decodeHello(pl, n, hello) || memcmp(hello.mac, p.src, 6) != 0) { ++badFrames; return; }
    if (espLink.hasKey()) {
      uint8_t buf[32];
      if (hello.auth != espLink.authTag(buf, helloAuthInput(hello, buf, sizeof(buf)))) { ++badAuth; return; }
    }
    bool fresh = false;
    const int slot = nodes.add(hello, now, &fresh);
    if (slot < 0) return;
    masterPair.joined(hello.mac);
    nodes.at(slot).link_rssi = p.rssi;
    if (fresh) loadNodePrefs(slot);
    pendingUntil[slot] = 0;  // it restarted (or re-paired): old commands are done
    table->addClusterMac(hello.mac);
    espLink.addPeer(hello.mac);
    sendWelcome(slot, now);
    if (fresh) needAssign = true;
    else sendConfig(slot);
    if (fresh) {
      char t[kDashAlertText + 1];
      snprintf(t, sizeof(t), "Node %04X joined", nodes.at(slot).id);
      dashAlerts.note(0, CAT_NONE, t, now);
      dashView[slot] = DashViewState{DV_NONE, 0, 0};
    }
    if (g_jsonOn) {
      Out.printf("{\"t\":\"node\",\"event\":\"%s\",\"slot\":%d,\"id\":\"%04X\",\"hw\":%u,\"caps\":%u}\n",
                    fresh ? "joined" : "hello", slot, nodes.at(slot).id, hello.hw, hello.caps);
    }
    return;
  }

  // Everything else must come from a paired, online node.
  int slot = nodes.touch(p.src, now, p.rssi);
  if (slot < 0) {
    // A node this master knows, that it had marked offline, is still talking to it
    // (its frames are encrypted with the cluster key, so it's the real one). Take it
    // straight back and refresh it, instead of ignoring it until it gives up on us
    // (20 s) and starts saying hello again.
    const int known = nodes.find(p.src);
    if (known < 0 || !nodes.at(known).used || nodes.at(known).online || !espLink.hasKey()) return;
    if (h.type != MSG_HEARTBEAT && h.type != MSG_SIGHTINGS && h.type != MSG_NAME && h.type != MSG_EVENT) return;
    Hello again;
    memcpy(again.mac, p.src, 6);
    again.hw = nodes.at(known).hw;
    again.caps = nodes.at(known).caps;
    again.fw_version = nodes.at(known).fw;
    bool fresh = false;
    slot = nodes.add(again, now, &fresh);
    if (slot < 0) return;
    nodes.at(slot).link_rssi = p.rssi;
    ++readmits;
    Out.printf("[master] node %04X is back (heard it after marking it offline), re-admitted\n", nodes.at(slot).id);
    if (g_jsonOn) Out.printf("{\"t\":\"node\",\"event\":\"hello\",\"slot\":%d,\"id\":\"%04X\",\"hw\":%u,\"caps\":%u}\n",
                             slot, nodes.at(slot).id, again.hw, again.caps);
    sendWelcome(slot, now);
    needAssign = true;
  }
  nodes.noteSeq(slot, h.seq, h.retry);

  switch (h.type) {
    case MSG_HEARTBEAT: {
      Heartbeat hb;
      if (!decodeHeartbeat(pl, n, hb)) { ++badFrames; return; }
      {
        // GPS locked / lost its fix: tell the page and the dashboards. A fix that comes and
        // goes (indoors, at the edge of the sky) is reported once: "lost" only after 60 s
        // without one, "lock" only when it had been reported lost.
        static bool gpsShown[kMaxNodes] = {};
        static uint32_t gpsOffSince[kMaxNodes] = {};
        const bool lockedNow = hb.gps >= GPS_FIX_2D;
        const char* ev = nullptr;
        if (lockedNow) {
          gpsOffSince[slot] = 0;
          if (!gpsShown[slot]) { gpsShown[slot] = true; ev = "gps_lock"; }
        } else if (gpsShown[slot] && hb.gps) {
          if (!gpsOffSince[slot]) gpsOffSince[slot] = now | 1;
          else if (now - gpsOffSince[slot] >= 60000) { gpsShown[slot] = false; gpsOffSince[slot] = 0; ev = "gps_lost"; }
        }
        if (ev) {
          char t[kDashAlertText + 1];
          if (lockedNow) snprintf(t, sizeof(t), "GPS lock: node %04X, %u sats", nodes.at(slot).id, hb.gps_sats);
          else snprintf(t, sizeof(t), "GPS lost its fix: node %04X", nodes.at(slot).id);
          dashAlerts.note(0, CAT_NONE, t, now);
          if (g_jsonOn)
            Out.printf("{\"t\":\"node\",\"event\":\"%s\",\"id\":\"%04X\",\"sats\":%u}\n", ev, nodes.at(slot).id, hb.gps_sats);
        }
      }
      // First heartbeat (we'd assumed it can do LR) or its LR ability changed: redo its link
      if (nodes.at(slot).hb.uptime_s == 0 || ((nodes.at(slot).hb.link ^ hb.link) & HL_LR_CAPABLE)) needAssign = true;
      nodes.at(slot).hb = hb;
      if (hb.has_pos) logger::setPosition(hb.lat_e7, hb.lon_e7, now);
      if (hb.utc) logger::setClock(hb.utc, now);
      // Every heartbeat gets the current CONFIG back: it is the node's keep-alive,
      // and it repairs a CONFIG the node missed while it was off channel.
      sendConfig(slot);
      break;
    }
    case MSG_GPS: {
      if (!decodeGpsInfo(pl, n, gpsInfo[slot])) { ++badFrames; return; }
      gpsInfoMs[slot] = now;
      break;
    }
    case MSG_FILE: {
      FileChunk c;
      if (!decodeFileChunk(pl, n, c)) { ++badFrames; return; }
      xferOnChunk(slot, c, now);
      break;
    }
    case MSG_SIGHTINGS: {
      Sighting s[kMaxSightingsPerFrame];
      size_t count = 0;
      if (!decodeSightings(pl, n, s, kMaxSightingsPerFrame, &count)) { ++badFrames; return; }
      if (overBudget()) {   // a flood (or the first minutes after a start): keep up with the nodes
        ++shedFrames;
        count = keepImportant(s, count);
      }
      ingestSightings(*table, (uint8_t)slot, s, count, now);
      logBursts(s, count, nodes.at(slot).id);
      break;
    }
    case MSG_NAME: {
      Name nm;
      if (!decodeName(pl, n, nm)) { ++badFrames; return; }
      applyName(*table, nm, now);
      break;
    }
    case MSG_EVENT: {
      Event ev;
      if (!decodeEvent(pl, n, ev)) { ++badFrames; return; }
      emitEvent(ev, slot);
      break;
    }
    case MSG_DASH_CMD: {
      // A tap on a dashboard node: same as doing it on the web page.
      DashCommand dc;
      if (!decodeDashCommand(pl, n, dc) || !(nodes.at(slot).caps & CAP_DASH)) { ++badFrames; return; }
      if (dc.cmd == DC_TOGGLE_CAT && dc.arg > 0 && dc.arg < CAT_COUNT) {
        setCats(userCats ^ catBit(dc.arg));
        Out.printf("[master] node %04X turned %s %s\n", nodes.at(slot).id, categoryLabel(dc.arg),
                   (userCats & catBit(dc.arg)) ? "on" : "off");
      } else if (dc.cmd == DC_DEPLOY && dc.arg <= DEPLOY_PORTABLE) {
        setDeployment(dc.arg);
      } else if (dc.cmd == DC_IDENTIFY || dc.cmd == DC_NODE_SCREEN || dc.cmd == DC_NODE_AUTO) {
        dashNodeCmd(dc, now);
      } else if (dc.cmd == DC_RING && dc.id) {
        handleLine(String("ring ") + String((unsigned long)dc.id), now);   // as from the web page
      } else if (dc.cmd == DC_ASK && dc.id) {
        handleLine(String("ask ") + String((unsigned long)dc.id), now);
      } else if (dc.cmd == DC_VIEW) {
        dashView[slot] = DashViewState{dc.arg, dc.offset, dc.id};
      }
      sendConfig(slot);  // show the change right away
      break;
    }
    default:
      break;
  }
}

// ---------------------------------------------------------------------------
// Reporting what this board heard

static void flushReports(uint32_t now) {
  Sighting out[kMaxSightingsPerFrame];
  Event ev;
  bool fire;
  portENTER_CRITICAL(&floodMux);
  fire = flood.poll(ev, now);
  portEXIT_CRITICAL(&floodMux);
#ifdef SS_SUBGHZ
  if (!fire) fire = subghz::pollEvent(ev);
#endif
#ifdef SS_GPS
  if (!fire && gpsEventReady) { ev = gpsEvent; gpsEventReady = false; fire = true; }
#endif
  if (hasTable()) {
    // Straight into the local table (master: as slot 0).
    const uint8_t slot = runRole == RUN_MASTER ? kLocalSlot : 0;
    while (batch.size()) {
      const size_t n = batch.take(out, kMaxSightingsPerFrame, now);
      const size_t k = runRole == RUN_MASTER && overBudget() ? keepImportant(out, n) : n;   // a flood: the nodes come first
      ingestSightings(*table, slot, out, k, now);
      logBursts(out, k, myId);
    }
    for (uint8_t i = 0; i < nPendingNames; ++i) applyName(*table, pendingNames[i], now);
    if (fire) emitEvent(ev, runRole == RUN_MASTER ? kLocalSlot : -1);
  } else {
    uint8_t buf[kMaxPayload];
    while (batch.size()) {
      const size_t n = batch.take(out, kMaxSightingsPerFrame, now);
      espLink.send(coreMac, MSG_SIGHTINGS, myId, buf, encodeSightings(out, n, buf, sizeof(buf)));
      sightingsSent += n;
    }
    for (uint8_t i = 0; i < nPendingNames; ++i)
      espLink.send(coreMac, MSG_NAME, myId, buf, encodeName(pendingNames[i], buf, sizeof(buf)));
    if (fire) espLink.send(coreMac, MSG_EVENT, myId, buf, encodeEvent(ev, buf, sizeof(buf)));
  }
  nPendingNames = 0;
}

// ---------------------------------------------------------------------------
// Status (one JSON line per second). Common head, then role-specific fields.

static void emitStatus(uint32_t now) {
  if (!g_jsonOn) return;
  if (hasTable()) droppedShown += batch.takeDropped();  // a node reports drops in its heartbeat
  Out.printf("{\"t\":\"status\",\"role\":\"%s\",\"setup\":%s,\"fw\":%u,\"hw\":%u,\"mac\":",
                runRoleName(runRole), setupDone ? "true" : "false", SS_FW_VERSION, (unsigned)SS_HW_TYPE);
  jsonMac(myMac);
  Out.printf(",\"rel\":\"%s\",\"bld\":%lu", SS_RELEASE, (unsigned long)ssBuildStamp);   // which build this is
  if (shedFrames || shedSightings) Out.printf(",\"shed\":%lu,\"shedn\":%lu", (unsigned long)shedFrames, (unsigned long)shedSightings);
  if (runRole == RUN_MASTER) {
    Out.printf(",\"rxt\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu]", (unsigned long)(rxUs[RXC_POLL] / 1000), (unsigned long)(rxUs[RXC_HB] / 1000),
               (unsigned long)(rxUs[RXC_SIGHT] / 1000), (unsigned long)(rxUs[RXC_OTHER] / 1000), (unsigned long)rxN[RXC_HB],
               (unsigned long)rxN[RXC_SIGHT], (unsigned long)rxN[RXC_OTHER], (unsigned long)rxOverBudget);
    for (auto& x : rxUs) x = 0;
    for (auto& x : rxN) x = 0;
    rxOverBudget = 0;
  }
  Out.printf(",\"lch\":%u,\"lchm\":\"%s\"", homeChannel, lchAuto ? "auto" : "fixed");   // link channel
  if (runRole == RUN_MASTER) {
    const float* avg = lchChooser.avgCost();   // what decisions use: about an hour's average
    Out.printf(",\"lchc\":[%u,%u,%u],\"lchr\":[%u,%u,%u],\"lchn\":%u", (unsigned)(avg[0] + 0.5f), (unsigned)(avg[1] + 0.5f),
               (unsigned)(avg[2] + 0.5f), (unsigned)(lchSurvey.cost[0] + 0.5f), (unsigned)(lchSurvey.cost[1] + 0.5f),
               (unsigned)(lchSurvey.cost[2] + 0.5f), lchSurvey.heard);
    Out.printf(",\"lchl\":[%d,%d,%d]", lchChooser.measuredLoss(1), lchChooser.measuredLoss(6), lchChooser.measuredLoss(11));
    if (lchChooser.streakChannel()) Out.printf(",\"lchs\":[%u,%u,%u]", lchChooser.streakChannel(), lchChooser.streak(), LinkChooser::kStreak);
    if (lchChooser.vetoed()) Out.printf(",\"lchv\":%u", lchChooser.vetoed());
    if (moveTo) Out.printf(",\"lchto\":%u", moveTo);
    if (lchMovedAt) Out.printf(",\"lchmv\":%lu,\"lchfrom\":%u,\"lchwhy\":\"%s\"", (unsigned long)((now - lchMovedAt) / 1000), lchFrom, lchWhy);
    if (lchAuto) {
      const uint32_t next = now < kLchFirstLookMs ? kLchFirstLookMs - now
                            : (lchDecideAt ? (now - lchDecideAt < kLchDecideMs ? kLchDecideMs - (now - lchDecideAt) : 0) : 0);
      Out.printf(",\"lchnext\":%lu", (unsigned long)(next / 1000));
    }
  }
  Out.printf(",\"ascan\":%s", activeScan ? "true" : "false");
  Out.printf(",\"rst\":\"%s\",\"heap\":%lu,\"heapmin\":%lu,\"losses\":%u", resetWhyName(bootWhy),
             (unsigned long)(ESP.getFreeHeap() / 1024), (unsigned long)(ESP.getMinFreeHeap() / 1024), linkLosses);
  if (quietChecks) Out.printf(",\"quiet\":[%lu,%lu]", (unsigned long)quietChecks, (unsigned long)quietSaves);   // node: quiet spells, saved
  if (beatMaxMs) Out.printf(",\"beat_ms\":[%lu,%lu]", (unsigned long)beatLastMs, (unsigned long)beatMaxMs);   // node: master's answer time, last / most
  Out.printf(",\"heap_big\":%lu,\"psram\":%lu,\"psram_free\":%lu", (unsigned long)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned long)(psramTotal() / 1024), (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
  Out.printf(",\"ble_blocks\":%lu", (unsigned long)bleBlocks);
  if (zb::ready())
    Out.printf(",\"zb\":{\"blocks\":%lu,\"frames\":%lu,\"reported\":%lu,\"dropped\":%lu,\"ch\":%u}",
               (unsigned long)zbBlocks, (unsigned long)zb::frames(), (unsigned long)zb::reported(),
               (unsigned long)zb::dropped(), zb::channel());
  if (bleMin.valid)   // the last full minute: % of it the scan ran, adverts, starts/stops, stops to talk to the master, ends on its own
    Out.printf(",\"ble_min\":{\"on\":%u,\"adv\":%lu,\"starts\":%lu,\"stops\":%lu,\"talk\":%lu,\"ends\":%lu}", bleMin.on_pct,
               (unsigned long)bleMin.adv, (unsigned long)bleMin.starts, (unsigned long)bleMin.stops,
               (unsigned long)bleMin.talk, (unsigned long)bleMin.ends);
  Out.printf(",\"tx_wait_max\":%lu", (unsigned long)txWaitMax);
  Out.printf(",\"ble_restarts\":%lu,\"usb_kicks\":%lu,\"usb_resets\":%lu", (unsigned long)bleRestarts,
             (unsigned long)usbKicks, (unsigned long)usbResets);
#ifdef SS_GPS
  Out.printf(",\"gps\":{\"st\":\"%s\",\"sats\":%u}", gpsStateName(gpsState(now)), gps.sats());
#endif
  if (battPct != 255) Out.printf(",\"batt\":%u", battPct);
#ifdef SS_V8
  if (battPct != 255) Out.printf(",\"batt_mv\":%u,\"batt_rate\":%d", v8::batteryMv(), (int)v8::batteryRate());   // rate: x0.208 %/h
#endif
#ifdef SS_V8
  cyd::describe(Out);   // screen and SD card
  Out.printf(",\"v8\":{\"gauge\":\"%s\",\"mv\":%u", v8::gaugeName(), v8::batteryMv());
#ifdef SS_GPS
  Out.printf(",\"gps_baud\":%lu,\"gps_nmea\":%lu", (unsigned long)gpsBaud(), (unsigned long)gps.sentences());
#endif
  Out.print("}");
#endif
#ifdef SS_LORA
  {
    const lora::Stats ls = lora::stats();
    Out.printf(",\"lora\":{\"ok\":%s,\"on\":", lora::ready() ? "true" : "false");
    jsonStr(ls.listening);
    Out.printf(",\"pk\":%lu,\"mesh\":%lu,\"read\":%lu,\"wan\":%lu,\"mc\":%lu,\"mca\":%lu,\"other\":%lu,\"crc\":%lu", (unsigned long)ls.packets,
               (unsigned long)ls.meshtastic, (unsigned long)ls.mesh_read, (unsigned long)ls.lorawan, (unsigned long)ls.meshcore,
               (unsigned long)ls.mc_adverts, (unsigned long)ls.other, (unsigned long)ls.crc_errors);
    Out.printf(",\"mode\":\"%s\",\"mslot\":%u,\"mhz\":%.4f,\"slot\":%u}", loraModeName(lora::mode()), lora::slot(), ls.mhz, ls.slot);
  }
#endif
  Out.printf(",\"id\":\"%04X\",\"key\":%s,\"ms\":%lu,\"cats\":%lu,\"ch\":%u,\"channels\":%u,\"ble_duty\":%u,"
                "\"wifi_frames\":%lu,\"ble_adv\":%lu,\"drops\":%lu",
                myId, espLink.hasKey() || clusterKey.length() ? "true" : "false", (unsigned long)now,
                (unsigned long)(hasTable() ? userCats : catMask), curChannel, channelCount(cfg.channel_mask), cfg.ble_duty_pct,
                (unsigned long)wifiFrames, (unsigned long)bleAdvs, (unsigned long)(queueDrops + droppedShown));

  if (runRole != RUN_NODE) {
    Out.print(",\"ap\":{\"on\":");
    Out.print(apActive ? "true" : "false");
    Out.print(",\"name\":");
    jsonStr(apName.c_str());
    Out.printf(",\"open\":%s,\"clients\":%u,\"viewers\":%u}", apPass.length() ? "false" : "true",
               portal::stationCount(), portal::viewerCount());
  }
  if (hasTable()) Out.printf(",\"deploy\":\"%s\",\"place\":%u", deploymentName(follow.deployment()), follow.place());
  if (runRole != RUN_NODE && myLabel[0]) { Out.print(",\"label\":"); jsonStr(myLabel); }
  if (runRole == RUN_NODE) {
    if (runRole == RUN_NODE) { Out.print(",\"label\":"); jsonStr(nodeLabel); }
    Out.printf(",\"unpaired\":%s", unpaired ? "true" : "false");
    if (unpaired) nodePair.status(Out, now);
  Out.printf(",\"paired\":%s,\"slot\":%d,\"pinned\":%s,\"scan\":\"%s\",\"cfg\":%u,\"core\":",
                  paired ? "true" : "false", paired ? (int)nodeSlot : -1, corePinned ? "true" : "false",
                  roleName(cfg.role), cfg.cfg_version);
    if (paired) jsonMac(coreMac); else Out.print("null");
    Out.printf(",\"send_fail\":%lu}\n", (unsigned long)espLink.sendFailures());
    return;
  }

  if (runRole == RUN_MASTER) {
    Out.printf(",\"mode\":\"%s\",\"local\":%s,\"cfg\":%u,\"nodes\":[", assignMode == ASSIGN_MIRROR ? "mirror" : "split",
                  localScan ? "true" : "false", nodes.cfgVersion());
    bool first = true;
    for (int i = 0; i < kMaxNodes; ++i) {
      const NodeInfo& n = nodes.at(i);
      if (!n.used) continue;
      Out.printf("%s{\"slot\":%d,\"id\":\"%04X\",\"mac\":", first ? "" : ",", i, n.id);
      jsonMac(n.mac);
      Out.printf(",\"online\":%s,\"role\":\"%s\",\"cfg\":%u,\"ack\":%s,\"ch\":%u,\"link\":%d,\"lost\":%lu,"
                    "\"frames\":%lu,\"dropped\":%u,\"up\":%lu,\"wifi\":%lu,\"ble\":%lu",
                    n.online ? "true" : "false", roleName(n.cfg.role), n.cfg.cfg_version,
                    n.hb.cfg_version == n.cfg.cfg_version ? "true" : "false", n.hb.channel, n.link_rssi,
                    (unsigned long)n.lost, (unsigned long)n.frames, n.hb.dropped, (unsigned long)n.hb.uptime_s,
                    (unsigned long)n.hb.wifi_frames, (unsigned long)n.hb.ble_adv);
      // What the NODES panel shows: board type, radios, its current job, battery, last heard
      Out.printf(",\"hw\":%u,\"caps\":%u,\"fw\":%u,\"chans\":%u,\"duty\":%u,\"batt\":%u,\"age\":%lu",
                 n.hw, n.caps, n.fw, channelCount(n.cfg.channel_mask), n.cfg.ble_duty_pct, n.hb.batt_pct,
                 (unsigned long)((now - n.last_ms) / 1000));
      Out.printf(",\"gps\":\"%s\",\"sats\":%u", gpsStateName(n.hb.gps), n.hb.gps_sats);
      if (n.hb.heap_kb)
        Out.printf(",\"rst\":\"%s\",\"heap\":%u,\"heapmin\":%u,\"losses\":%u", resetWhyName(n.hb.reset), n.hb.heap_kb,
                   n.hb.heap_min_kb, n.hb.losses);
      if (n.hb.sd) Out.printf(",\"sd\":\"%s\"", sdStateName(n.hb.sd));
      Out.printf(",\"lr\":%u", n.hb.link);
      Out.printf(",\"txw\":%u,\"stk\":%u", n.hb.tx_wait_ms, n.hb.stuck_ms);   // driver: longest wait, last stuck
      if (n.hb.release)
        Out.printf(",\"rel\":\"%u.%u.%u\",\"bld\":%lu", n.hb.release >> 10, (n.hb.release >> 5) & 31, n.hb.release & 31,
                   (unsigned long)n.hb.build);
      {  // recent link loss, tenths of a percent, and the seconds of history behind each
        uint16_t pm; uint32_t span;
        if (n.loss.over(now, 600000, n.frames, n.lost, pm, span))
          Out.printf(",\"l10\":%u,\"l10s\":%lu", pm, (unsigned long)(span / 1000));
        if (n.loss.over(now, 3600000, n.frames, n.lost, pm, span))
          Out.printf(",\"l60\":%u,\"l60s\":%lu", pm, (unsigned long)(span / 1000));
      }
      Out.printf(",\"force\":\"%s\",\"screen\":%d,\"autooff\":\"%s\"", roleName(n.force_role), n.screen, screenAutoName(n.screen_auto));
      Out.printf(",\"lmd\":\"%s\"", n.link_mode == 0 ? "normal" : n.link_mode == 1 ? "lr250" : n.link_mode == 2 ? "lr500" : "auto");
      if (n.caps & CAP_LORA_915) Out.printf(",\"lmode\":\"%s\",\"lslot\":%u", loraModeName(n.lora_mode), n.lora_slot);
      Out.print(",\"label\":");
      jsonStr(n.label);
      Out.print("}");
      first = false;
    }
    Out.printf("],\"wake\":\"%s\"", alertWake == AW_ALL ? "all" : alertWake == AW_NONE ? "none" : "critical");
#ifdef SS_CYD
    Out.printf(",\"myscr\":\"%s\",\"myauto\":\"%s\"", myScreen == SS_OFF ? "off" : myScreen == SS_STEALTH ? "stealth" : "on", screenAutoName(myAuto));
#endif
    Out.printf(",\"screens\":%s,\"lr\":{\"on\":%s,\"ok\":%s,\"rate\":%u}", nodeScreens ? "true" : "false", linkLr ? "true" : "false",
               espLink.lrCapable() ? "true" : "false", espLink.lrFast() ? 500u : 250u);
    masterPair.status(Out, now);
    Out.printf(",\"rx_dropped\":%lu,\"bad_auth\":%lu,\"bad_frames\":%lu,\"readmits\":%lu,\"loop_max\":%lu,\"slow\":%lu",
               (unsigned long)espLink.rxDropped(), (unsigned long)badAuth, (unsigned long)badFrames, (unsigned long)readmits,
               (unsigned long)loopMaxMs, (unsigned long)slowPasses);
    Out.print(",\"slowby\":{");
    for (uint8_t i = 0; i < LP_COUNT; ++i) Out.printf("%s\"%s\":%lu", i ? "," : "", kPhaseNames[i], (unsigned long)slowBy[i]);
    Out.printf("},\"heaplow\":{\"kb\":%lu,\"ago\":%lu,\"in\":\"%s\"}", (unsigned long)heapLowKb,
               (unsigned long)((millis() - heapLowAt) / 1000), heapLowPhase < LP_COUNT ? kPhaseNames[heapLowPhase] : "-");
    if (allocFails)
      Out.printf(",\"allocfail\":{\"n\":%lu,\"size\":%lu,\"caps\":%lu,\"fn\":\"%s\"}", (unsigned long)allocFails,
                 (unsigned long)allocFailSize, (unsigned long)allocFailCaps, allocFailFn ? allocFailFn : "?");
    loopMaxMs = 0;
  }
  logger::status(Out, now);
  emitCounts(*table, now);
  Out.println("}");
}

// ---------------------------------------------------------------------------
// Serial commands

static void jsonAppend(String& j, const char* key, const std::string& v) {
  j += ",\"";
  j += key;
  j += "\":\"";
  for (unsigned char c : v) {
    if (c == '"' || c == '\\') { j += '\\'; j += (char)c; }
    else if (c < 0x20 || c == 0x7F) j += ' ';
    else j += (char)c;
  }
  j += '"';
}

static std::string readChr(NimBLEClient* c, uint16_t svc, uint16_t chr) {
  NimBLERemoteService* s = c->getService(NimBLEUUID(svc));
  if (!s) return "";
  NimBLERemoteCharacteristic* ch = s->getCharacteristic(NimBLEUUID(chr));
  if (!ch || !ch->canRead()) return "";
  const NimBLEAttValue v = ch->readValue();
  return std::string((const char*)v.data(), v.size());
}

// Bluetooth connect workers (RING, ASK): on a board with PSRAM (the V8) their stack goes
// there, so a connection doesn't take 6 KB of the internal memory Wi-Fi and Bluetooth need.
// Created and deleted "with caps" either way, so the same delete fits both.
static bool startWorker(TaskFunction_t fn, const char* name) {
  const UBaseType_t caps = (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 64 * 1024)
                               ? (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  return xTaskCreateWithCaps(fn, name, 6144, nullptr, 1, nullptr, caps) == pdPASS;
}

static void queryTask(void*) {
  bleStop();
  delay(50);
  String j = "{\"t\":\"query\",\"m\":\"";
  j += queryMacStr;
  j += '"';
  queryName.len = 0;
  NimBLEClient* c = NimBLEDevice::createClient();
  c->setConnectTimeout(6000);
  const NimBLEAddress addr(std::string(queryMacStr), queryAddrType);
  askNext = AskResult();
  memcpy(askNext.addr, queryName.addr, 6);
  if (!c->connect(addr)) {
    j += ",\"ok\":false}";
    askNext.state = AS_NO_ANSWER;
  } else {
    j += ",\"ok\":true";
    askNext.state = AS_ANSWERED;
    const std::string name = readChr(c, 0x1800, 0x2A00);
    if (!name.empty()) {
      jsonAppend(j, "name", name);
      const size_t n = name.size() > kMaxName ? kMaxName : name.size();
      memcpy(queryName.name, name.data(), n);
      queryName.name[n] = '\0';
      queryName.len = (uint8_t)n;
    }
    const std::string app = readChr(c, 0x1800, 0x2A01);
    if (app.size() >= 2) j += ",\"appearance\":" + String((uint8_t)app[0] | ((uint8_t)app[1] << 8));
    const std::string mk = readChr(c, 0x180A, 0x2A29), model = readChr(c, 0x180A, 0x2A24),
                      fw = readChr(c, 0x180A, 0x2A26), hw = readChr(c, 0x180A, 0x2A27), sw = readChr(c, 0x180A, 0x2A28);
    if (!mk.empty()) jsonAppend(j, "maker", mk);
    if (!model.empty()) jsonAppend(j, "model", model);
    if (!fw.empty()) jsonAppend(j, "fw", fw);
    if (!hw.empty()) jsonAppend(j, "hw", hw);
    if (!sw.empty()) jsonAppend(j, "sw", sw);
    askCopy(askNext.maker, sizeof(askNext.maker), mk);
    askCopy(askNext.model, sizeof(askNext.model), model);
    askCopy(askNext.fw, sizeof(askNext.fw), fw.empty() ? sw : fw);
    const std::string batt = readChr(c, 0x180F, 0x2A19);
    if (batt.size() >= 1) j += ",\"battery\":" + String((uint8_t)batt[0]);
    if (batt.size() >= 1 && (uint8_t)batt[0] <= 100) askNext.batt = (uint8_t)batt[0];
    j += ",\"services\":[";
    bool first = true;
    for (NimBLERemoteService* s : c->getServices(true)) {
      if (askNext.svcs < 255) ++askNext.svcs;
      j += first ? "\"" : ",\"";
      j += s->getUUID().toString().c_str();
      j += '"';
      first = false;
    }
    j += "]}";
    c->disconnect();
  }
  NimBLEDevice::deleteClient(c);
  queryJson = j;
  queryBusy = false;
  queryDone = true;
  applyBleDuty();  // resume scanning
  vTaskDeleteWithCaps(nullptr);   // made by startWorker
}

// RING. AirTags: Apple's own sound service, one byte (0xAF, as AirGuard sends). Other Find My
// accessories and trackers following the Apple / Google standard (IETF DULT): the non-owner
// service, Sound_Start (opcode 0x0300, least significant byte first), answered by an
// indication: Command_Response 0x0302 + the opcode + a status (0 = playing; Invalid_command
// when it's near its owner). Both only work on a tracker separated from its owner.
static volatile int ringStatus = -1;   // the DULT Command_Response status, from the indication
static void ringTask(void*) {
  bleStop();
  delay(50);
  ringEv = Event();
  ringEv.type = EV_RING;
  memcpy(ringEv.src, ringMac, 6);
  ringEv.channel = RING_NO_CONNECT;
  ringEv.count = RK_NONE;
  char mac[18];
  formatMac(ringMac, mac);
  NimBLEClient* c = NimBLEDevice::createClient();
  c->setConnectTimeout(6000);
  const NimBLEAddress addr(std::string(mac), ringAddrType);
  if (c->connect(addr)) {
    NimBLERemoteService* apple = c->getService(NimBLEUUID("7DFC9000-7D1C-4951-86AA-8D9728F8D66C"));
    NimBLERemoteService* dult = apple ? nullptr : c->getService(NimBLEUUID("15190001-12F4-C226-88ED-2AC5579F2A85"));
    if (apple) {
      ringEv.count = RK_AIRTAG;
      NimBLERemoteCharacteristic* ch = apple->getCharacteristic(NimBLEUUID("7DFC9001-7D1C-4951-86AA-8D9728F8D66C"));
      const uint8_t play = 0xAF;
      // With a response: a tag near its owner refuses the write
      ringEv.channel = ch && ch->writeValue(&play, 1, true) ? RING_RINGING : RING_REFUSED;
    } else if (dult) {
      ringEv.count = RK_DULT;
      NimBLERemoteCharacteristic* ch = dult->getCharacteristic(NimBLEUUID("8E0C0001-1D68-FB92-BF61-48377421680E"));
      ringEv.channel = RING_REFUSED;
      if (ch) {
        ringStatus = -1;
        if (ch->canIndicate() || ch->canNotify())
          ch->subscribe(!ch->canIndicate(), [](NimBLERemoteCharacteristic*, uint8_t* d, size_t n, bool) {
            // Command_Response: 0x0302, then the command's opcode, then the status (all LSB first)
            if (n >= 6 && d[0] == 0x02 && d[1] == 0x03 && d[2] == 0x00 && d[3] == 0x03) ringStatus = d[4] | (d[5] << 8);
          });
        const uint8_t start[2] = {0x00, 0x03};   // Sound_Start 0x0300
        if (ch->writeValue(start, 2, true)) {
          for (int i = 0; i < 30 && ringStatus < 0; ++i) delay(100);   // up to 3 s for its answer
          ringEv.channel = ringStatus < 0 ? RING_SENT : ringStatus == 0 ? RING_RINGING : RING_REFUSED;
        }
      }
    } else {
      ringEv.channel = RING_NOT_TRACKER;
    }
    c->disconnect();
  }
  NimBLEDevice::deleteClient(c);
  queryBusy = false;
  ringDone = true;
  applyBleDuty();  // resume scanning
  vTaskDeleteWithCaps(nullptr);   // made by startWorker
}
// Start a RING here; false if this board is already connecting to something
static bool startRing(const uint8_t mac[6], bool random) {
  if (queryBusy) return false;
  memcpy(ringMac, mac, 6);
  ringAddrType = random ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
  queryBusy = true;
  if (!startWorker(ringTask, "ring")) { queryBusy = false; return false; }
  return true;
}

static bool parseMac(const String& m, uint8_t mac[6]) {
  return sscanf(m.c_str(), "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx", &mac[0], &mac[1], &mac[2], &mac[3], &mac[4],
                &mac[5]) == 6;
}

static uint8_t parseRole(const String& r) {
  if (r == "standalone" || r == "solo") return RUN_STANDALONE;
  if (r == "master" || r == "core") return RUN_MASTER;
  if (r == "node" || r == "slave") return RUN_NODE;
  return 0xFF;
}

// PSRAM on the ESP32-C5. The Arduino core turns PSRAM on after the heap is up, but on C5
// chips before revision 1.2 ESP-IDF first wants a small PSRAM buffer for a memory-barrier
// workaround ("MSPI Timing: Failed to allocate dummy cacheline"), which can't exist yet,
// and on some boards PSRAM then never reaches the heap: the board runs on its ~170 KB of
// internal RAM alone. So check, and finish the job ourselves: start it if needed, test it,
// add it to the heap, then set up that barrier buffer (now that PSRAM is there).
static void psramRescue() {
#ifdef SS_PSRAM_RESCUE
  if (psramTotal()) {   // the core started it; the barrier buffer it couldn't make can be made now
#if ESP_PSRAM_MSPI_MB_WORKAROUND
    psramNote = esp_psram_mspi_mb_init() == ESP_OK ? "ok" : "ok, barrier buffer FAILED";
#else
    psramNote = "ok";
#endif
    psramNote += String(", ") + (unsigned)(psramTotal() / 1024) + " KB";
    return;
  }
  if (!esp_psram_is_initialized()) {
    const esp_err_t e = esp_psram_init();
    if (e != ESP_OK) { psramNote = String("not found (") + esp_err_to_name(e) + ")"; return; }
  }
  const size_t size = esp_psram_get_size();
  if (!ssPsramTest()) { psramNote = "memory test FAILED, not used"; return; }
  const esp_err_t e = esp_psram_extram_add_to_heap_allocator();
  if (e != ESP_OK) { psramNote = String("couldn't add to the heap (") + esp_err_to_name(e) + ")"; return; }
#if ESP_PSRAM_MSPI_MB_WORKAROUND
  const bool mb = esp_psram_mspi_mb_init() == ESP_OK;
#else
  const bool mb = true;
#endif
  psramNote = String("started by SkySentinel: ") + (unsigned)(size / 1024) + " KB" + (mb ? "" : ", barrier buffer FAILED");
#else
  if (psramTotal()) psramNote = "ok";
#endif
}

static void memReport() {
  Out.printf("[mem] free %lu, lowest %lu, largest block %lu, PSRAM %lu KB, device table %u x %u bytes, hit queue %u\n",
             (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMinFreeHeap(),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned long)(psramTotal() / 1024),
             table ? (unsigned)table->capacity() : 0u, (unsigned)sizeof(Device), (unsigned)uxQueueSpacesAvailable(hitQueue) + (unsigned)uxQueueMessagesWaiting(hitQueue));
  Out.printf("[mem] at boot, KB free after: %s\n", bootMemLog.c_str());
  Out.printf("[mem] PSRAM: %s, %lu KB free\n", psramNote.c_str(), (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

// ---------------------------------------------------------------------------
// "bletest": what keeps a C5's Bluetooth deaf while Wi-Fi scans? Runs 9 cases of 20 s
// each (about 3 minutes, the board is busy and off the cluster meanwhile), prints how
// many Bluetooth adverts each one heard, then restarts to get back to normal.
static void bleTestDuty(uint8_t pct) {
  bleHeld = false;
  bleOffBand = false;
  NimBLEScan* scan = NimBLEDevice::getScan();
  bleStop();
  delay(20);
  scan->setInterval(100);
  scan->setWindow(pct >= 100 ? 100 : (pct < 10 ? 10 : pct));
  bleStart();
}

static void bleTestPark(bool capture) {
#if SOC_WIFI_SUPPORT_5G
  esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
#endif
  esp_wifi_set_promiscuous(capture);
  setRadioChannel(homeChannel);
  curChannel = homeChannel;
}

static void runBleTest() {
  struct Case { const char* name; uint8_t mode; uint8_t duty; bool capture; };
  // mode: 0 parked on ch 6, 1 hop 2.4 GHz, 2 hop 2.4 + 5 GHz, 3 Wi-Fi scan function (all channels)
  static const Case kCases[] = {
      {"A parked ch6, BT 100%", 0, 100, true},
      {"B parked ch6, BT 35%", 0, 35, true},
      {"C hop 2.4 GHz, BT 100%", 1, 100, true},
      {"D hop 2.4+5 GHz, BT 100%", 2, 100, true},
      {"E parked again (after D), BT 100%", 0, 100, true},
      {"F hop 2.4+5 GHz capture OFF, BT 100%", 2, 100, false},
      {"G Wi-Fi scan function, all channels, BT 100%", 3, 100, false},
      {"H parked again (after G), BT 100%", 0, 100, true},
      {"I hop 2.4 GHz, BT 35%", 1, 35, true},
  };
  constexpr uint32_t kCaseMs = 20000;
  constexpr uint8_t kN = sizeof(kCases) / sizeof(kCases[0]);
  uint32_t adv[kN] = {}, frames[kN] = {}, aps[kN] = {};
  Out.printf("[bletest] starting: %u cases x %lu s. The board is off the cluster until it restarts at the end.\n",
             kN, (unsigned long)(kCaseMs / 1000));
  for (uint8_t c = 0; c < kN; ++c) {
    const Case& k = kCases[c];
    bleTestPark(k.capture);
    bleTestDuty(k.duty);
    delay(300);
    const uint32_t a0 = bleAdvs, f0 = wifiFrames, t0 = millis();
    uint8_t cursor = 0;
    const uint64_t mask = k.mode == 1 ? kMask24 : kMaskAll;
    while (millis() - t0 < kCaseMs) {
      if (k.mode == 1 || k.mode == 2) {
        const uint8_t ch = nextChannel(mask, &cursor);
        setRadioChannel(ch);
        delay(120);
      } else if (k.mode == 3) {
        const uint8_t ch = nextChannel(kMaskAll, &cursor);
        wifi_scan_config_t sc = {};
        sc.channel = ch;
        sc.show_hidden = true;
        sc.scan_type = WIFI_SCAN_TYPE_PASSIVE;
        sc.scan_time.passive = 120;
        if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
          uint16_t n = 0;
          esp_wifi_scan_get_ap_num(&n);
          aps[c] += n;
          esp_wifi_clear_ap_list();
        }
        delay(30);   // Bluetooth gets the radio between scans
      } else {
        delay(100);
      }
    }
    adv[c] = bleAdvs - a0;
    frames[c] = wifiFrames - f0;
    Out.printf("[bletest] %s: %lu Bluetooth adverts, %lu Wi-Fi frames%s", k.name, (unsigned long)adv[c],
               (unsigned long)frames[c], k.mode == 3 ? "" : "\n");
    if (k.mode == 3) Out.printf(", %lu access points found\n", (unsigned long)aps[c]);
  }
  Out.println("[bletest] summary (Bluetooth adverts per case):");
  for (uint8_t c = 0; c < kN; ++c) Out.printf("[bletest]   %-46s %6lu\n", kCases[c].name, (unsigned long)adv[c]);
  Out.println("[bletest] done, restarting");
  Serial.flush();
  delay(500);
  ESP.restart();
}

static void handleLine(String line, uint32_t now) {
  line.trim();
  if (!line.length()) return;
  if (line.startsWith("role ")) {
    String r = line.substring(5);
    r.trim();
    const uint8_t want = parseRole(r);
    if (want == 0xFF) { Out.println("[setup] roles: standalone, master, node"); return; }
    prefs.putUChar("role", want);
    prefs.putBool("setup", true);
    saveAndReboot("role");
  } else if (line == "mem") {
    memReport();
  } else if (line == "bletest") {
    runBleTest();
#ifdef SS_DISPLAY_TEMBED
  } else if (line == "display flip") {
    display::flip();
    Out.println("[display] turned around (saved)");
#endif
  } else if (line.startsWith("setup ") && line != "setup done" && line != "setup reset") {
    // First-run setup in one step: "setup <role> [key]" ("-" clears the key,
    // leaving it out keeps the current one). Saves everything, reboots once.
    String rest = line.substring(6);
    rest.trim();
    const int sp = rest.indexOf(' ');
    const uint8_t want = parseRole(sp < 0 ? rest : rest.substring(0, sp));
    if (want == 0xFF) { Out.println("[setup] usage: setup standalone|master|node [key]"); return; }
    if (sp > 0) {
      String k = rest.substring(sp + 1);
      k.trim();
      prefs.putString("key", k == "-" ? "" : k);
    }
    prefs.putUChar("role", want);
    prefs.putBool("setup", true);
    saveAndReboot("setup");
  } else if (line == "setup done") {
    setupDone = true;
    prefs.putBool("setup", true);
    Out.println("{\"t\":\"ack\",\"cmd\":\"setup\"}");
  } else if (line == "setup reset") {
    setupDone = false;
    prefs.putBool("setup", false);
    Out.println("{\"t\":\"ack\",\"cmd\":\"setup\"}");
  } else if (line.startsWith("key ")) {
    String k = line.substring(4);
    k.trim();
    prefs.putString("key", k == "-" ? "" : k);
    saveAndReboot("key");
  } else if (line.startsWith("wifi ")) {
    // "wifi on|off <password|-> <name with spaces>": one command, one reboot.
    String rest = line.substring(5);
    rest.trim();
    const int a = rest.indexOf(' ');
    const String state = a < 0 ? rest : rest.substring(0, a);
    if (state != "on" && state != "off") { Out.println("[wifi] usage: wifi on|off <password|-> <name>"); return; }
    if (a > 0) {
      String more = rest.substring(a + 1);
      more.trim();
      const int b = more.indexOf(' ');
      const String pass = b < 0 ? more : more.substring(0, b);
      if (pass != "-" && (pass.length() < 8 || pass.length() > 63)) {
        Out.println("{\"t\":\"error\",\"cmd\":\"wifi\",\"msg\":\"Password must be 8 to 63 characters, or none\"}");
        return;
      }
      prefs.putString("appass", pass == "-" ? "" : pass);
      if (b > 0) {
        String name = more.substring(b + 1);
        name.trim();
        if (name.length() > 32) name = name.substring(0, 32);
        if (name.length()) prefs.putString("apname", name);
      }
    }
    prefs.putBool("ap", state == "on");
    saveAndReboot("wifi");
  } else if (line == "factory") {
    prefs.clear();
    saveAndReboot("factory");
  } else if (line == "reboot") {
    saveAndReboot("reboot");
  } else if (handleCommonCommand(line)) {
    if (line.startsWith("probes ") && runRole == RUN_MASTER) needAssign = true;   // tell the nodes
  } else if (line.startsWith("gps ") || line == "gps") {
    // "gps <node id>": that node's fix and satellites as JSON (the web page's GPS window)
    const uint16_t id = line.length() > 4 ? (uint16_t)strtoul(line.c_str() + 4, nullptr, 16) : myId;
#ifdef SS_GPS
    if (id == myId) {
      static GpsInfo gi;
      fillGpsInfo(gps, now, gi);
      emitGpsInfo(myId, gi, 0);
      return;
    }
#endif
    int slot = -1;
    if (runRole == RUN_MASTER)
      for (int i = 0; i < kMaxNodes; ++i)
        if (nodes.at(i).used && nodes.at(i).id == id) slot = i;
    if (slot < 0 || !gpsInfoMs[slot]) {
      Out.printf("{\"t\":\"gps\",\"id\":\"%04X\",\"none\":true}\n", id);
      return;
    }
    emitGpsInfo(id, gpsInfo[slot], now - gpsInfoMs[slot]);
  } else if (logger::handleCommand(line)) {
  } else if (runRole == RUN_MASTER && line.startsWith("linkch")) {
    // linkch auto | linkch survey | linkch 1|6|11 (the page's LINK CHANNEL window)
    const String arg = line.substring(6);
    String a = arg; a.trim();
    if (a == "auto") {
      lchAuto = true;
      prefs.putUChar("lchm", 0);
      linkDecide(now, true);
    } else if (a == "survey") {
      linkDecide(now, true);
    } else {
      const int ch = a.toInt();
      if (!linkChannelValid(ch)) {
        Out.println("{\"t\":\"ack\",\"cmd\":\"linkch\",\"ok\":false,\"err\":\"use auto, survey, 1, 6 or 11\"}");
        return;
      }
      lchAuto = false;
      prefs.putUChar("lchm", 1);
      surveyLink(now);
      startLinkMove((uint8_t)ch, "manual", now);
    }
    Out.printf("{\"t\":\"ack\",\"cmd\":\"linkch\",\"ok\":true,\"ch\":%u,\"auto\":%s,\"moving\":%u}\n", homeChannel,
               lchAuto ? "true" : "false", moveTo);
  } else if (runRole != RUN_NODE && (line == "label" || line.startsWith("label "))) {
    // The master's (or a standalone board's) own name; "label -" clears it
    String l = line.length() > 6 ? line.substring(6) : String("");
    l.trim();
    if (l == "-") l = "";
    if (l.length() > kMaxLabel) l = l.substring(0, kMaxLabel);
    memset(myLabel, 0, sizeof(myLabel));
    memcpy(myLabel, l.c_str(), l.length());
    prefs.putString("mylabel", myLabel);
    Out.printf("[%s] name: %s\n", runRoleName(runRole), myLabel[0] ? myLabel : "(none)");
#ifdef SS_V8
  } else if (line == "v8") {
    v8Report();
  } else if (line.startsWith("cyd ") || line == "sd" || line.startsWith("sd ")) {
    v8Lock();   // the screen task owns the screen and the card
    if (!cyd::handleCommand(line)) cydsd::handleCommand(line);
    v8Unlock();
#endif
  } else if (line == "identify") {   // flash this board's LED / screen for 10 s, as the master's IDENTIFY does
    identifyUntil = millis() + 10000;
    Out.println("[node] identifying for 10 s");
  } else if (line == "status") {
    const bool j = g_jsonOn;
    g_jsonOn = true;
    emitStatus(now);
    g_jsonOn = j;
  } else if (hasTable() && line == "cats all") { setCats(kAllCategoriesMask);
  } else if (hasTable() && line == "cats surv") { setCats(kSurveillanceMask);
  } else if (hasTable() && line.startsWith("cats ")) { setCats((CatMask)strtoul(line.c_str() + 5, nullptr, 16));
  } else if (hasTable() && (line == "devices" || line.startsWith("devices "))) {
    // devices [seconds | all]: what the master has, heard in the last minute by default
    const String a = line.length() > 8 ? line.substring(8) : String("");
    dumpDevices(*table, now, a == "all" ? 0 : a.length() ? (uint32_t)a.toInt() * 1000 : 60000);
  } else if (hasTable() && line.startsWith("aps ")) { emitAccessPointGroup(*table, strtoul(line.c_str() + 4, nullptr, 10), now);
  } else if (hasTable() && line.startsWith("info ")) { emitDeviceInfo(*table, strtoul(line.c_str() + 5, nullptr, 10), now);
  } else if (runRole == RUN_MASTER && (line == "mode split" || line == "mode mirror")) {
    assignMode = line == "mode mirror" ? ASSIGN_MIRROR : ASSIGN_SPLIT;
    prefs.putUChar("mode", (uint8_t)assignMode);
    needAssign = true;
  } else if (hasTable() && line.startsWith("deploy ")) {
    const String d = line.substring(7);
    const uint8_t m = d == "mobile" ? DEPLOY_MOBILE : d == "portable" ? DEPLOY_PORTABLE : d == "stationary" ? DEPLOY_STATIONARY : 0xFF;
    if (m == 0xFF) { Out.println("[deploy] stationary | mobile | portable"); return; }
    setDeployment(m);
  } else if (line == "scan active" || line == "scan passive") {
    activeScan = line == "scan active";
    prefs.putBool("ascan", activeScan);
    NimBLEScan* scan = NimBLEDevice::getScan();
    bleStop();
    scan->setActiveScan(activeScan);
    applyBleDuty();
    Out.printf("[%s] BLE scan %s\n", runRoleName(runRole), activeScan ? "active (asks devices for details)" : "passive (listen only)");
  } else if (hasTable() && line.startsWith("ring ")) {
    // ring <device id>: make a tracker play its sound. The master asks the board that hears it
    // best (one that does BLE: not a CYD or Classic DevKit), or does it itself.
    const uint32_t id = strtoul(line.c_str() + 5, nullptr, 10);
    Device* d = table->byId(id);
    if (!d || d->radio != 2) { Out.println("{\"t\":\"ring\",\"ok\":false,\"why\":\"not a Bluetooth LE device on the list\"}"); return; }
    const bool random = d->flags & SF_RANDOM_ADDR;
    int via = kLocalSlot;
    if (runRole == RUN_MASTER) {
      int8_t bestR = -127;
      via = -1;
      for (int i = 0; i < kMaxNodes; ++i) {
        if (d->node_rssi[i] == -127 || !d->node_ms[i] || now - d->node_ms[i] > 60000) continue;
        if (i != kLocalSlot) {
          const auto& n = nodes.at(i);
          if (!n.used || !n.online || n.hw == HW_CYD || n.hw == HW_ESP32_DEVKIT || n.hw == HW_SBC) continue;
        }
        if (via < 0 || d->node_rssi[i] > bestR) { via = i; bestR = d->node_rssi[i]; }
      }
      if (via < 0) via = kLocalSlot;
    }
    char mac[18];
    formatMac(d->addr, mac);
    if (via == kLocalSlot || runRole != RUN_MASTER) {
      Out.printf("{\"t\":\"ring\",\"ok\":true,\"i\":%lu,\"m\":\"%s\",\"via\":\"this board\"}\n", (unsigned long)id, mac);
      if (!startRing(d->addr, random)) {
        Event ev;
        ev.type = EV_RING;
        memcpy(ev.src, d->addr, 6);
        ev.channel = RING_BUSY;
        emitEvent(ev, runRole == RUN_MASTER ? kLocalSlot : -1);
      }
    } else {
      NodeCommand c;
      c.cmd = NC_RING;
      c.arg = random ? 1 : 0;
      c.len = 6;
      memcpy(c.text, d->addr, 6);
      queueCommand(via, c);
      Out.printf("{\"t\":\"ring\",\"ok\":true,\"i\":%lu,\"m\":\"%s\",\"via\":\"%04X\"}\n", (unsigned long)id, mac, nodes.at(via).id);
    }
  } else if (hasTable() && line.startsWith("ask ")) {
    // ask <device id>: the screens' ASK. The master connects with its own Bluetooth.
    Device* d = table->byId(strtoul(line.c_str() + 4, nullptr, 10));
    if (!d || d->radio != 2) { Out.println("{\"t\":\"query\",\"ok\":false,\"why\":\"not a Bluetooth LE device on the list\"}"); return; }
    char mac[18];
    formatMac(d->addr, mac);
    handleLine(String("query ") + mac + ((d->flags & SF_RANDOM_ADDR) ? " r" : " p"), now);
  } else if (line.startsWith("query ")) {
    // "query AA:BB:CC:DD:EE:FF r|p"
    uint8_t mac[6];
    String rest = line.substring(6);
    rest.trim();
    if (rest.length() < 17 || !parseMac(rest.substring(0, 17), mac)) return;
    if (queryBusy) {   // RING or another ASK is connecting: say so (the screens show BUSY)
      Out.println("{\"t\":\"query\",\"ok\":false,\"busy\":true}");
      if (memcmp(askLast.addr, mac, 6) || askLast.state != AS_ASKING) {
        askLast = AskResult();
        memcpy(askLast.addr, mac, 6);
        askLast.state = AS_BUSY;
      }
      return;
    }
    formatMac(mac, queryMacStr);
    queryAddrType = rest.endsWith(" p") ? BLE_ADDR_PUBLIC : BLE_ADDR_RANDOM;
    memcpy(queryName.addr, mac, 6);
    queryName.kind = KIND_BLE_ADV;
    queryBusy = true;
    askLast = AskResult();
    memcpy(askLast.addr, mac, 6);
    askLast.state = AS_ASKING;
    if (!startWorker(queryTask, "query")) { queryBusy = false; askLast.state = AS_BUSY; }
  } else if (line == "pair" || line.startsWith("pair ")) {
    // node: "pair" = forget the cluster and wait to be paired again
    // master: "pair start|stop", "pair accept|ignore|blink <mac>"
    String a = line.length() > 4 ? line.substring(5) : String("");
    a.trim();
    if (runRole == RUN_NODE) {
      if (a == "" || a == "again") unpairAndRestart();
      else Out.println("[pair] on a node: \"pair\" forgets its master and waits to be paired again");
    } else if (runRole == RUN_MASTER) {
      uint8_t mac[6];
      if (a == "" || a == "start") masterPair.start(now);
      else if (a == "stop") { masterPair.stop(); Out.println("[pair] pairing closed"); }
      else if (a.startsWith("accept ") && parseMac(a.substring(7), mac)) { if (!masterPair.accept(mac, now)) Out.println("[pair] not ready: bring it closer"); }
      else if (a.startsWith("ignore ") && parseMac(a.substring(7), mac)) masterPair.ignore(mac);
      else if (a.startsWith("blink ") && parseMac(a.substring(6), mac)) masterPair.blink(mac, now);
      else Out.println("[pair] pair start | stop | accept <mac> | ignore <mac> | blink <mac>");
    } else {
      Out.println("[pair] pairing is between a master and its nodes (this board is standalone)");
    }
  } else if (line == "inspect off") {
    inspectOn = false;
  } else if (line.startsWith("inspect ")) {
    uint8_t mac[6];
    if (parseMac(line.substring(8), mac)) {
      memcpy(inspectWant.mac, mac, 6);
      inspectReady = false;
      inspectOn = true;
    }
  } else if (runRole == RUN_MASTER && line.startsWith("node ")) {
    // node <ID> label <text>|-  role auto|ble|wifi|both|all  screen on|off|auto  link auto|normal|lr250|lr500  lora <mode> [slot]  identify  reboot  forget
    String rest = line.substring(5);
    rest.trim();
    const int sp = rest.indexOf(' ');
    const uint16_t id = (uint16_t)strtoul((sp < 0 ? rest : rest.substring(0, sp)).c_str(), nullptr, 16);
    int slot = -1;
    for (int i = 0; i < kMaxNodes; ++i)
      if (nodes.at(i).used && nodes.at(i).id == id) slot = i;
    if (slot < 0) { Out.printf("[master] no node %04X\n", id); return; }
    String cmd = sp < 0 ? String("") : rest.substring(sp + 1);
    cmd.trim();
    NodeInfo& n = nodes.at(slot);
    NodeCommand c;
    if (cmd.startsWith("label ")) {
      String l = cmd.substring(6);
      l.trim();
      if (l == "-") l = "";
      if (l.length() > kMaxLabel) l = l.substring(0, kMaxLabel);
      memset(n.label, 0, sizeof(n.label));
      memcpy(n.label, l.c_str(), l.length());
      saveNodePrefs(slot);
      if (n.online) sendConfig(slot);
    } else if (cmd.startsWith("role ")) {
      const String r = cmd.substring(5);
      n.force_role = r == "ble" ? ROLE_BLE : r == "wifi" ? ROLE_WIFI : r == "both" ? ROLE_BOTH : r == "all" ? ROLE_ALL : ROLE_AUTO;
      saveNodePrefs(slot);
      needAssign = true;
    } else if (cmd.startsWith("screen ")) {
      const String v = cmd.substring(7);
      n.screen = v == "on" ? 1 : v == "off" ? 0 : v == "stealth" ? 2 : -1;
      saveNodePrefs(slot);
      needAssign = true;
    } else if (cmd.startsWith("autooff ")) {
      // autooff never | 30s | 1m | 5m | 15m: its screen turns off after so long untouched
      n.screen_auto = parseScreenAuto(cmd.substring(8));
      saveNodePrefs(slot);
      needAssign = true;
    } else if (cmd.startsWith("link ")) {
      // link auto | normal | lr250 | lr500: this node's link to the master
      const String v = cmd.substring(5);
      n.link_mode = v == "normal" ? 0 : v == "lr250" ? 1 : v == "lr500" ? 2 : -1;
      saveNodePrefs(slot);
      needAssign = true;
      Out.printf("[master] node %04X link: %s\n", n.id, v.c_str());
    } else if (cmd.startsWith("lora ")) {
      // lora auto | longfast | mediumfast | ... | meshcore | lorawan  [slot]
      String a = cmd.substring(5);
      a.trim();
      const int s2 = a.indexOf(' ');
      uint8_t m;
      if (!parseLoraMode((s2 < 0 ? a : a.substring(0, s2)).c_str(), m)) {
        Out.println("[master] lora auto|longfast|mediumfast|mediumslow|longslow|longmod|shortfast|shortslow|shortturbo|meshcore|lorawan [slot]");
        return;
      }
      const long sl = s2 < 0 ? 0 : a.substring(s2 + 1).toInt();
      n.lora_mode = m;
      n.lora_slot = loraModeIsMeshtastic(m) && sl > 0 && sl <= 255 ? (uint8_t)sl : 0;
      saveNodePrefs(slot);
      needAssign = true;
      Out.printf("[master] node %04X LoRa: %s%s\n", n.id, loraModeName(n.lora_mode), n.lora_slot ? " (own slot)" : "");
    } else if (cmd == "identify") {
      c.cmd = NC_IDENTIFY; c.arg = 10;
      queueCommand(slot, c);
      Out.printf("[master] node %04X identify: sent, and again with each check-in for 16 s\n", n.id);
    } else if (cmd == "reboot") {
      c.cmd = NC_REBOOT;
      queueCommand(slot, c);
    } else if (cmd == "sdformat") {
      // Erase and format its SD card. Only boards with a card slot answer; the web page
      // asks for confirmation first. A fresh token per request (the command repeats).
      if (!(n.caps & CAP_DASH)) { Out.printf("[master] node %04X has no SD card slot\n", id); return; }
      static uint8_t token = 0;
      uint8_t t;
      do { t = (uint8_t)esp_random(); } while (t == 0 || t == token);
      token = t;
      c.cmd = NC_SD_FORMAT; c.arg = token;
      queueCommand(slot, c);
    } else if (cmd == "sd ls") {
      // Its SD card's files, through the cluster link ({"t":"sd_ls","node":...})
      if (!n.online) { Out.printf("{\"t\":\"error\",\"msg\":\"Node %04X is offline\"}\n", id); return; }
      xferStart(slot, FO_LIST, nullptr, 0);
      return;
    } else if (cmd.startsWith("sd get ")) {
      // sd get <file> [offset]: streams {"t":"rfile"} base64 pieces, then {"t":"rfile_end"}.
      // The offset resumes a download the page lost part of.
      String a = cmd.substring(7);
      a.trim();
      uint32_t off = 0;
      const int sp2 = a.indexOf(' ');
      if (sp2 > 0) { off = strtoul(a.substring(sp2 + 1).c_str(), nullptr, 10); a = a.substring(0, sp2); }
      if (!fileNameOk(a.c_str())) { Out.println("{\"t\":\"error\",\"msg\":\"Bad file name\"}"); return; }
      if (!n.online) { Out.printf("{\"t\":\"error\",\"msg\":\"Node %04X is offline\"}\n", id); return; }
      xferStart(slot, FO_READ, a.c_str(), off);
      return;
    } else if (cmd == "sd cancel") {
      if (xfer.on && xfer.slot == slot) xferEnd(false, 99);
      return;
    } else if (cmd == "forget") {
      // Tell it to drop the cluster key too (a few tries: it may be off channel)
      NodeCommand u;
      u.cmd = NC_UNPAIR;
      for (int k = 0; k < 3; ++k) { sendCommand(slot, u); delay(30); }
      char key[12];
      nodePrefsKey(n.id, key);
      prefs.remove(key);
      nodes.forget(slot);
      pendingUntil[slot] = 0;
      needAssign = true;
    } else {
      Out.println("[master] node <ID> label <text>|-, role auto|ble|wifi|both, screen on|off|auto, identify, reboot, sdformat, sd ls, sd get <file> [offset], sd cancel, forget");
      return;
    }
    Out.printf("{\"t\":\"ack\",\"cmd\":\"node\",\"id\":\"%04X\"}\n", id);
  } else if (runRole == RUN_MASTER && (line == "link lr on" || line == "link lr off")) {
    const bool want = line == "link lr on";
    if (want && !espLink.lrCapable()) {
      Out.println("{\"t\":\"error\",\"msg\":\"This master's radio can't do Long Range mode\"}");
      return;
    }
    linkLr = want;
    prefs.putBool("linklr", linkLr);
    needAssign = true;   // per-node flags and rates go out with the next CONFIG
    Out.printf("[master] Long Range link %s\n", linkLr ? "on (for nodes that can do it)" : "off");
    Out.println("{\"t\":\"ack\",\"cmd\":\"link lr\"}");
  } else if (runRole == RUN_MASTER && (line == "link lr rate 250" || line == "link lr rate 500")) {
    const bool fast = line.endsWith("500");
    espLink.setLrFast(fast);
    prefs.putBool("lrfast", fast);
    needAssign = true;   // nodes pick it up with the next CONFIG
    Out.printf("[master] Long Range rate %s kbit/s\n", fast ? "500" : "250");
    Out.println("{\"t\":\"ack\",\"cmd\":\"link lr rate\"}");
#ifdef SS_LORA
  } else if (line.startsWith("lora ")) {
    // This board's own LoRa radio. On a node the master's setting wins (CLUSTER > EDIT).
    String a = line.substring(5);
    a.trim();
    const int s2 = a.indexOf(' ');
    uint8_t m;
    if (runRole == RUN_NODE) {
      Out.println("[lora] this is a node: choose what it listens to on the master (CLUSTER > EDIT > LORA)");
    } else if (!parseLoraMode((s2 < 0 ? a : a.substring(0, s2)).c_str(), m)) {
      Out.println("[lora] lora auto|longfast|mediumfast|mediumslow|longslow|longmod|shortfast|shortslow|shortturbo|meshcore|lorawan [slot]");
    } else {
      const long sl = s2 < 0 ? 0 : a.substring(s2 + 1).toInt();
      const uint8_t slot = loraModeIsMeshtastic(m) && sl > 0 && sl <= 255 ? (uint8_t)sl : 0;
      lora::setMode(m, slot);
      prefs.putUChar("loramode", m);
      prefs.putUChar("loraslot", slot);
      Out.printf("[lora] listening: %s%s\n", loraModeName(m), slot ? " (own slot)" : "");
      Out.println("{\"t\":\"ack\",\"cmd\":\"lora\"}");
    }
#endif
  } else if (runRole == RUN_MASTER && line.startsWith("wake alerts ")) {
    // wake alerts all | critical | none: which alerts turn sleeping screens on (the whole cluster)
    const String v = line.substring(12);
    alertWake = v == "all" ? AW_ALL : v == "none" ? AW_NONE : AW_CRITICAL;
    prefs.putUChar("awake", alertWake);
    needAssign = true;
    Out.printf("[master] alerts wake screens: %s\n", alertWake == AW_ALL ? "all" : alertWake == AW_NONE ? "none" : "critical only");
#ifdef SS_CYD
  } else if (runRole != RUN_NODE && (line == "myscreen on" || line == "myscreen off" || line == "myscreen stealth")) {
    myScreen = line == "myscreen on" ? SS_ON : line == "myscreen off" ? SS_OFF : SS_STEALTH;
    prefs.putUChar("myscr", myScreen);
  } else if (runRole != RUN_NODE && line.startsWith("myautooff ")) {
    myAuto = parseScreenAuto(line.substring(10));
    prefs.putUChar("myauto", myAuto);
#endif
  } else if (runRole == RUN_MASTER && (line == "screens on" || line == "screens off")) {
    nodeScreens = line == "screens on";
    prefs.putBool("nodescr", nodeScreens);
    needAssign = true;  // goes out with the next CONFIG
#ifdef SS_HAS_DISPLAY
  } else if (runRole != RUN_NODE && (line == "screen on" || line == "screen off")) {
    localScreen = line == "screen on";
    prefs.putBool("screen", localScreen);
    display::setOn(localScreen);
#endif
  } else if (runRole == RUN_MASTER && (line == "local on" || line == "local off")) {
    localScan = line == "local on";
    prefs.putBool("local", localScan);
    applyLocalPlan();
  } else if (runRole == RUN_NODE && line.startsWith("core ")) {
    String m = line.substring(5);
    m.trim();
    uint8_t mac[6];
    if (m == "-") { prefs.remove("core"); saveAndReboot("core"); }
    else if (parseMac(m, mac)) { prefs.putBytes("core", mac, 6); saveAndReboot("core"); }
  } else if (runRole == RUN_NODE && line.startsWith("cats")) {
    Out.println("[node] categories are set on the master");
  } else {
    Out.printf("[%s] unknown command: %s\n", runRoleName(runRole), line.c_str());
  }
}

static void handleSerial(uint32_t now) {
  static String line;
  while (Serial.available()) {
    const char c = (char)Serial.read();
    if (c != '\n' && c != '\r') { if (line.length() < 80) line += c; continue; }
    handleLine(line, now);
    line = "";
  }
}

// ---------------------------------------------------------------------------

static void startPromisc();

#ifdef SS_V8
// ---------------------------------------------------------------------------
// Marauder V8: the CYD's dashboard on the master's own screen. The same summary and
// screen data a CYD node gets over the radio, built and handed over directly once a
// second (and right after a tap); taps go where a CYD's MSG_DASH_CMD would.
//
// The screen and the SD card (one SPI bus) run in a task of their own: a full redraw
// takes a few hundred ms, and on the master's loop that stalled the cluster (2.2.0:
// 1 s passes) and made the touch screen lag. The loop hands data over under v8Mux,
// never waiting for it: if the screen is mid-draw, the data goes next pass.
static SemaphoreHandle_t v8Mux = nullptr;
static DashViewState v8View{DV_NONE, 0, 0};
static uint32_t v8DashAt = 0;
static cyd::NodeState v8St;                       // the latest state, for the screen task
static cyd::PairCand v8Cands[pairing::MasterPair::kMax];
static QueueHandle_t v8Recs = nullptr;            // log records waiting for the card
static uint32_t v8RecLost = 0;
static inline bool v8Try() { return v8Mux && xSemaphoreTake(v8Mux, 0) == pdTRUE; }
static inline void v8Lock() { if (v8Mux) xSemaphoreTake(v8Mux, portMAX_DELAY); }
static inline void v8Unlock() { if (v8Mux) xSemaphoreGive(v8Mux); }

static void v8ScreenTask(void*) {
  for (;;) {
    v8Lock();
    const uint32_t now = millis();
    LogRec r;
    while (xQueueReceive(v8Recs, &r, 0) == pdTRUE) cydsd::onRecord(r);
    cydsd::loop(now);
    cyd::loop(v8St, now);
    v8Unlock();
    vTaskDelay(pdMS_TO_TICKS(8));
  }
}
// Called from the logger's sink (the loop): queue for the card, never block
static void v8Record(const LogRec& r) {
  if (!v8Mux) { cydsd::onRecord(r); return; }
  if (xQueueSend(v8Recs, &r, 0) != pdTRUE) ++v8RecLost;
}

static void v8Dash(uint32_t now) {
  if (!table || runRole != RUN_MASTER) return;
  Dash d;
  buildDash(*table, now, userCats, d);
  d.deploy = follow.deployment();
  d.nodes_online = nodes.onlineCount();
  for (int i = 0; i < kMaxNodes; ++i) if (nodes.at(i).used) ++d.nodes_total;
  dashAlerts.fill(d.alert, now);
  cyd::onDash(d, now);
  if (v8View.view != DV_NONE) {
    uint8_t buf[kMaxPayload];
    const size_t len = buildView(v8View, buf, sizeof(buf), now);
    if (len) cyd::onView(buf, len, now);
  }
}
static void v8Screen(uint32_t now) {
  if (!v8Try()) return;   // the screen is drawing: hand over next pass
  DashCommand dc;
  bool tapped = false;
  while (cyd::takeCommand(dc)) {
    tapped = true;
    if (dc.cmd == DC_TOGGLE_CAT && dc.arg > 0 && dc.arg < CAT_COUNT) {
      setCats(userCats ^ catBit(dc.arg));
      Out.printf("[master] screen turned %s %s\n", categoryLabel(dc.arg), (userCats & catBit(dc.arg)) ? "on" : "off");
    } else if (dc.cmd == DC_DEPLOY && dc.arg <= DEPLOY_PORTABLE) {
      setDeployment(dc.arg);
    } else if (dc.cmd == DC_IDENTIFY || dc.cmd == DC_NODE_SCREEN || dc.cmd == DC_NODE_AUTO) {
      dashNodeCmd(dc, now);
    } else if (dc.cmd == DC_RING && dc.id) {
      handleLine(String("ring ") + String((unsigned long)dc.id), now);   // as from the web page
    } else if (dc.cmd == DC_ASK && dc.id) {
      handleLine(String("ask ") + String((unsigned long)dc.id), now);
    } else if (dc.cmd == DC_VIEW) {
      v8View = DashViewState{dc.arg, dc.offset, dc.id};
    }
  }
  cyd::PairAction pa;
  while (cyd::takePairAction(pa)) {
    if (runRole != RUN_MASTER) continue;
    if (pa.kind == cyd::PA_OPEN) masterPair.start(now);
    else if (pa.kind == cyd::PA_CLOSE) { masterPair.stop(); Out.println("[pair] pairing closed (screen)"); }
    else if (pa.kind == cyd::PA_ACCEPT) { if (!masterPair.accept(pa.mac, now)) Out.println("[pair] not ready: bring it closer"); }
    else if (pa.kind == cyd::PA_IGNORE) masterPair.ignore(pa.mac);
  }
  if (tapped || now - v8DashAt >= 1000) { v8DashAt = now; v8Dash(now); }
  cyd::NodeState& st = v8St;
  st.my_id = myId;
  st.paired = true;                 // the master is its own "master"
  st.master_id = myId;
  st.link_rssi = 0;
  st.configured = true;
  st.wifi_frames = wifiFrames;
  st.wifi_channels = (uint8_t)channelCount(cfg.channel_mask);
  st.label = myLabel[0] ? myLabel : "";
  st.identify = false;
  st.screen_off = myScreen == SS_OFF;      // SETTINGS > Screen, or the master's card in the web page
  st.stealth = myScreen == SS_STEALTH;
  st.screen_auto = myAuto;
  st.alert_wake = alertWake;
  st.gps = gpsState(now);
#ifdef SS_GPS
  st.gps_sats = gps.sats();
#endif
  st.sd = cydsd::state();
  st.sd_saved = cydsd::saved();
  pairing::MasterPair::View pv[pairing::MasterPair::kMax];
  const size_t np = runRole == RUN_MASTER ? masterPair.list(pv, pairing::MasterPair::kMax) : 0;
  for (size_t i = 0; i < np; ++i) {
    memcpy(v8Cands[i].mac, pv[i].mac, 6);
    v8Cands[i].id = pv[i].id;
    v8Cands[i].hw = pv[i].hw;
    v8Cands[i].rssi = pv[i].rssi;
    v8Cands[i].state = pv[i].state;
    v8Cands[i].code = pv[i].code;
  }
  st.cands = v8Cands;
  st.n_cands = (uint8_t)np;
  st.pair_open = runRole == RUN_MASTER && masterPair.active(now);
  st.pair_left_s = (uint16_t)masterPair.secondsLeft(now);
  if (!v8Mux) { cydsd::loop(now); cyd::loop(st, now); }   // no task (it didn't start): draw here
  v8Unlock();
}
static void v8Report() {
  v8::report(Out);
  Out.printf("[v8] PSRAM %lu KB (%s); SD card %s", (unsigned long)(psramTotal() / 1024),
             psramTotal() ? "full logging possible" : "NOT FOUND: this board can't do full logging",
             sdStateName(cydsd::state()));
  if (cydsd::cardMB()) Out.printf(", %lu MB", (unsigned long)cydsd::cardMB());
#ifdef SS_GPS
  Out.printf("; GPS %s at %lu baud (%lu sentences, %u satellites)", gps.sentences() ? "talking" : "silent",
             (unsigned long)gpsBaud(), (unsigned long)gps.sentences(), gps.sats());
#endif
  Out.println();
  Out.printf("[v8] screen task %s; card records dropped %lu\n", v8Mux ? "running" : "off (main loop)", (unsigned long)v8RecLost);
}
#endif

void setup() {
#if ARDUINO_USB_MODE && ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxBufferSize(8192);  // a whole status burst fits while the page is reading
#endif
#ifndef SS_SERIAL_BAUD
#define SS_SERIAL_BAUD 115200
#endif
#if defined(SS_V8)
  Serial.setTxBufferSize(8192);    // UART: without a buffer every print waits for the wire
                                   // (8 KB: 16 KB of internal memory left Wi-Fi too little in bursts)
#endif
  Serial.begin(SS_SERIAL_BAUD);   // V8: 921600 (its CP2102N; 115200 held the master's loop up printing)
#if ARDUINO_USB_MODE && ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxTimeoutMs(5);      // never sit and wait on USB (see OutTee::write)
#endif
  usbWatchBegin();
  heap_caps_register_failed_alloc_callback(onAllocFail);
  // With PSRAM (the V8), ordinary allocations from 512 bytes go there (the core's default is
  // 4 KB), so internal memory stays for Wi-Fi, ESP-NOW and Bluetooth, which ask for it by name.
  if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM)) heap_caps_malloc_extmem_enable(512);
  delay(200);
  bootWhy = readResetWhy();
  if (bootWhy != RW_NO_MASTER || rtcNoMasterRuns > 100) rtcNoMasterRuns = 0;
  prefs.begin("skysentinel", false);
#ifdef SS_V8
  cyd::begin(&prefs);   // the splash shows the steps below
  v8::begin();
#elif !defined(SS_STATUS_LED)
  pinMode(pairing::bootPin(), INPUT_PULLUP);
#endif
  const uint8_t defaultRole = SS_HW_TYPE == HW_MARAUDER_V8 ? RUN_MASTER
                              : (SS_HW_TYPE == HW_HELTEC_TRACKER || SS_HW_TYPE == HW_TEMBED_CC1101 || SS_HW_TYPE == HW_STAMP_C5) ? RUN_NODE
                                                                                                           : RUN_STANDALONE;
  runRole = (RunRole)(prefs.isKey("role") ? prefs.getUChar("role", defaultRole) : defaultRole);
  if (runRole > RUN_NODE) runRole = RUN_STANDALONE;
  setupDone = prefs.isKey("setup") && prefs.getBool("setup", false);
  clusterKey = prefs.isKey("key") ? prefs.getString("key", "") : String("");
  // A master always has a key (made here the first time): nobody joins without pairing.
  if (runRole == RUN_MASTER && !clusterKey.length()) {
    uint8_t rnd[16];
    pairing::randomBytes(rnd, sizeof(rnd));
    char k[33];
    clusterKeyFromRandom(rnd, k);
    clusterKey = k;
    prefs.putString("key", clusterKey);
    Serial.println("[pair] made a new cluster key; pair nodes with ADD NODE");
  }
  unpaired = runRole == RUN_NODE && !clusterKey.length();
  if (prefs.isKey("mylabel")) {
    const String l = prefs.getString("mylabel", "");
    memcpy(myLabel, l.c_str(), l.length() < kMaxLabel ? l.length() : kMaxLabel);
  }
  corePinned = prefs.isKey("core") && prefs.getBytes("core", pinnedCore, 6) == 6;
  // Saved as 32 bits ("catm") since 2.1.6; "cats" (16 bits) before that.
  userCats = prefs.isKey("catm")   ? (CatMask)prefs.getULong("catm", kDefaultCategoriesMask)
             : prefs.isKey("cats") ? (CatMask)prefs.getUShort("cats", (uint16_t)kDefaultCategoriesMask)
                                   : kDefaultCategoriesMask;
  if (prefs.getUChar("catv", 1) < 4) {   // categories added since this board saved its choice start on
    const uint8_t v = prefs.getUChar("catv", 1);
    if (v < 2) userCats |= catBit(CAT_VEHICLE);
    if (v < 3) userCats |= catBit(CAT_SUBGHZ);
    userCats |= catBit(CAT_CAMERA);
    prefs.putUChar("catv", 4);
    if (prefs.isKey("cats") || prefs.isKey("catm")) { prefs.putULong("catm", userCats); prefs.remove("cats"); }
  }
  assignMode = (AssignMode)(prefs.isKey("mode") ? prefs.getUChar("mode", (uint8_t)ASSIGN_SPLIT) : (uint8_t)ASSIGN_SPLIT);
  localScan = prefs.isKey("local") ? prefs.getBool("local", true) : true;
  activeScan = prefs.isKey("ascan") && prefs.getBool("ascan", false);
  nodeScreens = prefs.isKey("nodescr") ? prefs.getBool("nodescr", true) : true;
  alertWake = prefs.getUChar("awake", AW_CRITICAL);
  if (alertWake > AW_NONE) alertWake = AW_CRITICAL;
  myScreen = prefs.getUChar("myscr", SS_ON);
  if (myScreen < SS_ON || myScreen > SS_STEALTH) myScreen = SS_ON;
  myAuto = prefs.getUChar("myauto", SA_NEVER);
  if (myAuto >= SA_COUNT) myAuto = SA_NEVER;
  linkLr = prefs.getBool("linklr", false);
  espLink.setLrFast(prefs.getBool("lrfast", true));   // 500 kbit/s unless chosen otherwise (see README, Long Range)
  lrRemembered = prefs.getBool("lrlink", false);      // node: last told to use LR (calls in both modes)
  savedChannel = prefs.getUChar("lch", kLinkChannelDefault);
  if (!linkChannelValid(savedChannel)) savedChannel = kLinkChannelDefault;
  homeChannel = curChannel = savedChannel;
  lchAuto = prefs.getUChar("lchm", 0) == 0;
  localScreen = prefs.isKey("screen") ? prefs.getBool("screen", true) : true;
  {
    // Default: the V8 (battery, GPS) is usually carried; dev boards usually sit still.
    const uint8_t defDeploy = SS_HW_TYPE == HW_MARAUDER_V8 ? DEPLOY_MOBILE : DEPLOY_STATIONARY;
    follow.setDeployment(prefs.isKey("deploy") ? prefs.getUChar("deploy", defDeploy) : defDeploy);
  }
  apOn = prefs.isKey("ap") && prefs.getBool("ap", false);
  apPass = prefs.isKey("appass") ? prefs.getString("appass", "") : String("");

  // A master's own radio stays on one channel (fewer hits), and it needs the memory more
  hitQueue = xQueueCreate(runRole == RUN_MASTER ? kQueueDepth / 2 : kQueueDepth, sizeof(RxItem));

  // Free memory after each big piece starts, so a board that runs short can say where it went
  auto bootHeap = [](const char* what) {
    char b[48];
    snprintf(b, sizeof(b), "%s%s %lu", bootMemLog.length() ? ", " : "", what, (unsigned long)(ESP.getFreeHeap() / 1024));
    bootMemLog += b;
    Out.printf("[boot] after %s: free %lu, largest block %lu\n", what, (unsigned long)ESP.getFreeHeap(),
               (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  };
  psramRescue();   // before anything allocates: the device table goes there when it works
  bootHeap("start");
  if (!WiFi.mode(WIFI_STA)) Out.println("[wifi] Wi-Fi FAILED to start");
  WiFi.disconnect();
  bootHeap("wifi");
#if SOC_WIFI_SUPPORT_5G
  esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
#endif
  esp_read_mac(myMac, ESP_MAC_WIFI_STA);
  myId = nodeIdFromMac(myMac);
  {
    char def[24];
    snprintf(def, sizeof(def), "SkySentinel-%04X", myId);
    apName = prefs.isKey("apname") ? prefs.getString("apname", def) : String(def);
  }
  apActive = apOn && runRole != RUN_NODE;
  if (apActive) {
    WiFi.mode(WIFI_AP_STA);  // AP for the phone; the STA side stays idle (ESP-NOW rides on it)
    if (portal::begin(apName.c_str(), apPass.c_str(), homeChannel, [](const String& l) { handleLine(l, millis()); })) {
      Out.printf("[wifi] access point \"%s\" (%s) on channel %u, page at http://%s/\n", apName.c_str(),
                 apPass.length() ? "password" : "open", homeChannel, WiFi.softAPIP().toString().c_str());
    } else {
      Out.println("[wifi] access point FAILED to start");
      apActive = false;
    }
  }

  if (runRole == RUN_STANDALONE) {
    esp_wifi_set_ps(WIFI_PS_NONE);
    setRadioChannel(homeChannel);
  } else {
    if (!espLink.begin(clusterKey.c_str(), homeChannel)) Out.println("[link] ESP-NOW init FAILED");
    bootHeap("esp-now");
    espLink.setOneAtATime(runRole == RUN_NODE);   // see EspNowLink::setOneAtATime
    if (runRole == RUN_NODE && corePinned && !unpaired) espLink.addPeer(pinnedCore);
    masterPair.begin(&espLink, myId);
    if (unpaired) {
      uint8_t caps = CAP_WIFI24 | CAP_BLE;
#if SOC_WIFI_SUPPORT_5G
      caps |= CAP_WIFI5;
#endif
      nodePair.begin(&espLink, myMac, myId, SS_HW_TYPE, caps, SS_FW_VERSION);
    }
  }

  // Management frames (beacons, probes) plus data frames: devices already connected to
  // a network rarely probe, so their traffic is the only way to hear them.
  startPromisc();

  bootHeap("access point + promiscuous");
  NimBLEDevice::init("");
  bootHeap("bluetooth");
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&scanCallbacks, true);  // want duplicates: every advert counts as a hit
  scan->setActiveScan(activeScan);               // passive by default: we never transmit
  scan->setMaxResults(0);                        // don't store results
  scan->setDuplicateFilter(false);

  if (hasTable()) {
    table = createDeviceTable();
    table->addClusterMac(myMac);
    if (runRole == RUN_MASTER) g_dashAlerts = &dashAlerts;
    logger::begin(&prefs);
    portal::setLogWriter([](Print& o) { logger::streamCsv(o); });
    if (runRole == RUN_MASTER) logger::setSink(&sendLogRecord);
    bootHeap("device table + log");
    if (apActive) {  // our own AP, if a node hears it, is not a device to report
      uint8_t apMac[6];
      esp_read_mac(apMac, ESP_MAC_WIFI_SOFTAP);
      table->addClusterMac(apMac);
    }
    if (runRole == RUN_MASTER) nodes.reserve(kLocalSlot);
    applyLocalPlan();
  } else {
    nodeDefaultConfig();
  }

#ifdef SS_HAS_DISPLAY
  display::begin();
  if (runRole != RUN_NODE) display::setOn(localScreen);
  battPct = readBattery();
#endif
#ifdef SS_GPS
  gpsBegin();
#endif
#ifdef SS_V8
  {
    cyd::bootStep("Radios", "Wi-Fi 2.4/5 + BLE", 1);
    char b[28];
    snprintf(b, sizeof(b), psramTotal() ? "%lu KB PSRAM" : "no PSRAM", (unsigned long)(psramTotal() / 1024));
    cyd::bootStep("Memory", b, psramTotal() ? 1 : 0);
    cydsd::begin();
    const uint8_t sd = cydsd::state();
    if (sd == SD_LOGGING) snprintf(b, sizeof(b), "logging, %lu MB", (unsigned long)cydsd::cardMB());
    else snprintf(b, sizeof(b), "%s", sdStateName(sd));
    cyd::bootStep("SD card", b, sd == SD_LOGGING ? 1 : 0);
    battPct = v8::batteryPercent();
    if (battPct <= 100) snprintf(b, sizeof(b), "%u%%", battPct);
    else snprintf(b, sizeof(b), "%s", battPct == 254 ? "on USB" : strcmp(v8::gaugeName(), "none") ? "no cell" : "no gauge found");
    cyd::bootStep("Battery", b, battPct <= 100 ? (battPct >= 20 ? 1 : 0) : 2);
    cyd::setBattery(battPct);
    cyd::bootStep("Role", runRoleName(runRole), runRole == RUN_MASTER ? 1 : 0);
    v8Report();
    v8Mux = xSemaphoreCreateMutex();
    v8Recs = xQueueCreateWithCaps(32, sizeof(LogRec), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);   // PSRAM: keep internal free
    if (!v8Recs) v8Recs = xQueueCreate(32, sizeof(LogRec));
    if (!v8Mux || !v8Recs || xTaskCreate(v8ScreenTask, "screen", 8192, nullptr, 1, nullptr) != pdPASS) {
      if (v8Mux) { vSemaphoreDelete(v8Mux); v8Mux = nullptr; }
      Out.println("[v8] screen task didn't start: drawing from the main loop");
    }
  }
#endif
#ifdef SS_SUBGHZ
  {
    const bool cc = subghz::begin(&catMask);
    Out.printf("[subghz] CC1101 band watch %s\n", cc ? "ready (314.35 / 315 / 345 / 390 / 433.92 / 915 MHz, receive only)" : "FAILED (radio not found)");
#ifdef SS_DISPLAY_TEMBED
    display::bootStep("Radios", "Wi-Fi + Bluetooth", 1);
    display::bootStep("Sub-GHz", cc ? "CC1101 ready" : "CC1101 not found", cc ? 1 : 0);
    {
      char b[24];
      if (battPct <= 100) snprintf(b, sizeof(b), "%u%%", battPct);
      else snprintf(b, sizeof(b), "%s", battPct == 254 ? "on USB" : "none");
      display::bootStep("Battery", b, battPct <= 100 ? (battPct >= 20 ? 1 : 0) : 2);
      if (clusterKey.length()) snprintf(b, sizeof(b), "paired");
      display::bootStep("Cluster", clusterKey.length() ? b : "not paired yet", clusterKey.length() ? 1 : 0);
      snprintf(b, sizeof(b), "%08lu", (unsigned long)(20000000UL + ssBuildStamp / 10000UL));
      display::bootStep("Built", b, 2);
    }
#endif
  }
#endif
#ifdef SS_LORA
  Out.printf("[lora] 915 MHz listener %s\n", lora::begin(&loraSink, &catMask) ? "ready (Meshtastic, MeshCore, LoRaWAN; receive only)" : "FAILED (radio not found)");
  // A node gets its setting from the master; a standalone or master board keeps its own.
  if (runRole != RUN_NODE) lora::setMode(prefs.getUChar("loramode", LM_AUTO), prefs.getUChar("loraslot", 0));
#endif
  char s[18];
  formatMac(myMac, s);
  Out.printf("[%s] SkySentinel %s (id %04X) fw %u, key %s%s%s\n", runRoleName(runRole), s, myId, SS_FW_VERSION,
                clusterKey.length() ? "set" : "none", setupDone ? "" : ", setup not done",
                runRole == RUN_NODE && corePinned ? ", master pinned" : "");
  Out.printf("[boot] reset reason %d, restart tag %08lX -> %s\n", bootRawReason, (unsigned long)bootTagSeen, resetWhyName(bootWhy));
  if (bootWhy == RW_STUCK_TX && rtcStuckCtx[0] == kStuckCtxMagic)
    Out.printf("[boot] last stuck: radio on ch %lu (link ch %lu), %lu ms after switching %lu -> %lu, last send %lu ms before, "
               "last frame finished %lu ms before, Bluetooth %s, %lu frames waiting\n",
               (unsigned long)rtcStuckCtx[1], (unsigned long)rtcStuckCtx[2], (unsigned long)rtcStuckCtx[3],
               (unsigned long)(rtcStuckCtx[4] >> 8), (unsigned long)(rtcStuckCtx[4] & 0xFF), (unsigned long)rtcStuckCtx[5],
               (unsigned long)rtcStuckCtx[6], rtcStuckCtx[7] ? "scanning" : "off", (unsigned long)rtcStuckCtx[8]);
  rtcStuckCtx[0] = 0;
  Out.printf("[%s] started: %s, free heap %lu KB\n", runRoleName(runRole), resetWhyName(bootWhy),
             (unsigned long)(ESP.getFreeHeap() / 1024));
  if (table) Out.printf("[%s] table %u devices, cats 0x%05lX\n", runRoleName(runRole), (unsigned)table->capacity(), (unsigned long)userCats);
}

static void drainHits(uint32_t now) {
  RxItem it;
  while (xQueueReceive(hitQueue, &it, 0) == pdTRUE) {
    if (!it.note_only) batch.add(it.s, now);
    if ((it.name_len || it.has_ap) && nPendingNames < 8) {
      bool send;
      if (it.what == NAME_POS || it.what == NAME_RID_MOVE || it.what == NAME_RID_OP) {
        // Live values (a drone's position changes every second): every 2 s per device and kind.
        uint8_t key[6];
        memcpy(key, it.s.addr, 6);
        key[0] ^= (uint8_t)(it.what << 4);
        send = liveNames.shouldSend(key, now);
      } else if (it.what != NAME_DEVICE || it.s.kind == KIND_LORA_MESHTASTIC || it.s.kind == KIND_LORA_MESHCORE) {
        // Once per (device, text) every few minutes: key on a hash of both. (Phones ask
        // for many networks; a Meshtastic node has an id, a name and a position.)
        uint32_t h = 2166136261u;
        for (int i = 0; i < 6; ++i) h = (h ^ it.s.addr[i]) * 16777619u;
        for (uint8_t i = 0; i < it.name_len; ++i) h = (h ^ (uint8_t)it.name[i]) * 16777619u;
        const uint8_t key[6] = {it.s.addr[0], it.s.addr[1], (uint8_t)h, (uint8_t)(h >> 8), (uint8_t)(h >> 16), (uint8_t)(h >> 24)};
        send = probeNames.shouldSend(key, now);
      } else {
        send = names.shouldSend(it.s.addr, now);
      }
      if (send) {
        Name& nm = pendingNames[nPendingNames++];
        memcpy(nm.addr, it.s.addr, 6);
        nm.kind = it.s.kind;
        nm.len = it.name_len;
        memcpy(nm.name, it.name, it.name_len + 1);
        nm.what = it.what;
        nm.has_ap = it.has_ap;
        if (it.has_ap) nm.ap = it.ap;
      }
    }
  }
}

// Management frames (beacons, probes) plus data frames (see onWifiData)
static void startPromisc() {
  wifi_promiscuous_filter_t filt = {.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA};
  esp_wifi_set_promiscuous_filter(&filt);
  esp_wifi_set_promiscuous_rx_cb(&onPromisc);
  esp_wifi_set_promiscuous(true);
}

// Frames to the master that never finish: the Wi-Fi driver drops them without a callback
// (esp-idf issue #19269; Long Range makes it far more likely). Each leaks a transmit
// buffer, and after a few every send is refused. Restarting ESP-NOW or even the whole
// Wi-Fi driver doesn't recover it cleanly (tested: the refusals continue, and memory
// leaks), so restart the board: back in the cluster within a few seconds.
// On a Long Range link at the edge of range (-88 to -94 dBm, Nov 9) the driver retries a
// frame many times at the slowest rate, and 1.5 s restarted a working node every minute or
// two. Long Range gets 5 s, like the classic boards; the normal link keeps 1.5 s.
static constexpr uint32_t kTxStuckMs = 3000;   // was 1.5 s: a Heltec doing LoRa + GPS + BLE tripped it ~4x a night
static constexpr uint32_t kTxStuckLrMs = 5000;
static void checkStuckTx(uint32_t now) {
  // Restart only when NOTHING has finished for the limit: frames still queued behind
  // ones that do finish (a busy radio) aren't stuck. `since` = when frames started
  // waiting, for tx_wait_max; `progress` = when the last one finished.
  static uint32_t since = 0, progress = 0, lastDone = 0;
  const uint32_t done = espLink.doneCount();
  if (!espLink.inFlight()) {
    if (since && now - since > txWaitMax) txWaitMax = now - since;
    since = 0;
    lastDone = done;
    return;
  }
  if (!since) { since = progress = now ? now : 1; lastDone = done; return; }
  if (done != lastDone) { lastDone = done; progress = now; }   // one finished: not stuck
  const bool lr = paired && espLink.peerLongRange(coreMac);
  if (now - progress < (lr ? kTxStuckLrMs : kTxStuckMs)) return;
  uint8_t ch = 0;
  wifi_second_chan_t sc;
  esp_wifi_get_channel(&ch, &sc);
  const ChannelSwitch& sw = lastChannelSwitch();
  const uint32_t sinceSwitch = sw.at_ms ? now - sw.at_ms : 0xFFFFFFFF;
  const uint32_t sinceSend = espLink.lastSendMs() ? now - espLink.lastSendMs() : 0xFFFFFFFF;
  const uint32_t sinceDone = espLink.lastDoneMs() ? now - espLink.lastDoneMs() : 0xFFFFFFFF;
  Out.printf("[link] %lu frames stuck in the Wi-Fi driver for %lu ms (Long Range %s, link %d dBm, heap %lu KB), restarting\n",
             (unsigned long)espLink.inFlight(), (unsigned long)(now - progress),
             lr ? "on" : "off", masterRssi, (unsigned long)(ESP.getFreeHeap() / 1024));
  Out.printf("[link] stuck context: radio on ch %u (link ch %u), last channel switch %lu ms ago (%u -> %u, %lu switches), "
             "last send %lu ms ago, last frame finished %lu ms ago, Bluetooth %s, waiting since %lu ms\n",
             ch, homeChannel, (unsigned long)sinceSwitch, sw.from, sw.to, (unsigned long)sw.count, (unsigned long)sinceSend,
             (unsigned long)sinceDone, bleOn ? "scanning" : "off", (unsigned long)(now - since));
  rtcStuckCtx[0] = kStuckCtxMagic;
  rtcStuckCtx[1] = ch;
  rtcStuckCtx[2] = homeChannel;
  rtcStuckCtx[3] = sinceSwitch;
  rtcStuckCtx[4] = ((uint32_t)sw.from << 8) | sw.to;
  rtcStuckCtx[5] = sinceSend;
  rtcStuckCtx[6] = sinceDone;
  rtcStuckCtx[7] = bleOn ? 1 : 0;
  rtcStuckCtx[8] = espLink.inFlight();
  rtcRestartTag = kStuckTxRestartTag;
  rtcStuckMs = now - progress;
  Serial.flush();
  delay(100);
  ESP.restart();
}

// C5 only: gives Bluetooth its share as blocks of full-time listening. Returns true while
// in a Bluetooth block (Wi-Fi must stay on the home channel). chans = Wi-Fi channels in use.
static bool bleShare(uint32_t now, uint64_t chans) {
#if SS_BLE_FULL_WINDOWS
  // C5: Bluetooth only hears with full-time scan windows (bletest, both boards: parked
  // with 35% windows 6-8 adverts in 20 s, full-time 300-460, hopping or not). So the
  // Bluetooth share is given as blocks of time instead: for duty% of each cycle Wi-Fi
  // stays on the home channel and Bluetooth listens full-time; the rest of the cycle
  // Bluetooth is off and Wi-Fi hops with the radio to itself. Parked Wi-Fi gets blocks
  // too: nonstop Bluetooth on the master cost its classic-ESP32 nodes a quarter of their
  // frames (unacknowledged while its radio was on Bluetooth), 4x the loss with it off.
  // The master keeps its Bluetooth blocks short: frames from nodes that arrive during one
  // go unacknowledged, so its share is what the cluster link loses (about a quarter of the
  // classic nodes' frames at nonstop Bluetooth). 15% still hears ~6x what 30% windows did.
  constexpr uint8_t kMasterBlePct = 15;
  const uint8_t duty = runRole == RUN_MASTER && cfg.ble_duty_pct > kMasterBlePct ? kMasterBlePct : cfg.ble_duty_pct;
  if (roleWantsBle() && duty > 0 && duty < 100) {
    constexpr uint32_t kCycleMs = 10000;
    static uint32_t cycleStart = 0;
    static uint8_t saidDuty = 0;
    const uint32_t park = kCycleMs / 100u * duty;  // 35% = 3.5 s of each 10 s
    if (now - cycleStart >= kCycleMs) cycleStart = now;
    if (saidDuty != duty) {
      saidDuty = duty;
      Out.printf("[ble] sharing the radio: Bluetooth full-time for %lu ms of each %lu s on ch %u, Wi-Fi %s the rest\n",
                 (unsigned long)park, (unsigned long)(kCycleMs / 1000), homeChannel,
                 chans && channelCount(chans) > 1 ? "hops" : "has the radio");
    }
    if (now - cycleStart < park) {
      if (chans) goHome();
      if (bleOffBand && !bleHeld && !queryBusy) { bleOffBand = false; ++bleBlocks; bleStart(); }
      return true;
    }
    if (!bleOffBand) { bleOffBand = true; bleStop(); }
  } else if (bleOffBand) {
    bleOffBand = false;   // plan changed: back to plain Bluetooth
    if (!bleHeld && !queryBusy) applyBleDuty();
  }
#else
  (void)now; (void)chans;
#endif
  return false;
}

// C5 nodes with Smart home on: 802.15.4 (Zigbee / Thread) gets the radio for a short
// block of each cycle, one channel per block. Blocks alternate between sweeping the 16
// channels and going back to the busiest one heard, so the networks around are found
// in a few minutes and then heard regularly. Wi-Fi stays home (and stops capturing)
// during a block; the master never does this, it keeps the link.
static bool zbWanted() {
  return runRole == RUN_NODE && paired && (catMask & catBit(CAT_SMARTHOME)) && zb::supported();
}
static void zbEnd() {
  if (!zb::listening()) return;
  zb::stop();
  if (roleWantsWifi()) esp_wifi_set_promiscuous(true);
}
static bool zbShare(uint32_t now) {
  constexpr uint32_t kCycleMs = 15000, kBlockMs = 1500;   // 10% of the radio
  static uint32_t cycleStart = 0;
  static bool tried = false;
  static uint8_t sweep = 0;
  if (!zbWanted()) { zbEnd(); return false; }
  if (!zb::ready()) {
    if (tried) return false;
    tried = true;
    const bool ok = zb::begin();
    Out.printf("[zb] 802.15.4 (Zigbee / Thread) listening %s\n", ok ? "ready: 1.5 s of each 15 s, receive only" : "FAILED to start");
    if (!ok) return false;
  }
  if (now - cycleStart >= kCycleMs) cycleStart = now;
  if (now - cycleStart < kBlockMs) {
    if (!zb::listening()) {
      goHome();
      esp_wifi_set_promiscuous(false);
      uint8_t ch = (uint8_t)(k154First + sweep);
      if (zbBlocks & 1) {   // every other block: the busiest channel so far
        uint32_t best = 0;
        for (uint8_t c = k154First; c <= k154Last; ++c)
          if (zb::heardOn(c) > best) { best = zb::heardOn(c); ch = c; }
      }
      if (!(zbBlocks & 1)) sweep = (uint8_t)((sweep + 1) % (k154Last - k154First + 1));
      zb::listen(ch);
      ++zbBlocks;
    }
    return true;
  }
  zbEnd();
  return false;
}
static void zbSink(const Sighting& s, const char* name, uint8_t len) {
  if (catMask & catBit(s.category)) enqueue(s, name, len);
}

static void hop(uint32_t now) {
  const uint64_t chans = roleWantsWifi() ? cfg.channel_mask : 0;
  // A node doesn't leave the master's channel while frames to it are still going out
  // (leaving with Long Range frames waiting is the suspect for frames that never finish).
  // checkStuckTx() clears the link if they truly hang.
  const bool sending = runRole == RUN_NODE && espLink.inFlight();
  if (bleShare(now, chans)) { zbEnd(); return; }   // C5: Bluetooth's block, Wi-Fi stays home
  if (zbShare(now)) return;                          // C5 node: 802.15.4's block, Wi-Fi stays home
  if (chans && !sending && (int32_t)(now - lastHop) >= (int32_t)cfg.dwell_ms) {
    const uint8_t ch = nextChannel(chans, &hopCursor);
    if (ch && ch != curChannel && setRadioChannel(ch)) curChannel = ch;
    lastHop = now;
  } else if (!chans) {
    goHome();
  }
}

// One radio does Wi-Fi and Bluetooth by taking turns, and while BLE scans the node
// can't hear ESP-NOW. Around each exchange with the master: stop BLE, send, listen
// for the reply, then scan again.
static void talkToMaster(void (*send)(), uint32_t listen_ms = kListenWindowMs) {
  // Bluetooth pauses for the master's reply only while looking for a master, at 100%
  // Bluetooth, or on a C5 (blocks). Otherwise it keeps running: restarting it every second
  // left a Heltec (S3) scan "on" 93% of the time yet hearing ~25 adverts/min, against
  // ~500/min uninterrupted at the same 35% (bletest case I). Part-time windows leave the
  // radio free for the reply.
  const bool scanning = roleWantsBle() && cfg.ble_duty_pct > 0 && !queryBusy &&
                        (!paired || cfg.ble_duty_pct >= 100 || SS_BLE_FULL_WINDOWS);
  if (scanning) { bleHeld = true; if (bleOn) ++bleTalkStops; bleStop(); }
  // Otherwise Bluetooth steps aside only while the frames are leaving (until the driver
  // reports them sent, a few ms), then carries on. Sending with Bluetooth running made
  // esp-idf #19269 (a frame stuck in the driver, node restarts) several times as common
  // on a Heltec: about 1 per 1.7 h vs 1 per 5 h with Bluetooth paused.
  const bool briefPause = !scanning && roleWantsBle() && cfg.ble_duty_pct > 0 && !queryBusy && bleOn;
  if (briefPause) { bleHeld = true; ++bleTalkStops; bleStop(); }
  send();
  if (briefPause) {
    // Bluetooth stays off until the frames have actually gone (it came back after 50 ms
    // regardless, and the stuck frames were all still waiting with it scanning).
    const uint32_t s0 = millis();
    while (espLink.inFlight() && millis() - s0 < 300) delay(1);
    bleHeld = false;
    bleStart();
  }
  const uint32_t t0 = millis();
  RxPacket p;
  configAtMs = 0;
  while (millis() - t0 < listen_ms) {
    while (espLink.poll(p)) nodeHandlePacket(p);
    // The master's answer is in (the frames it sends with it follow within a few ms)
    if (paired && configAtMs && millis() - configAtMs >= 40) break;
    delay(2);
  }
  // Still looking for the master: keep Bluetooth off, so a late WELCOME isn't missed
  if (scanning) { bleHeld = !paired; if (paired) applyBleDuty(); }
}

// Is a heartbeat due? With 300 ms of slack: the report cycle (every 5 s) and the heartbeat
// (every 5 s) drift, and a cycle a few ms early skipped the heartbeat to the next one, so it
// went out every 10 s and a node looked "quiet" (8 s with no CONFIG) about every 13 s.
static constexpr uint32_t kBeatSlackMs = 300;
static bool beatDue(uint32_t now) {
  const bool quiet = paired && cfg.cfg_version && (int32_t)(now - lastCoreContact) > (int32_t)kQuietCheckMs;
  const uint32_t every = !cfg.cfg_version ? kUnconfiguredBeatMs : quiet ? kQuietBeatMs : kHeartbeatEveryMs;
  return now - lastHeartbeat + kBeatSlackMs >= every;
}

static void flushAndBeat() {
  const uint32_t now = millis();
  // Until the master's CONFIG arrives, check in every second (each heartbeat gets a
  // CONFIG back), then every 5 s. Heartbeat first, so a busy batch can't crowd it out.
  if (beatDue(now)) { lastHeartbeat = now; sendHeartbeat(); }
  flushReports(now);
}

static void loopNode(uint32_t now) {
  checkStuckTx(now);
  RxPacket p;
  while (espLink.poll(p)) nodeHandlePacket(p);

  if (unpaired) {
    // No cluster key: ask to join every 1.5 s and listen for a master's offer.
    if (nodePair.done()) {
      prefs.putString("key", nodePair.key());
      prefs.putBytes("core", nodePair.master(), 6);
      prefs.putUChar("lch", homeChannel);   // the master's channel
      Out.println("[pair] key saved, restarting into the cluster");
      Serial.flush();
      delay(200);
      ESP.restart();
    }
    if (!nodePair.hasOffer(now) && !nodePair.blinking(now)) searchLinkChannel(now);   // stay put once a master answers
    goHome();
    static uint32_t lastAsk = 0;
    if (now - lastAsk >= 1500) { lastAsk = now; talkToMaster(&pairRequestNow, 300); }
    batch.clear();
    return;
  }

  // The radio can't send at all (every frame refused before it leaves): waiting out the
  // 20 s and the 60 s after it only stretches the outage. A restart clears it in ~2 s.
  if (espLink.failStreak() >= 12) {
    Out.printf("[node] the radio stopped sending (%lu failures in a row, last %s, in flight %lu, heap %lu KB), restarting\n",
               (unsigned long)espLink.failStreak(), esp_err_to_name(espLink.lastSendError()),
               (unsigned long)espLink.inFlight(), (unsigned long)(ESP.getFreeHeap() / 1024));
    rtcRestartTag = kStuckTxRestartTag;
    Serial.flush();
    delay(100);
    ESP.restart();
  }
  if (moveTo && (int32_t)(now - moveAt) >= 0) {   // the cluster is moving: follow
    applyLinkChannel(moveTo, now);
    lastCoreContact = now;   // give the master a moment to arrive
  }
  // Signed: a packet handled during this pass can set lastCoreContact a little after `now`.
  if (paired && (int32_t)(now - lastCoreContact) > (int32_t)kCoreLostMs) {
    ++linkLosses;
    quietNow = false;   // the check-ins didn't reach it
    lostSince = now;
    uint8_t realCh = 0;
    wifi_second_chan_t sc;
    esp_wifi_get_channel(&realCh, &sc);
    Out.printf("[node] lost master after %lus up (link %d dBm, ch %u (radio on %u), heap %lu KB, link frames in %lu, Wi-Fi frames %lu, not delivered %lu, send failures %lu (%lu in a row, last %s), in flight %lu), re-pairing\n",
               (unsigned long)(now / 1000), masterRssi, curChannel, realCh, (unsigned long)(ESP.getFreeHeap() / 1024),
               (unsigned long)espLink.rxCount(), (unsigned long)wifiFrames, (unsigned long)espLink.notDelivered(),
               (unsigned long)espLink.sendFailures(), (unsigned long)espLink.failStreak(),
               espLink.lastSendError() ? esp_err_to_name(espLink.lastSendError()) : "none", (unsigned long)espLink.inFlight());
    paired = false;
    nodeDefaultConfig();
    edgeLoss = masterRssi > -127 && masterRssi <= kEdgeRssi;
    if (edgeLoss)
      Out.printf("[node] weak link (%d dBm): at the edge, waiting %lu s before restarting\n", masterRssi,
                 (unsigned long)(kNoMasterRebootMs / 1000));
  }
  if (!paired) {
    if (!lostSince) lostSince = now;
    // Bluetooth scanning shares the radio: while looking for the master, listen only
    // for it, so a WELCOME that comes a little late still lands.
    if (!bleHeld) { bleHeld = true; bleStop(); }
    // Alone too long: something in the radio stack is stuck. A restart has always
    // brought it back, so do it ourselves (reported as "no_master" afterwards).
    {  // while looking: is the radio hearing anything at all? (once a minute)
      static uint32_t lastLook = 0, rx0 = 0, wf0 = 0, na0 = 0;
      if (now - lostSince < 1000) { lastLook = now; rx0 = espLink.rxCount(); wf0 = wifiFrames; na0 = espLink.notDelivered(); }
      else if (now - lastLook >= 60000) {
        uint8_t realCh = 0;
        wifi_second_chan_t sc;
        esp_wifi_get_channel(&realCh, &sc);
        Out.printf("[node] still looking for the master: last minute, link frames in %lu, Wi-Fi frames %lu, hellos not delivered %lu, radio on ch %u\n",
                   (unsigned long)(espLink.rxCount() - rx0), (unsigned long)(wifiFrames - wf0),
                   (unsigned long)(espLink.notDelivered() - na0), realCh);
        lastLook = now; rx0 = espLink.rxCount(); wf0 = wifiFrames; na0 = espLink.notDelivered();
      }
    }
    const bool quick = !edgeLoss && rtcNoMasterRuns < kNoMasterQuickTries;
    const uint32_t giveUp = quick ? kNoMasterQuickMs : kNoMasterRebootMs;
    if (now - lostSince > giveUp) {
      ++rtcNoMasterRuns;
      // Still at the edge after the restart: no quick restarts then either.
      if (edgeLoss && rtcNoMasterRuns < kNoMasterQuickTries) rtcNoMasterRuns = kNoMasterQuickTries;
      Out.printf("[node] no master for %lu s, restarting (try %lu)\n", (unsigned long)(giveUp / 1000), (unsigned long)rtcNoMasterRuns);
      rtcRestartTag = kSelfRestartTag;
      Serial.flush();
      delay(100);
      ESP.restart();
    }
    // Look for it on each link channel in turn (it may have moved), setting the radio
    // each time (not just our idea of it).
    searchLinkChannel(now);
    goHome();
    if (now - lastHello >= kHelloEveryMs) { lastHello = now; talkToMaster(&sendHello, kHelloListenMs); }
    batch.clear();  // nothing to report to yet
    return;
  }
  if (bleHeld && !queryBusy) { bleHeld = false; applyBleDuty(); }   // found the master again: scan as planned
  {
    // Bluetooth scan should be running but isn't (seen on a C5 node hopping 5 GHz: no BLE
    // adverts at all for an hour). Start it again, and count it so the status shows it.
    static uint32_t lastCheck = 0;
    if (now - lastCheck >= 5000) {
      lastCheck = now;
      if (roleWantsBle() && cfg.ble_duty_pct > 0 && !bleHeld && !queryBusy && !bleOffBand && !NimBLEDevice::getScan()->isScanning()) {
        ++bleRestarts;
        uint8_t ch = 0;
        wifi_second_chan_t sc;
        esp_wifi_get_channel(&ch, &sc);
        Out.printf("[ble] scan wasn't running (Wi-Fi on ch %u), starting it again (%lu so far)\n", ch, (unsigned long)bleRestarts);
        applyBleDuty();
      }
    }
  }
  zb::poll(&zbSink, rssiFloor);
  // Quiet master: check in every second (with a longer listen) until it answers
  const bool quiet = paired && cfg.cfg_version && (int32_t)(now - lastCoreContact) > (int32_t)kQuietCheckMs;
  if (quiet && !quietNow) {
    quietNow = true;
    ++quietChecks;
    // (counted, not logged: the status's "quiet" shows how often)
  }
  if (now - lastReport >= cfg.report_ms || (batch.full() && now - lastReport >= kMinReportGapMs) ||
      (quiet && now - lastReport >= kQuietBeatMs)) {
    zbEnd();   // the radio back to Wi-Fi alone while talking to the master
    goHome();
    talkToMaster(&flushAndBeat, beatDue(now) ? (quiet ? kQuietListenMs : kBeatListenMs) : kListenWindowMs);
    lastReport = now;
    lastHop = millis();
    return;
  }
  hop(now);
}

static void loopTable(uint32_t now) {
  phaseMark = passStartMs = millis();
  if (runRole == RUN_MASTER) {
    RxPacket p;
    // Up to 16 a pass normally; while shedding a flood (cheap) drain more, so the queue
    // from the nodes doesn't overflow.
    bool wasOver = false;
    for (int i = 0; i < 64; ++i) {
      if (i >= 16 && !overBudget()) break;
      const uint32_t t0 = micros();
      if (!espLink.poll(p)) { rxUs[RXC_POLL] += micros() - t0; break; }
      const uint32_t t1 = micros();
      rxUs[RXC_POLL] += t1 - t0;
      Header hh;
      const uint8_t* hp;
      size_t hn;
      const uint8_t ty = decodeFrame(p.data, p.len, hh, &hp, &hn) ? hh.type : 0;
      masterHandlePacket(p, now);
      const RxCost c = ty == MSG_HEARTBEAT ? RXC_HB : ty == MSG_SIGHTINGS ? RXC_SIGHT : RXC_OTHER;
      rxUs[c] += micros() - t1;
      ++rxN[c];
      if (!wasOver && overBudget()) { wasOver = true; ++rxOverBudget; }
    }
    if (shedSightings != shedLogged && now - shedLogAt >= 10000) {
      Out.printf("[master] flood: skipped %lu sighting frames (%lu sightings) so far to keep up with the nodes\n",
                 (unsigned long)shedFrames, (unsigned long)shedSightings);
      shedLogged = shedSightings;
      shedLogAt = now;
    }
    masterPair.poll(now, clusterKey.c_str());
    bool wasOnline[kMaxNodes];
    for (int i = 0; i < kMaxNodes; ++i) wasOnline[i] = nodes.at(i).used && nodes.at(i).online;
    nodes.sampleLoss(now);
    linkTick(now);
    if (nodes.expire(now, kNodeTimeoutMs)) {
      needAssign = true;
      for (int i = 0; i < kMaxNodes; ++i) {
        const NodeInfo& n = nodes.at(i);
        if (!wasOnline[i] || n.online) continue;
        char t[kDashAlertText + 1];
        snprintf(t, sizeof(t), "Node %04X stopped answering", n.id);
        dashAlerts.note(1, CAT_NONE, t, now);
        Out.printf("[master] node %04X stopped answering (up %lus, link %d dBm, heap %u KB)\n", n.id,
                   (unsigned long)n.hb.uptime_s, n.link_rssi, n.hb.heap_kb);
        if (g_jsonOn) Out.printf("{\"t\":\"node\",\"event\":\"lost\",\"id\":\"%04X\",\"up\":%lu}\n", n.id,
                                 (unsigned long)n.hb.uptime_s);
      }
    }
    if (needAssign) reassign();
    xferTick(now);
  }
  phaseEnd(LP_RADIO);
  if (now - lastReport >= cfg.report_ms || (batch.full() && now - lastReport >= kMinReportGapMs)) {
    flushReports(now);
    lastReport = now;
  }
  phaseEnd(LP_REPORT);
  if (now - lastMaintain >= 1000) {
    lastMaintain = now;
    table->maintain(now);
    follow.update(*table, now);
#ifdef SS_GPS
    {  // this board's own GPS (a Heltec as the master)
      double la, lo;
      uint32_t t;
      if (gps.state(now) >= GPS_FIX_2D && gps.position(la, lo)) logger::setPosition((int32_t)(la * 1e7), (int32_t)(lo * 1e7), now);
      if (gps.utc(now, t)) logger::setClock(t, now);
    }
#endif
    FollowAlert fa;
    while (follow.poll(fa)) emitFollow(*table, fa);
  }
  pollSpamEvents(*table);
  phaseEnd(LP_MAINTAIN);
  logger::poll(now);
  phaseEnd(LP_LOG);
  if (runRole == RUN_STANDALONE) hop(now);  // a master never leaves the home channel
  else if (runRole == RUN_MASTER) bleShare(now, 0);   // its own Bluetooth, in blocks (C5)
}



#if defined(SS_HAS_DISPLAY) && !defined(SS_DISPLAY_TEMBED)
// Heltec as a node: the master's screen rules. OFF / STEALTH: dark, a short press of BOOT
// (PRG) wakes it for a while (its auto-off, or 30 s). Auto-off: dark after so long with no
// press. Standalone or master, its own "screen on|off" decides as before.
static uint32_t scrPoke = 0, scrAwakeUntil = 0;
static void heltecPoke(uint32_t now) {
  scrPoke = now;
  const uint32_t a = screenAutoMs(cfg.screen_auto);
  scrAwakeUntil = now + (a ? a : 30000);
}
static void heltecScreen(uint32_t now) {
  if (runRole != RUN_NODE || !cfg.cfg_version) return;
  const bool forced = cfg.node_flags & (NF_DISPLAY_OFF | NF_STEALTH);
  const uint32_t autoMs = screenAutoMs(cfg.screen_auto);
  bool on = true;
  if (forced) on = (int32_t)(scrAwakeUntil - now) > 0;
  else if (autoMs) on = now - scrPoke < autoMs;
  if (on != display::isOn()) display::setOn(on);
}
#endif

void loop() {
  const uint32_t now = millis();
  usbWatch(now);
  bleMinuteTick(now);
#ifdef SS_DISPLAY_TEMBED
  display::tick(now);   // jog wheel and buttons: page flips feel instant
  if (display::huntBle() != huntBleFull) {   // HUNT on a Bluetooth device started / stopped
    huntBleFull = display::huntBle();
    applyBleDuty();
  }
#endif
#ifdef SS_SUBGHZ
  {  // sub-GHz bursts go to the device list as one row per band (Sub-GHz category)
    SubGhzBurst b;
    while (subghz::nextBurst(b))
      if (catMask & catBit(CAT_SUBGHZ)) enqueue(subGhzSighting(b.band, b.peak), nullptr, 0);
    subghz::TpmsHeard t;   // tire sensors: one device each, by its fixed ID
    while (subghz::nextTpms(t)) {
      if (!(catMask & catBit(CAT_VEHICLE))) continue;
      char name[kMaxName + 1];
      const uint8_t nl = tpmsName(t.r, name, sizeof(name));
      enqueue(tpmsSighting(t.r, t.rssi, t.band), name, nl);
    }
  }
#endif
#if defined(SS_STATUS_LED)
  // One plain LED (the Stamp-C5's blue one on G28): the same signals as the RGB LED below,
  // as blink patterns. Identify = twice a second, waiting to be paired / pairing open =
  // a short blip every 2 s. (A single small LED flashing 4x a second was easy to miss.)
  {
    static int8_t last = -1;
    bool on = false;
    if ((int32_t)(identifyUntil - now) > 0 || (unpaired && nodePair.blinking(now))) on = (now / 250) % 2;
    else if (unpaired) on = now % 2000 < 200;
    else if (runRole == RUN_MASTER && masterPair.active(now)) on = now % 2000 < 200;
    // Paired and running: steady on, or dark in stealth (the node's SCREEN setting on the
    // master is its LED: OFF = stealth; IDENTIFY still flashes)
    else if (runRole == RUN_NODE && paired) on = !(cfg.cfg_version && (cfg.node_flags & NF_DISPLAY_OFF));
    if ((int8_t)on != last) {
      if (last < 0) pinMode(SS_STATUS_LED, OUTPUT);
      last = (int8_t)on;
      digitalWrite(SS_STATUS_LED, on == SS_STATUS_LED_ON);
    }
  }
#elif !defined(SS_HAS_DISPLAY) && defined(RGB_BUILTIN)
  // A board without a screen talks through its RGB LED:
  //   fast white  identify, or the master's IDENTIFY while pairing ("this one")
  //   slow blue   unpaired: waiting to be paired
  //   slow green  master: pairing open (ADD NODE)
  {
    static uint32_t lastColor = 0xFFFFFFFF;
    uint32_t color = 0;
    if ((int32_t)(identifyUntil - now) > 0 || (unpaired && nodePair.blinking(now))) color = (now / 250) % 2 ? 0xFFFFFF : 0;
    else if (unpaired) color = (now / 600) % 2 ? 0x000040 : 0;
    else if (runRole == RUN_MASTER && masterPair.active(now)) color = (now / 600) % 2 ? 0x004000 : 0;
    else if (runRole == RUN_NODE && paired && !(cfg.cfg_version && (cfg.node_flags & NF_DISPLAY_OFF)))
      color = 0x000800;   // running: dim green, or dark in stealth (SCREEN OFF on the master)
    if (color != lastColor) {
      lastColor = color;
      rgbLedWrite(RGB_BUILTIN, (color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF);
    }
  }
#endif
  // BOOT held 5 s: a node forgets its master and waits to be paired again; a master
  // opens pairing (ADD NODE without the page).
#if !defined(SS_V8) && !defined(SS_STATUS_LED)   // V8: GPIO 28 is its activity LED, pairing is on the screen.
                                                 // Stamp-C5: G28 drives the blue LED (no button to hold)
  if (runRole != RUN_STANDALONE) {
    static uint32_t downSince = 0;
    static bool fired = false;
    if (digitalRead(pairing::bootPin()) == LOW) {
      if (!downSince) downSince = now ? now : 1;
      if (!fired && now - downSince > 5000) {
        fired = true;
        if (runRole == RUN_NODE && !unpaired) unpairAndRestart();
        else if (runRole == RUN_MASTER) masterPair.start(now);
      }
    } else {
#if defined(SS_HAS_DISPLAY) && !defined(SS_DISPLAY_TEMBED)
      if (downSince && !fired && now - downSince > 40 && now - downSince < 1500) heltecPoke(now);   // a short press: screen on
#endif
      downSince = 0;
      fired = false;
    }
  }
#endif
#if defined(SS_HAS_DISPLAY) && !defined(SS_DISPLAY_TEMBED)
  heltecScreen(now);
#endif
  uint32_t t0 = millis();
  handleSerial(now);
#ifdef SS_GPS
  gpsPoll(now);
  gpsWatchTick(now);
#endif
  phaseMs[LP_SERIAL] += millis() - t0; t0 = millis();
  if (apActive) portal::loop();
  phaseMs[LP_WEB] += millis() - t0; t0 = millis();
  drainHits(now);
  phaseMs[LP_HITS] += millis() - t0;
  if (runRole == RUN_NODE) loopNode(now);
  else loopTable(now);
#ifdef SS_V8
  {
    const uint32_t s0 = millis();
    v8Screen(now);
    phaseMs[LP_SCREEN] += millis() - s0;
    static uint32_t lastBatt = 0;
    if (now - lastBatt >= 30000) { lastBatt = now; battPct = v8::batteryPercent(); cyd::setBattery(battPct); }
  }
#endif
  if (queryDone) {
    queryDone = false;
    Out.println(queryJson);
    if (queryName.len && table) table->setName(queryName);
    askLast = askNext;
  }
  if (ringDone) {   // RING finished: a node tells the master, the master (or standalone) shows it
    ringDone = false;
    Out.printf("[ring] %s\n", ringResultName(ringEv.channel));
    if (runRole == RUN_NODE) {
      uint8_t buf[32];
      if (paired) espLink.send(coreMac, MSG_EVENT, myId, buf, encodeEvent(ringEv, buf, sizeof(buf)));
    } else {
      emitEvent(ringEv, runRole == RUN_MASTER ? kLocalSlot : -1);
    }
  }
  if (inspectReady && now - inspectLastMs >= 250) {
    InspectBuf h;
    portENTER_CRITICAL(&inspectMux);
    h = inspectHit;
    inspectReady = false;
    portEXIT_CRITICAL(&inspectMux);
    inspectLastMs = now;
    Out.print("{\"t\":\"adv\",\"m\":");
    jsonMac(h.mac);
    Out.printf(",\"r\":%d,\"rnd\":%s,\"cn\":%s,\"p\":\"", h.rssi, h.random ? "true" : "false", h.connectable ? "true" : "false");
    for (uint8_t i = 0; i < h.len; ++i) Out.printf("%02X", h.data[i]);
    Out.println("\"}");
  }
  if (now - lastStatus >= kStatusEveryMs) {
    lastStatus = now;
#ifdef SS_HAS_DISPLAY
    static uint32_t lastBatt = 0;
    if (now - lastBatt >= 30000) { lastBatt = now; battPct = readBattery(); }
    {
      display::Info di;
      di.role = runRole == RUN_NODE ? "NODE" : runRole == RUN_MASTER ? "MASTER" : "STANDALONE";
      di.paired = paired;
      di.master_id = paired ? nodeIdFromMac(coreMac) : 0;
      di.link_rssi = masterRssi;
      di.configured = cfg.cfg_version != 0;
      di.ble_duty = roleWantsBle() ? cfg.ble_duty_pct : 0;
      di.wifi_channels = roleWantsWifi() ? channelCount(cfg.channel_mask) : 0;
#ifdef SS_LORA
      const lora::Stats ls = lora::stats();
      di.lora = lora::ready() && (catMask & catBit(CAT_LORA));
      di.lora_on = ls.listening;
      di.lora_packets = ls.packets;
#endif
      di.sent = runRole == RUN_NODE ? sightingsSent : (table ? table->countNowAll(now) : 0);
      di.session = table ? table->totalAll() : 0;
      di.nodes_online = nodes.onlineCount();
      di.battery_pct = battPct <= 100 ? battPct : 255;
      di.usb = battPct == 254;
      di.gps = gpsState(now);
#ifdef SS_GPS
      di.gps_sats = gps.sats();
#endif
      di.uptime_s = now / 1000;
      di.label = nodeLabel;
      di.identify = (int32_t)(identifyUntil - now) > 0 || (unpaired && nodePair.blinking(now));
      if (unpaired) {
        di.pair = nodePair.hasOffer(now) ? 2 : 1;
        di.pair_code = nodePair.code();
        di.pair_master = nodePair.offerFrom();
      } else if (runRole == RUN_MASTER && masterPair.active(now)) {
        di.pair = 3;
      }
      display::update(di);
    }
#endif
    const uint32_t o0 = millis();
    emitStatus(now);
    if (table) emitDeviceList(*table, now);
    phaseMs[LP_OUTPUT] += millis() - o0;
  }
  {  // the memory report once, 30 s after starting (the logger catches it; boot lines come too early)
    static bool memShown = false;
    if (!memShown && now > 30000) { memShown = true; memReport(); }
    static uint32_t failsShown = 0;
    if (allocFails != failsShown && now - lastFailLog > 5000) {
      failsShown = allocFails;
      lastFailLog = now;
      Out.printf("[mem] allocation failed (%lu so far): %lu bytes, caps 0x%lx, in %s; free %lu, largest block %lu\n",
                 (unsigned long)failsShown, (unsigned long)allocFailSize, (unsigned long)allocFailCaps,
                 allocFailFn ? allocFailFn : "?", (unsigned long)ESP.getFreeHeap(),
                 (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
  }
  // Master or standalone: the radio always hears something on channel 6 (beacons, the
  // nodes). Nothing at all for 90 s means Wi-Fi didn't start properly (seen once right
  // after flashing, with memory tight). A restart has fixed it, so do that.
  if (runRole != RUN_NODE) {
    static uint32_t lastFrames = 0, lastChange = 0;
    if (wifiFrames != lastFrames || !lastChange) { lastFrames = wifiFrames; lastChange = now ? now : 1; }
    else if (now - lastChange > kRadioDeadMs) {
      Out.printf("[wifi] radio heard nothing for %lu s (free memory %lu), restarting\n", (unsigned long)(kRadioDeadMs / 1000),
                 (unsigned long)ESP.getFreeHeap());
      rtcRestartTag = kRadioRestartTag;
      Serial.flush();
      delay(100);
      ESP.restart();
    }
  }
  if (runRole == RUN_MASTER) {
    const uint32_t pass = millis() - now;
    if (pass > loopMaxMs) loopMaxMs = pass;
    uint8_t worst = 0;
    for (uint8_t i = 1; i < LP_COUNT; ++i)
      if (phaseMs[i] > phaseMs[worst]) worst = i;
    const uint32_t lowKb = ESP.getMinFreeHeap() / 1024;
    if (!heapLowKb || lowKb < heapLowKb) {
      if (heapLowKb && lowKb + 2 <= heapLowKb && lowKb < 40)
        Out.printf("[mem] free memory low point now %lu KB (was %lu), in a %lu ms pass, longest part %s; "
                   "now free %lu, largest block %lu, PSRAM free %lu KB\n",
                   (unsigned long)lowKb, (unsigned long)heapLowKb, (unsigned long)pass, kPhaseNames[worst],
                   (unsigned long)ESP.getFreeHeap(), (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                   (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
      heapLowKb = lowKb;
      heapLowAt = millis();
      heapLowPhase = worst;
    }
    if (pass > kSlowPassMs) {
      ++slowPasses;
      ++slowBy[worst];
      static uint32_t lastSlowLog = 0;
      if (millis() - lastSlowLog > 5000) {
        lastSlowLog = millis();
        char b[160];
        size_t o = snprintf(b, sizeof(b), "[master] slow pass %lu ms:", (unsigned long)pass);
        for (uint8_t i = 0; i < LP_COUNT && o < sizeof(b) - 20; ++i)
          if (phaseMs[i]) o += snprintf(b + o, sizeof(b) - o, " %s %lu", kPhaseNames[i], (unsigned long)phaseMs[i]);
        Out.println(b);
      }
    }
  }
  memset(phaseMs, 0, sizeof(phaseMs));
  delay(1);
}
