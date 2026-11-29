// Contour Next One -> Nightscout bridge for ESP32-C3 (SuperMini)
//
// The meter implements the standard Bluetooth SIG Glucose Profile (service 0x1808).
// Flow: scan -> connect -> pair/encrypt (6-digit PIN shown on meter on first pairing)
//       -> subscribe to Glucose Measurement / Context / RACP
//       -> ask RACP for records newer than the last uploaded sequence number
//       -> disconnect -> upload new readings to Nightscout over Wi-Fi.
//
// Setup: Wi-Fi via Improv (USB serial, e.g. ESP Web Tools) or the "contour-bridge-setup" hotspot,
// everything else via the web page at http://contour-bridge.local (or 192.168.4.1 on the hotspot).

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <NimBLEDevice.h>
#include <mbedtls/md.h>
#include <time.h>
#include <deque>
#include <vector>

#include "improv.h"
#include "web_page.h"

#define FW_NAME "Contour Bridge"
#define FW_VERSION "1.4.0"
#define DEVICE_NAME "contour-bridge"         // hostname + mDNS name
#define AP_SSID "contour-bridge-setup"       // open setup hotspot
#define STATUS_LED_PIN 8                     // SuperMini onboard LED (active low)
#define AP_FALLBACK_MS 30000                 // start hotspot if Wi-Fi hasn't connected after this long
#define DEFAULT_TZ "UTC0"

// ---------- BLE UUIDs (Glucose Profile) ----------
static const NimBLEUUID UUID_GLUCOSE_SVC((uint16_t)0x1808);
static const NimBLEUUID UUID_MEASUREMENT((uint16_t)0x2A18);
static const NimBLEUUID UUID_CONTEXT((uint16_t)0x2A34);
static const NimBLEUUID UUID_RACP((uint16_t)0x2A52);

// ---------- Types ----------
struct Reading {
  uint16_t seq = 0;
  time_t ts = 0;        // UTC epoch seconds
  float mgdl = NAN;     // NAN = skipped record (only advances the record position)
  uint8_t sampleLoc = 0;
  uint16_t status = 0;  // sensor status annunciation
  uint8_t meal = 0;     // from context: 1 before, 2 after, 3 fasting, 4 casual, 5 bedtime
  int32_t corrSec = 0;  // seconds subtracted to correct the meter's clock error
};

struct Config {
  String ssid, pass;
  String nsUrl, nsSecret;
  String tz = DEFAULT_TZ;
  bool treat = true, mbg = false;
  int backfill = 48;
  String meterAddr, meterName;  // empty = auto (first Contour found)
  String alertUrl;              // webhook for clock-drift alerts (e.g. n8n); empty = off
  int alertMin = 10;            // alert when the meter clock is off by at least this many minutes
};

// An alert waiting to go out (sent in the Bluetooth-off window, like uploads).
struct PendingAlert {
  bool pending = false;
  String event, message;
  int offsetMin = 0;
};

struct FoundDevice {
  String addr, name;
  int rssi;
  bool glucose;
};

// ---------- Shared state ----------
static SemaphoreHandle_t gLock;        // protects the shared state below
static SemaphoreHandle_t gSerialLock;  // keeps log lines and Improv packets from interleaving
static Config cfg;
static Preferences prefs;    // runtime state (record position)
static Preferences cfgStore; // settings
static WebServer web(80);
static DNSServer dns;

// Per-sync bookkeeping. Readings go straight from the BLE callback into gQueue (no big temporary list,
// which fragmented the heap badly enough to break the TLS handshake).
struct SessionInfo {
  int32_t last = -1, corr = 0, maxOldSeq = -1;
  int backfill = 0, added = 0, skipped = 0, old = 0;
  bool clockOk = false;
  time_t now = 0;
  uint16_t firstSeq = 0xFFFF, lastSeen = 0;
};
static SessionInfo gSess;
static volatile bool gBleBusy = false;  // uploads wait while the meter is connected (BLE needs the memory)
static std::deque<Reading> gQueue;

static volatile bool gRacpDone = false;
static volatile uint8_t gRacpCode = 0;
static volatile uint32_t gLastRx = 0;

static NimBLEConnInfo* gPinConn = nullptr;  // non-null while the meter waits for a PIN
static volatile bool gFreshPairing = false;

static volatile bool gDiscoverReq = false, gDiscoverAll = false, gDiscovering = false;
static std::vector<FoundDevice> gDiscovered;

static String gState = "starting";
static String gLastReading = "-";
static String gLastSync = "never";
static String gLog[24];
static int gLogHead = 0;

static String gPinResult;
static volatile int gMeterCount = -1;
static volatile bool gCountDone = false;
static volatile bool gDeleteReq = false;
static volatile int32_t gMeterClockOffset = 0;
static PendingAlert gAlert;
static String gClockStatus = "not checked yet";  // meter clock minus real time, seconds (this connection)
static bool gApActive = false;
static uint32_t gStaBeganAt = 0, gConnectedSince = 0, gLastStaRetry = 0;
static String gSecretHash;
static bool gSecretIsToken = false;

// ---------- Helpers ----------
static void serialWrite(const uint8_t* d, size_t n) {
  xSemaphoreTake(gSerialLock, portMAX_DELAY);
  Serial.write(d, n);
  xSemaphoreGive(gSerialLock);
}

static void logf(const char* fmt, ...) {
  char buf[200];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  char stamp[24];
  time_t now = time(nullptr);
  if (now > 1700000000) {
    struct tm lt;
    localtime_r(&now, &lt);
    strftime(stamp, sizeof stamp, "%H:%M:%S", &lt);
  } else {
    snprintf(stamp, sizeof stamp, "+%lus", (unsigned long)(millis() / 1000));
  }
  String line = String(stamp) + " " + buf;
  xSemaphoreTake(gSerialLock, portMAX_DELAY);
  Serial.println(line);
  xSemaphoreGive(gSerialLock);
  xSemaphoreTake(gLock, portMAX_DELAY);
  gLog[gLogHead] = line;
  gLogHead = (gLogHead + 1) % 24;
  xSemaphoreGive(gLock);
}

static void setState(const char* s) {
  xSemaphoreTake(gLock, portMAX_DELAY);
  gState = s;
  xSemaphoreGive(gLock);
}

static String isoUtc(time_t t) {
  struct tm g;
  gmtime_r(&t, &g);
  char b[32];
  strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%S.000Z", &g);
  return b;
}

static String sha1Hex(const String& s) {
  uint8_t out[20];
  mbedtls_md_context_t ctx;
  mbedtls_md_init(&ctx);
  mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), 0);
  mbedtls_md_starts(&ctx);
  mbedtls_md_update(&ctx, (const uint8_t*)s.c_str(), s.length());
  mbedtls_md_finish(&ctx, out);
  mbedtls_md_free(&ctx);
  char hex[41];
  for (int i = 0; i < 20; i++) sprintf(hex + i * 2, "%02x", out[i]);
  return hex;
}

// Nightscout access tokens look like "<subject>-<16 hex chars>"; anything else is treated as API_SECRET.
static bool looksLikeToken(const String& s) {
  if (s.length() < 18 || s[s.length() - 17] != '-') return false;
  for (size_t i = s.length() - 16; i < s.length(); i++)
    if (!isxdigit((unsigned char)s[i])) return false;
  return true;
}

// IEEE-11073 16-bit SFLOAT
static bool sfloat(uint16_t raw, float& out) {
  if (raw == 0x07FF || raw == 0x0800 || raw == 0x07FE || raw == 0x0802 || raw == 0x0801) return false;
  int16_t mant = raw & 0x0FFF;
  int8_t exp = raw >> 12;
  if (mant >= 0x0800) mant -= 0x1000;
  if (exp >= 8) exp -= 16;
  out = mant * powf(10.0f, exp);
  return true;
}

static int32_t lastUploadedSeq() { return prefs.getInt("lastSeq", -1); }

static const char* mealText(uint8_t m) {
  switch (m) {
    case 1: return "Before meal";
    case 2: return "After meal";
    case 3: return "Fasting";
    case 4: return "Casual";
    case 5: return "Bedtime";
    default: return nullptr;
  }
}

// ---------- Config ----------
static void applyConfig() {
  xSemaphoreTake(gLock, portMAX_DELAY);
  setenv("TZ", cfg.tz.c_str(), 1);
  tzset();
  xSemaphoreGive(gLock);
  gSecretIsToken = looksLikeToken(cfg.nsSecret);
  gSecretHash = gSecretIsToken ? "" : sha1Hex(cfg.nsSecret);
}

static void loadConfig() {
  cfgStore.begin("cfg", false);
  cfg.ssid = cfgStore.getString("ssid", "");
  cfg.pass = cfgStore.getString("pass", "");
  cfg.nsUrl = cfgStore.getString("nsUrl", "");
  cfg.nsSecret = cfgStore.getString("nsSecret", "");
  cfg.tz = cfgStore.getString("tz", DEFAULT_TZ);
  cfg.treat = cfgStore.getBool("treat", true);
  cfg.mbg = cfgStore.getBool("mbg", false);
  cfg.backfill = cfgStore.getInt("backfill", 48);
  cfg.meterAddr = cfgStore.getString("meterAddr", "");
  cfg.meterName = cfgStore.getString("meterName", "");
  cfg.alertUrl = cfgStore.getString("alertUrl", "");
  cfg.alertMin = cfgStore.getInt("alertMin", 10);
  cfgStore.end();
}

static void saveConfig() {
  cfgStore.begin("cfg", false);
  cfgStore.putString("ssid", cfg.ssid);
  cfgStore.putString("pass", cfg.pass);
  cfgStore.putString("nsUrl", cfg.nsUrl);
  cfgStore.putString("nsSecret", cfg.nsSecret);
  cfgStore.putString("tz", cfg.tz);
  cfgStore.putBool("treat", cfg.treat);
  cfgStore.putBool("mbg", cfg.mbg);
  cfgStore.putInt("backfill", cfg.backfill);
  cfgStore.putString("meterAddr", cfg.meterAddr);
  cfgStore.putString("meterName", cfg.meterName);
  cfgStore.putString("alertUrl", cfg.alertUrl);
  cfgStore.putInt("alertMin", cfg.alertMin);
  cfgStore.end();
}

static int32_t clockCorrectionFor(time_t ts, int32_t offset);

// Decide what to do with one record. Called with gLock held.
static void ingestReading(Reading r) {
  if (r.seq < gSess.firstSeq) gSess.firstSeq = r.seq;
  if (r.seq > gSess.lastSeen) gSess.lastSeen = r.seq;
  if ((int32_t)r.seq <= gSess.last) return;
  if (!gQueue.empty() && r.seq <= gQueue.back().seq)
    for (auto& q : gQueue)
      if (q.seq == r.seq) return;
  if (isnan(r.mgdl) || r.sampleLoc == 4) {  // unreadable or control-solution test
    gSess.skipped++;
    r.mgdl = NAN;  // marker: only advances the record position
    gQueue.push_back(r);
    return;
  }
  int32_t c = clockCorrectionFor(r.ts, gSess.corr);
  if (c) {
    r.ts -= c;
    r.corrSec = c;
  }
  if (gSess.clockOk && gSess.backfill > 0 && gSess.now - r.ts > (time_t)gSess.backfill * 3600) {
    gSess.old++;
    if ((int32_t)r.seq > gSess.maxOldSeq) gSess.maxOldSeq = r.seq;
    return;
  }
  gQueue.push_back(r);
  gSess.added++;
}

// ---------- Glucose Profile parsing (runs in NimBLE host task) ----------
static void onMeasurement(NimBLERemoteCharacteristic*, uint8_t* d, size_t n, bool) {
  gLastRx = millis();
  if (n < 10) return;
  uint8_t flags = d[0];
  size_t i = 1;
  Reading r;
  r.seq = d[i] | (d[i + 1] << 8);
  i += 2;
  struct tm t = {};
  t.tm_year = (d[i] | (d[i + 1] << 8)) - 1900;
  t.tm_mon = d[i + 2] - 1;
  t.tm_mday = d[i + 3];
  t.tm_hour = d[i + 4];
  t.tm_min = d[i + 5];
  t.tm_sec = d[i + 6];
  t.tm_isdst = -1;
  i += 7;
  int16_t offsetMin = 0;
  if (flags & 0x01) {  // time offset present
    if (n < i + 2) return;
    offsetMin = (int16_t)(d[i] | (d[i + 1] << 8));
    i += 2;
  }
  if (flags & 0x02) {  // concentration + type/sample location present
    if (n < i + 3) return;
    float v;
    if (sfloat(d[i] | (d[i + 1] << 8), v)) {
      r.mgdl = (flags & 0x04) ? v * 1000.0f * 18.0182f : v * 100000.0f;  // mol/L or kg/L
    }
    r.sampleLoc = d[i + 2] >> 4;
    i += 3;
  }
  if ((flags & 0x08) && n >= i + 2) {
    r.status = d[i] | (d[i + 1] << 8);
    i += 2;
  }
  xSemaphoreTake(gLock, portMAX_DELAY);
  r.ts = mktime(&t) + offsetMin * 60;  // meter local time -> UTC using the configured TZ
  ingestReading(r);
  xSemaphoreGive(gLock);
}

static void onContext(NimBLERemoteCharacteristic*, uint8_t* d, size_t n, bool) {
  gLastRx = millis();
  if (n < 3) return;
  uint8_t flags = d[0];
  uint16_t seq = d[1] | (d[2] << 8);
  size_t i = 3;
  if (flags & 0x80) i += 1;  // extended flags
  if (flags & 0x01) i += 3;  // carbohydrate id + SFLOAT
  if (!(flags & 0x02) || n <= i) return;
  uint8_t meal = d[i];
  xSemaphoreTake(gLock, portMAX_DELAY);
  for (auto it = gQueue.rbegin(); it != gQueue.rend(); ++it)
    if (it->seq == seq) { it->meal = meal; break; }
  xSemaphoreGive(gLock);
}

static void onRacp(NimBLERemoteCharacteristic*, uint8_t* d, size_t n, bool) {
  gLastRx = millis();
  if (n >= 4 && d[0] == 0x05) {  // Number of Stored Records response
    gMeterCount = d[2] | (d[3] << 8);
    gCountDone = true;
  } else if (n >= 4 && d[0] == 0x06 && d[2] == 0x04) {  // count request failed
    gCountDone = true;
  } else if (n >= 4 && d[0] == 0x06) {  // Response Code: [0x06, 0x00, request op, response]
    gRacpCode = d[3];
    gRacpDone = true;
  }
}

// ---------- BLE client callbacks ----------
class ClientCB : public NimBLEClientCallbacks {
  void onConnect(NimBLEClient* c) override { logf("Connected to %s", c->getPeerAddress().toString().c_str()); }
  void onDisconnect(NimBLEClient*, int reason) override {
    xSemaphoreTake(gLock, portMAX_DELAY);
    bool hadPin = gPinConn != nullptr;
    delete gPinConn;
    gPinConn = nullptr;
    xSemaphoreGive(gLock);
    logf("Disconnected (reason %d)%s", reason, hadPin ? " - PIN was not entered in time" : "");
  }
  void onPassKeyEntry(NimBLEConnInfo& info) override {
    // Don't block the host task; the PIN is injected from the web page or serial.
    xSemaphoreTake(gLock, portMAX_DELAY);
    delete gPinConn;
    gPinConn = new NimBLEConnInfo(info);
    xSemaphoreGive(gLock);
    gFreshPairing = true;
    setState("waiting for PIN");
    logf(">>> Enter the 6-digit PIN shown on the meter (web page or serial) within ~30 s");
  }
  void onAuthenticationComplete(NimBLEConnInfo& info) override {
    xSemaphoreTake(gLock, portMAX_DELAY);
    delete gPinConn;
    gPinConn = nullptr;
    xSemaphoreGive(gLock);
    logf(info.isEncrypted() ? "Link encrypted%s" : "Pairing/encryption FAILED%s", info.isBonded() ? " (bonded)" : "");
    if (info.isEncrypted() && gFreshPairing) gPinResult = "Paired successfully";
  }
};
static ClientCB clientCB;

static bool pinPending() {
  xSemaphoreTake(gLock, portMAX_DELAY);
  bool p = gPinConn != nullptr;
  xSemaphoreGive(gLock);
  return p;
}

static bool submitPin(const String& s) {
  String p;
  for (char ch : s)
    if (isdigit((unsigned char)ch)) p += ch;
  if (p.length() != 6) {
    gPinResult = "The PIN must be 6 digits";
    if (s.length()) logf("Ignored PIN input (not 6 digits)");
    return false;
  }
  bool ok = false;
  xSemaphoreTake(gLock, portMAX_DELAY);
  if (gPinConn) {
    ok = NimBLEDevice::injectPassKey(*gPinConn, (uint32_t)p.toInt());
    delete gPinConn;
    gPinConn = nullptr;
  }
  xSemaphoreGive(gLock);
  gPinResult = ok ? "PIN sent to meter" : "The meter isn't waiting for a PIN right now";
  logf(ok ? "PIN submitted" : "No pairing in progress / PIN rejected");
  return ok;
}

// ---------- Scanning ----------
static volatile bool gFound = false;
static NimBLEAddress gFoundAddr;

class ScanCB : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* dev) override {
    String name = dev->getName().c_str();
    String addr = dev->getAddress().toString().c_str();
    bool glucose = dev->isAdvertisingService(UUID_GLUCOSE_SVC);
    bool contour = name.startsWith("Contour");

    if (gDiscovering) {  // scan requested from the web page: collect a list
      if (!(glucose || contour || (gDiscoverAll && name.length()))) return;
      xSemaphoreTake(gLock, portMAX_DELAY);
      bool updated = false;
      for (auto& f : gDiscovered)
        if (f.addr == addr) { f.rssi = dev->getRSSI(); if (name.length()) f.name = name; updated = true; }
      if (!updated && gDiscovered.size() < 40) gDiscovered.push_back({addr, name, dev->getRSSI(), glucose || contour});
      xSemaphoreGive(gLock);
      return;
    }

    if (gFound) return;
    xSemaphoreTake(gLock, portMAX_DELAY);
    String wantAddr = cfg.meterAddr, wantName = cfg.meterName;
    xSemaphoreGive(gLock);
    bool match;
    if (wantAddr.length()) {
      // Match the chosen meter by address, by name (in case it uses a rotating address), or by bond.
      match = addr.equalsIgnoreCase(wantAddr) || (wantName.length() && name == wantName) ||
              NimBLEDevice::isBonded(dev->getAddress());
    } else {
      match = glucose || contour;
    }
    if (!match) return;
    gFoundAddr = dev->getAddress();
    gFound = true;
    logf("Found meter '%s' %s RSSI %d", name.c_str(), addr.c_str(), dev->getRSSI());
    NimBLEDevice::getScan()->stop();
  }
};
static ScanCB scanCB;

static void runDiscovery(NimBLEScan* scan) {
  setState("scanning (discovery)");
  xSemaphoreTake(gLock, portMAX_DELAY);
  gDiscovered.clear();
  xSemaphoreGive(gLock);
  gDiscoverReq = false;
  gDiscovering = true;
  scan->stop();
  scan->clearResults();
  scan->start(10000, false, true);
  uint32_t t0 = millis();
  while (scan->isScanning() && millis() - t0 < 11000) delay(100);
  scan->stop();
  gDiscovering = false;
  logf("Discovery scan finished");
}

// ---------- Alerts ----------
static void queueAlert(const char* event, const String& message, int offsetMin) {
  xSemaphoreTake(gLock, portMAX_DELAY);
  gAlert.pending = true;
  gAlert.event = event;
  gAlert.message = message;
  gAlert.offsetMin = offsetMin;
  xSemaphoreGive(gLock);
  logf("Alert queued (%s)", event);
}

static bool alertPending() {
  xSemaphoreTake(gLock, portMAX_DELAY);
  bool p = gAlert.pending && cfg.alertUrl.length();
  xSemaphoreGive(gLock);
  return p;
}

// Decide whether a clock reading deserves an alert. Re-alerts only if the drift changes by 5+ min,
// and sends one "back in sync" message once it's fixed.
static void checkClockAlert(long diffSec, time_t meterTime, time_t now) {
  xSemaphoreTake(gLock, portMAX_DELAY);
  bool enabled = cfg.alertUrl.length() && cfg.alertMin > 0;
  int thr = cfg.alertMin;
  xSemaphoreGive(gLock);
  if (!enabled) return;
  bool on = prefs.getBool("alertOn", false);
  int last = prefs.getInt("alertLastMin", 0);
  int mins = (int)lroundf(diffSec / 60.0f);
  if (labs(diffSec) >= (long)thr * 60) {
    if (on && abs(mins - last) < 5) return;
    struct tm m, r;
    localtime_r(&meterTime, &m);
    localtime_r(&now, &r);
    char buf[260];
    bool dst = abs(abs(mins) - 60) <= 10;
    snprintf(buf, sizeof buf,
             "The meter's clock is %d min %s (meter says %02d:%02d, actual time %02d:%02d)%s. "
             "Set it in the meter's settings. Until then the bridge shifts reading times to compensate.",
             abs(mins), mins > 0 ? "fast" : "slow", m.tm_hour, m.tm_min, r.tm_hour, r.tm_min,
             dst ? ", probably a missed daylight-saving change" : "");
    queueAlert("meter_clock_drift", buf, mins);
  } else if (on && labs(diffSec) < 120) {
    queueAlert("meter_clock_ok", String("The meter's clock is back in sync (") + (diffSec >= 0 ? "+" : "") + diffSec + " s).", mins);
  }
}

// POST the pending alert. Runs with Bluetooth off (TLS needs the memory).
static bool sendPendingAlert() {
  xSemaphoreTake(gLock, portMAX_DELAY);
  PendingAlert a = gAlert;
  String url = cfg.alertUrl;
  xSemaphoreGive(gLock);
  if (!a.pending || url.isEmpty()) return true;
  JsonDocument doc;
  doc["source"] = "contour-bridge";
  doc["event"] = a.event;
  doc["message"] = a.message;
  doc["offset_minutes"] = a.offsetMin;
  doc["device"] = DEVICE_NAME;
  String body;
  serializeJson(doc, body);
  HTTPClient http;
  WiFiClientSecure tls;
  WiFiClient plain;
  bool ok = url.startsWith("https://") ? (tls.setInsecure(), http.begin(tls, url)) : http.begin(plain, url);
  int code = -1;
  if (ok) {
    http.addHeader("Content-Type", "application/json");
    http.setTimeout(15000);
    code = http.POST(body);
    http.end();
  }
  if (code < 200 || code >= 300) {
    logf("Alert send failed (HTTP %d)", code);
    return false;
  }
  if (a.event == "meter_clock_drift") {
    prefs.putBool("alertOn", true);
    prefs.putInt("alertLastMin", a.offsetMin);
  } else if (a.event == "meter_clock_ok") {
    prefs.putBool("alertOn", false);
  }
  xSemaphoreTake(gLock, portMAX_DELAY);
  if (gAlert.event == a.event && gAlert.message == a.message) gAlert.pending = false;
  xSemaphoreGive(gLock);
  logf("Alert sent (%s)", a.event.c_str());
  return true;
}

// ---------- Meter clock (Current Time Service 0x1805 / 0x2A2B) ----------
static void syncMeterClock(NimBLEClient* client) {
  gMeterClockOffset = 0;
  time_t now = time(nullptr);
  if (now < 1700000000) { logf("Clock not synced yet; leaving meter time alone"); return; }
  NimBLERemoteService* cts = client->getService(NimBLEUUID((uint16_t)0x1805));
  NimBLERemoteCharacteristic* ct = cts ? cts->getCharacteristic(NimBLEUUID((uint16_t)0x2A2B)) : nullptr;
  if (!ct) { logf("Meter has no Current Time characteristic; can't sync its clock"); return; }
  if (ct->canRead()) {
    NimBLEAttValue v = ct->readValue();
    if (v.size() >= 7) {
      const uint8_t* d = v.data();
      struct tm t = {};
      t.tm_year = (d[0] | (d[1] << 8)) - 1900;
      t.tm_mon = d[2] - 1;
      t.tm_mday = d[3];
      t.tm_hour = d[4];
      t.tm_min = d[5];
      t.tm_sec = d[6];
      t.tm_isdst = -1;
      xSemaphoreTake(gLock, portMAX_DELAY);
      time_t meter = mktime(&t);
      xSemaphoreGive(gLock);
      long diff = (long)(meter - now);
      gMeterClockOffset = diff;
      {
        struct tm lt;
        localtime_r(&now, &lt);
        char b[64];
        if (labs(diff) < 60) snprintf(b, sizeof b, "OK (%+ld s), checked %02d:%02d", diff, lt.tm_hour, lt.tm_min);
        else snprintf(b, sizeof b, "%ld min %s, checked %02d:%02d", labs(diff) / 60, diff > 0 ? "fast" : "slow", lt.tm_hour, lt.tm_min);
        xSemaphoreTake(gLock, portMAX_DELAY);
        gClockStatus = b;
        xSemaphoreGive(gLock);
      }
      checkClockAlert(diff, meter, now);
      if (labs(diff) < 60) { logf("Meter clock OK (%+ld s)", diff); return; }
      logf("Meter clock is off by %+ld min, trying to correct it", diff / 60);
    }
  }
  if (!ct->canWrite() && !ct->canWriteNoResponse()) {
    logf("Meter doesn't allow setting its clock over Bluetooth; reading times will be corrected instead. Set the clock on the meter to fix it for good.");
    return;
  }
  struct tm lt;
  localtime_r(&now, &lt);
  uint8_t b[10] = {(uint8_t)((lt.tm_year + 1900) & 0xFF), (uint8_t)((lt.tm_year + 1900) >> 8), (uint8_t)(lt.tm_mon + 1),
                   (uint8_t)lt.tm_mday, (uint8_t)lt.tm_hour, (uint8_t)lt.tm_min, (uint8_t)lt.tm_sec,
                   (uint8_t)(lt.tm_wday == 0 ? 7 : lt.tm_wday), 0,
                   0x01 | 0x02};  // adjust reason: manual update, external reference
  bool ok = ct->writeValue(b, sizeof b, ct->canWrite());
  if (ok) {
    logf("Set meter clock to %02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
    gMeterClockOffset = 0;  // readings already stored keep the old offset, but new ones will be right
  } else {
    logf("Meter rejected the clock update; reading times will be corrected instead");
  }
}

// The meter's clock error is usually a missed DST change plus a little drift. Readings taken in a
// different DST period from now only carry the drift, not the whole-hour part.
static int32_t clockCorrectionFor(time_t ts, int32_t offset) {
  if (labs(offset) < 120) return 0;
  int32_t hours = (int32_t)lroundf(offset / 3600.0f) * 3600;
  if (hours == 0) return offset;
  int32_t drift = offset - hours;
  time_t now = time(nullptr);
  struct tm a, b;
  localtime_r(&ts, &a);
  localtime_r(&now, &b);
  if (a.tm_isdst == b.tm_isdst) return offset;
  return labs(drift) >= 120 ? drift : 0;
}

// ---------- One sync session with the meter ----------
static bool requestRecords(NimBLERemoteCharacteristic* racp, int32_t fromSeq) {
  gRacpDone = false;
  gRacpCode = 0;
  bool ok;
  if (fromSeq >= 0) {
    uint8_t cmd[5] = {0x01, 0x03, 0x01, (uint8_t)(fromSeq & 0xFF), (uint8_t)(fromSeq >> 8)};  // report >= seq
    ok = racp->writeValue(cmd, sizeof cmd, true);
  } else {
    uint8_t cmd[2] = {0x01, 0x01};  // report all records
    ok = racp->writeValue(cmd, sizeof cmd, true);
  }
  if (!ok) return false;
  gLastRx = millis();
  while (!gRacpDone && millis() - gLastRx < 15000) delay(50);  // keep waiting while records stream in
  return gRacpDone;
}

static void syncSession(NimBLEClient* client) {
  setState("syncing");
  NimBLERemoteService* svc = client->getService(UUID_GLUCOSE_SVC);
  if (!svc) { logf("Glucose service not found"); return; }
  auto* meas = svc->getCharacteristic(UUID_MEASUREMENT);
  auto* ctx = svc->getCharacteristic(UUID_CONTEXT);
  auto* racp = svc->getCharacteristic(UUID_RACP);
  if (!meas || !racp) { logf("Glucose characteristics missing"); return; }

  if (!meas->subscribe(true, onMeasurement) || (ctx && !ctx->subscribe(true, onContext)) ||
      !racp->subscribe(false, onRacp)) {
    logf("Subscribe failed");
    return;
  }

  int32_t last = lastUploadedSeq();
  time_t now = time(nullptr);
  bool clockOk = now > 1700000000;
  xSemaphoreTake(gLock, portMAX_DELAY);
  gSess = SessionInfo();
  gSess.last = last;
  gSess.corr = gMeterClockOffset;
  gSess.backfill = cfg.backfill;
  gSess.clockOk = clockOk;
  gSess.now = now;
  xSemaphoreGive(gLock);

  int32_t from = (last >= 0 && last < 0xFFFF) ? last + 1 : -1;
  if (from >= 0) logf("Requesting records >= #%d", from);
  else logf("Requesting all records");
  bool done = requestRecords(racp, from);
  if (done && from >= 0 && (gRacpCode == 0x02 || gRacpCode == 0x03 || gRacpCode == 0x04 || gRacpCode == 0x09)) {
    logf("Meter rejected filtered request (code %u), requesting all", gRacpCode);
    done = requestRecords(racp, -1);
  }
  if (!done) logf("RACP timed out");
  else if (gRacpCode == 0x06) logf("No new records");
  else if (gRacpCode != 0x01) logf("RACP response code %u", gRacpCode);

  xSemaphoreTake(gLock, portMAX_DELAY);
  SessionInfo si = gSess;
  xSemaphoreGive(gLock);
  int added = si.added;
  if (si.maxOldSeq >= 0) {
    xSemaphoreTake(gLock, portMAX_DELAY);
    bool olderPending = false;
    for (auto& q : gQueue) olderPending |= (int32_t)q.seq < si.maxOldSeq;
    xSemaphoreGive(gLock);
    if (!olderPending && si.maxOldSeq > lastUploadedSeq()) prefs.putInt("lastSeq", si.maxOldSeq);
  }
  if (si.old) logf("Skipped %d reading(s) older than %d h", si.old, si.backfill);
  unsigned received = si.firstSeq != 0xFFFF ? si.lastSeen - si.firstSeq + 1 : 0;
  logf("Sync done: received %u record(s)%s, %d new queued, %d skipped%s | heap %u free, %u max block", received,
       received ? (String(" #") + si.firstSeq + "-#" + si.lastSeen).c_str() : "", si.added, si.skipped,
       labs(si.corr) >= 120 ? (String(", recent times corrected by ") + String(-si.corr / 60) + " min").c_str() : "",
       ESP.getFreeHeap(), ESP.getMaxAllocHeap());

  if (gDeleteReq && client->isConnected()) {
    xSemaphoreTake(gLock, portMAX_DELAY);
    bool pending = false;
    for (auto& q : gQueue) pending |= !isnan(q.mgdl);
    xSemaphoreGive(gLock);
    if (pending || added > 0) {
      logf("Meter delete postponed: waiting until every reading is uploaded (next sync)");
    } else {
      gRacpDone = false;
      gRacpCode = 0;
      uint8_t cmd[2] = {0x02, 0x01};  // delete all stored records
      if (racp->writeValue(cmd, sizeof cmd, true)) {
        uint32_t t0 = millis();
        while (!gRacpDone && millis() - t0 < 10000) delay(50);
      }
      if (gRacpDone && gRacpCode == 0x01) {
        logf("All readings deleted from the meter");
        prefs.remove("lastSeq");
      } else if (gRacpDone && gRacpCode == 0x02) {
        logf("This meter doesn't allow deleting readings over Bluetooth (delete it on the meter instead)");
      } else {
        logf("Meter delete failed (%s, code %u)", gRacpDone ? "rejected" : "no response", gRacpCode);
      }
      gDeleteReq = false;
    }
  }

  if (client->isConnected()) {
    gCountDone = false;
    uint8_t cmd[2] = {0x04, 0x01};  // number of stored records: all
    if (racp->writeValue(cmd, sizeof cmd, true)) {
      uint32_t t0 = millis();
      while (!gCountDone && millis() - t0 < 5000) delay(50);
    }
    if (gMeterCount >= 0) logf("Meter holds %d reading(s)", gMeterCount);
  }

  if (clockOk) {
    struct tm lt;
    localtime_r(&now, &lt);
    char b[32];
    strftime(b, sizeof b, "%Y-%m-%d %H:%M", &lt);
    xSemaphoreTake(gLock, portMAX_DELAY);
    gLastSync = b;
    xSemaphoreGive(gLock);
  }
}

static uint32_t gUploadRetryAt = 0;  // back-off after a failed upload/alert
static bool uploadDue();
static bool queueHasWork();
static int serviceUploadQueue();

static NimBLEScan* scan = nullptr;
static NimBLEClient* client = nullptr;

static void bleUp() {
  NimBLEDevice::init(DEVICE_NAME);
  NimBLEDevice::setPower(9);
  // Bonding + MITM, keyboard-only IO: the meter displays a PIN and we enter it.
  NimBLEDevice::setSecurityAuth(true, true, true);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_KEYBOARD_ONLY);
  scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&scanCB, false);
  scan->setActiveScan(true);
  scan->setInterval(100);
  scan->setWindow(60);
  scan->setMaxResults(0);  // results are handled in the callback; don't keep a copy of every device nearby
  client = NimBLEDevice::createClient();
  client->setClientCallbacks(&clientCB, false);
  client->setConnectTimeout(10 * 1000);
}

// The TLS handshake to Nightscout needs ~50 KB of heap (Arduino's mbedTLS uses fixed 16 KB in/out buffers),
// which isn't available while the Bluetooth stack is up. So: shut BLE down, upload, bring it back.
// Bonds live in NVS and survive this.
static void uploadWithBleOff() {
  setState("uploading to Nightscout");
  scan->stop();
  NimBLEDevice::deinit(true);
  scan = nullptr;
  client = nullptr;
  delay(200);
  bool failed = alertPending() && !sendPendingAlert();
  int r = 0;
  if (!failed) {
    do {
      r = serviceUploadQueue();
    } while (r > 0 && queueHasWork());
    failed = r < 0;
  }
  if (failed) {
    gUploadRetryAt = millis() + 60000;
    logf("Send failed; will retry in 60 s (heap %u free, %u max block)", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  }
  bleUp();
}

static void bleTask(void*) {
  bleUp();
  for (;;) {
    if (gDiscoverReq) { runDiscovery(scan); continue; }
    if (uploadDue()) { uploadWithBleOff(); continue; }

    setState("scanning for meter");
    gFound = false;
    scan->start(0, false, true);
    while (!gFound && !gDiscoverReq && !uploadDue()) delay(50);
    if (!gFound) { scan->stop(); continue; }
    delay(100);

    setState("connecting");
    gBleBusy = true;
    if (!client->connect(gFoundAddr)) {
      gBleBusy = false;
      logf("Connect failed");
      delay(1000);
      continue;
    }
    gFreshPairing = false;
    static int encFailures = 0;
    auto encrypted = [&] { return client->isConnected() && client->getConnInfo().isEncrypted(); };
    // Wait for encryption the meter may already be doing (it often starts it itself with the stored key),
    // and keep waiting as long as a PIN entry is in progress.
    auto waitEncrypted = [&](uint32_t ms) {
      uint32_t t0 = millis();
      while (client->isConnected() && !encrypted() && (millis() - t0 < ms || (pinPending() && millis() - t0 < 40000)))
        delay(50);
      return encrypted();
    };
    bool secured = waitEncrypted(1000);
    // secureConnection() can report failure just because encryption is already in progress, so re-check after.
    if (!secured) secured = client->secureConnection() || waitEncrypted(3000);
    if (!secured) {
      encFailures++;
      logf("Could not encrypt link (attempt %d)", encFailures);
      // Only give up on the stored pairing after repeated real failures, never on a single glitch.
      if (!gFreshPairing && encFailures >= 3 && NimBLEDevice::isBonded(gFoundAddr)) {
        logf("Meter keeps refusing our stored pairing; clearing it so the meter can be paired again");
        NimBLEDevice::deleteBond(gFoundAddr);
        encFailures = 0;
      }
      client->disconnect();
      gBleBusy = false;
      delay(2000);
      continue;
    }
    encFailures = 0;
    if (gFreshPairing) {
      logf("New pairing: resetting record position");
      prefs.remove("lastSeq");
    }
    syncMeterClock(client);
    syncSession(client);
    if (client->isConnected()) client->disconnect();
    client->deleteServices();  // free the discovered GATT tables until next time
    gBleBusy = false;
    delay(3000);
  }
}

// ---------- Nightscout ----------
static Config cfgSnapshot() {
  xSemaphoreTake(gLock, portMAX_DELAY);
  Config c = cfg;
  xSemaphoreGive(gLock);
  return c;
}

static bool nsBegin(HTTPClient& http, WiFiClientSecure& tls, WiFiClient& plain, const String& base,
                    const String& path, const String& secret) {
  String url = base;
  while (url.endsWith("/")) url.remove(url.length() - 1);
  url += path;
  bool token = looksLikeToken(secret);
  if (token) url += String(url.indexOf('?') < 0 ? "?" : "&") + "token=" + secret;
  bool ok;
  if (url.startsWith("https://")) {
    tls.setInsecure();  // encrypted, but the certificate isn't verified
    ok = http.begin(tls, url);
  } else {
    ok = http.begin(plain, url);
  }
  if (!ok) return false;
  if (!token && secret.length()) http.addHeader("api-secret", sha1Hex(secret));
  http.setTimeout(15000);
  return true;
}

static bool postJson(const Config& c, const char* path, const String& body) {
  HTTPClient http;
  WiFiClientSecure tls;
  WiFiClient plain;
  if (!nsBegin(http, tls, plain, c.nsUrl, path, c.nsSecret)) return false;
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  if (code < 0) {
    char err[100] = "";
    tls.lastError(err, sizeof err);
    logf("POST %s failed: %s | TLS: %s | heap %u free, %u max block", path, HTTPClient::errorToString(code).c_str(), err,
         ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  } else if (code < 200 || code >= 300) {
    logf("POST %s -> HTTP %d %s", path, code, http.getString().substring(0, 80).c_str());
  }
  http.end();
  return code >= 200 && code < 300;
}

static String readingNotes(const Reading& r) {
  String notes;
  if (const char* m = mealText(r.meal)) notes = m;
  if (r.corrSec) notes += String(notes.length() ? "; " : "") + "time corrected " + String(-r.corrSec / 60) + " min for meter clock error";
  if (r.status) notes += String(notes.length() ? "; " : "") + "meter status 0x" + String(r.status, HEX);
  return notes;
}

// One HTTPS request per batch: the TLS handshake is the memory- and time-hungry part.
static bool uploadBatch(const Config& c, const std::vector<Reading>& rs) {
  if (c.treat) {
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    for (auto& r : rs) {
      JsonObject t = arr.add<JsonObject>();
      t["eventType"] = "BG Check";
      t["glucose"] = (int)lroundf(r.mgdl);
      t["glucoseType"] = "Finger";
      t["units"] = "mg/dl";
      t["created_at"] = isoUtc(r.ts);
      t["enteredBy"] = DEVICE_NAME;
      String notes = readingNotes(r);
      if (notes.length()) t["notes"] = notes;
    }
    String body;
    serializeJson(doc, body);
    if (!postJson(c, "/api/v1/treatments", body)) return false;
  }
  if (c.mbg) {
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    for (auto& r : rs) {
      JsonObject e = arr.add<JsonObject>();
      e["type"] = "mbg";
      e["mbg"] = (int)lroundf(r.mgdl);
      e["date"] = (int64_t)r.ts * 1000;
      e["dateString"] = isoUtc(r.ts);
      e["device"] = DEVICE_NAME;
    }
    String body;
    serializeJson(doc, body);
    if (!postJson(c, "/api/v1/entries", body)) return false;
  }
  return true;
}


// True when there is something to upload and we're able to (Wi-Fi, clock, settings, not backing off).
static bool queueHasWork() {
  xSemaphoreTake(gLock, portMAX_DELAY);
  bool have = !gQueue.empty() && cfg.nsUrl.length();
  xSemaphoreGive(gLock);
  return have;
}

static bool uploadDue() {
  if (WiFi.status() != WL_CONNECTED || (int32_t)(millis() - gUploadRetryAt) < 0 || time(nullptr) < 1700000000) return false;
  return queueHasWork() || alertPending();
}

// Upload one batch. Returns 1 if the queue advanced, 0 if there was nothing to do, -1 on failure.
static int serviceUploadQueue() {
  if (WiFi.status() != WL_CONNECTED) return -1;
  Config c = cfgSnapshot();
  if (c.nsUrl.isEmpty()) return 0;
  time_t now = time(nullptr);
  if (now < 1700000000) return 0;

  std::vector<Reading> items;
  xSemaphoreTake(gLock, portMAX_DELAY);
  for (size_t i = 0; i < gQueue.size() && items.size() < 20; i++) items.push_back(gQueue[i]);
  xSemaphoreGive(gLock);
  if (items.empty()) return 0;

  std::vector<Reading> send;
  int old = 0;
  int32_t maxSeq = -1;
  for (auto& r : items) {
    if ((int32_t)r.seq > maxSeq) maxSeq = r.seq;
    if (isnan(r.mgdl)) continue;
    if (c.backfill > 0 && now - r.ts > (time_t)c.backfill * 3600) { old++; continue; }
    send.push_back(r);
  }
  if (!send.empty() && !uploadBatch(c, send)) {
    gUploadRetryAt = millis() + 60000;
    return -1;
  }
  if (old) logf("Skipped %d reading(s) older than %d h", old, c.backfill);
  if (!send.empty()) {
    const Reading& newest = send.back();
    logf("Uploaded %u reading(s) to Nightscout (#%u-#%u), latest %d mg/dL @ %s", (unsigned)send.size(), send.front().seq,
         newest.seq, (int)lroundf(newest.mgdl), isoUtc(newest.ts).c_str());
    xSemaphoreTake(gLock, portMAX_DELAY);
    gLastReading = String((int)lroundf(newest.mgdl)) + " mg/dL (" + String(newest.mgdl / 18.0182f, 1) + " mmol/L) @ " + isoUtc(newest.ts);
    xSemaphoreGive(gLock);
  }
  if (maxSeq > lastUploadedSeq()) prefs.putInt("lastSeq", maxSeq);
  xSemaphoreTake(gLock, portMAX_DELAY);
  for (size_t i = 0; i < items.size() && !gQueue.empty(); i++) gQueue.pop_front();
  if (gQueue.empty()) std::deque<Reading>().swap(gQueue);
  xSemaphoreGive(gLock);
  return 1;
}

// ---------- Wi-Fi ----------
static void startAP() {
  if (gApActive) return;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID);
  dns.start(53, "*", WiFi.softAPIP());
  gApActive = true;
  logf("Setup hotspot '%s' up: connect and open http://%s", AP_SSID, WiFi.softAPIP().toString().c_str());
}

static void stopAP() {
  if (!gApActive) return;
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  gApActive = false;
  logf("Setup hotspot stopped");
}

static void beginSta() {
  if (cfg.ssid.isEmpty()) return;
  WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
  gStaBeganAt = gLastStaRetry = millis();
}

// Used by Improv: try new credentials, save them only if they work.
static bool improvConnect(const String& ssid, const String& pass) {
  logf("Improv: joining '%s'", ssid.c_str());
  WiFi.disconnect();
  WiFi.begin(ssid.c_str(), pass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) delay(100);
  if (WiFi.status() != WL_CONNECTED) {
    logf("Improv: could not join '%s'", ssid.c_str());
    beginSta();  // go back to the old network, if any
    return false;
  }
  cfg.ssid = ssid;
  cfg.pass = pass;
  saveConfig();
  gStaBeganAt = millis();
  logf("Improv: joined '%s', IP %s", ssid.c_str(), WiFi.localIP().toString().c_str());
  return true;
}

static void netTick() {
  static bool mdnsUp = false;
  bool up = WiFi.status() == WL_CONNECTED;
  uint32_t now = millis();

  if (up) {
    if (!gConnectedSince) {
      gConnectedSince = now;
      logf("Wi-Fi up: http://%s.local  (%s)", DEVICE_NAME, WiFi.localIP().toString().c_str());
      if (!mdnsUp) {
        mdnsUp = MDNS.begin(DEVICE_NAME);
        if (mdnsUp) MDNS.addService("http", "tcp", 80);
      }
    }
    // Close the hotspot once the home network has been up for a minute and nobody is using it.
    if (gApActive && now - gConnectedSince > 60000 && WiFi.softAPgetStationNum() == 0) stopAP();
  } else {
    gConnectedSince = 0;
    if (!gApActive && (cfg.ssid.isEmpty() || now - gStaBeganAt > AP_FALLBACK_MS)) startAP();
    // While the hotspot is up, retry the home network occasionally (STA retries disrupt the AP, so not when someone is on it).
    if (gApActive && cfg.ssid.length() && WiFi.softAPgetStationNum() == 0 && now - gLastStaRetry > 120000) beginSta();
  }
  if (gApActive) dns.processNextRequest();
}

// ---------- Web UI ----------
static void sendJson(JsonDocument& doc, int code = 200) {
  String out;
  serializeJson(doc, out);
  web.send(code, "application/json", out);
}

static void handleStatus() {
  JsonDocument doc;
  xSemaphoreTake(gLock, portMAX_DELAY);
  doc["state"] = gState;
  doc["lastReading"] = gLastReading;
  doc["lastSync"] = gLastSync;
  doc["queue"] = gQueue.size();
  doc["pin"] = gPinConn != nullptr;
  JsonArray log = doc["log"].to<JsonArray>();
  for (int k = 0; k < 24; k++) {
    const String& l = gLog[(gLogHead + 23 - k) % 24];
    if (l.length()) log.add(l);
  }
  doc["meter"] = cfg.meterAddr.isEmpty() ? String("automatic (first Contour found)")
                                         : (cfg.meterName.length() ? cfg.meterName + " (" + cfg.meterAddr + ")" : cfg.meterAddr);
  xSemaphoreGive(gLock);
  doc["lastSeq"] = lastUploadedSeq();
  doc["ns"] = cfg.nsUrl;
  doc["configured"] = cfg.ssid.length() && cfg.nsUrl.length();
  doc["version"] = FW_VERSION;
  doc["paired"] = NimBLEDevice::getNumBonds() > 0;
  xSemaphoreTake(gLock, portMAX_DELAY);
  doc["meterClock"] = gClockStatus;
  doc["alertPending"] = gAlert.pending;
  xSemaphoreGive(gLock);
  doc["meterCount"] = gMeterCount;
  doc["deletePending"] = gDeleteReq;
  doc["pinMsg"] = gPinResult;
  doc["heap"] = ESP.getFreeHeap();
  doc["heapMaxBlock"] = ESP.getMaxAllocHeap();
  xSemaphoreTake(gLock, portMAX_DELAY);
  if (!gQueue.empty()) doc["queueNext"] = String("#") + gQueue.front().seq + " " + isoUtc(gQueue.front().ts);
  xSemaphoreGive(gLock);
  JsonObject w = doc["wifi"].to<JsonObject>();
  w["connected"] = WiFi.status() == WL_CONNECTED;
  w["ssid"] = cfg.ssid;
  w["ip"] = WiFi.localIP().toString();
  w["rssi"] = WiFi.RSSI();
  w["ap"] = gApActive;
  w["apSsid"] = AP_SSID;
  w["apIp"] = WiFi.softAPIP().toString();
  sendJson(doc);
}

static void handleGetConfig() {
  JsonDocument doc;
  doc["ssid"] = cfg.ssid;
  doc["hasPass"] = cfg.pass.length() > 0;
  doc["ns_url"] = cfg.nsUrl;
  doc["hasSecret"] = cfg.nsSecret.length() > 0;
  doc["tz"] = cfgStore.begin("cfg", false) && cfgStore.isKey("tz") ? cfg.tz : String("");
  cfgStore.end();
  doc["treat"] = cfg.treat;
  doc["mbg"] = cfg.mbg;
  doc["backfill"] = cfg.backfill;
  doc["alert_url"] = cfg.alertUrl;
  doc["alert_min"] = cfg.alertMin;
  sendJson(doc);
}

static void handlePostConfig() {
  if (!web.hasArg("ssid") || !web.hasArg("ns_url")) {
    web.send(400, "application/json", "{\"ok\":false,\"error\":\"form fields missing\"}");
    return;
  }
  String ssid = web.arg("ssid");
  ssid.trim();
  xSemaphoreTake(gLock, portMAX_DELAY);
  bool wifiChanged = ssid != cfg.ssid || web.arg("pass").length();
  cfg.ssid = ssid;
  if (web.arg("pass").length()) cfg.pass = web.arg("pass");
  cfg.nsUrl = web.arg("ns_url");
  cfg.nsUrl.trim();
  while (cfg.nsUrl.endsWith("/")) cfg.nsUrl.remove(cfg.nsUrl.length() - 1);
  if (web.arg("ns_secret").length()) {
    cfg.nsSecret = web.arg("ns_secret");
    cfg.nsSecret.trim();
  }
  String tz = web.arg("tz");
  tz.trim();
  if (tz.length()) cfg.tz = tz;
  cfg.treat = web.hasArg("treat");
  cfg.mbg = web.hasArg("mbg");
  cfg.backfill = constrain(web.arg("backfill").toInt(), 0, 8760);
  cfg.alertUrl = web.arg("alert_url");
  cfg.alertUrl.trim();
  if (web.hasArg("alert_min")) cfg.alertMin = constrain(web.arg("alert_min").toInt(), 1, 600);
  xSemaphoreGive(gLock);
  saveConfig();
  applyConfig();
  logf("Settings saved%s", wifiChanged ? ", restarting to apply Wi-Fi" : "");

  JsonDocument doc;
  doc["ok"] = true;
  doc["restart"] = wifiChanged;
  doc["host"] = DEVICE_NAME;
  sendJson(doc);
  if (wifiChanged) {
    delay(500);
    ESP.restart();
  }
}

static void handleNsTest() {
  String url = web.arg("ns_url");
  url.trim();
  String secret = web.arg("ns_secret");
  secret.trim();
  if (secret.isEmpty()) secret = cfg.nsSecret;
  if (url.isEmpty()) url = cfg.nsUrl;
  JsonDocument doc;
  if (WiFi.status() != WL_CONNECTED) {
    doc["result"] = "Not connected to Wi-Fi yet (save your Wi-Fi settings first).";
    sendJson(doc);
    return;
  }
  HTTPClient http;
  WiFiClientSecure tls;
  WiFiClient plain;
  if (!nsBegin(http, tls, plain, url, "/api/v1/verifyauth", secret)) {
    doc["result"] = "Invalid URL";
    sendJson(doc);
    return;
  }
  int code = http.GET();
  String body = code > 0 ? http.getString() : http.errorToString(code);
  http.end();
  String result = String("Auth method: ") + (looksLikeToken(secret) ? "access token" : "API_SECRET") +
                  "\nverifyauth: HTTP " + String(code) + "\n" + body.substring(0, 400);

  // For tokens, ask Nightscout which permissions the token actually carries.
  if (looksLikeToken(secret)) {
    String base = url;
    while (base.endsWith("/")) base.remove(base.length() - 1);
    String purl = base + "/api/v2/authorization/request/" + secret;
    HTTPClient h2;
    WiFiClientSecure tls2;
    WiFiClient plain2;
    bool ok = purl.startsWith("https://") ? (tls2.setInsecure(), h2.begin(tls2, purl)) : h2.begin(plain2, purl);
    if (ok) {
      h2.setTimeout(15000);
      int c2 = h2.GET();
      if (c2 == 200) {
        JsonDocument filter;
        filter["sub"] = true;
        filter["permissionGroups"] = true;
        JsonDocument pj;
        if (!deserializeJson(pj, h2.getString(), DeserializationOption::Filter(filter))) {
          String perms;
          serializeJson(pj["permissionGroups"], perms);
          bool canCreate = perms.indexOf("api:treatments:create") >= 0 || perms.indexOf("\"*\"") >= 0 ||
                           perms.indexOf("api:treatments:*") >= 0 || perms.indexOf("api:*:create") >= 0;
          result += "\n\nToken subject: " + pj["sub"].as<String>() + "\nPermissions: " + perms +
                    (canCreate ? "\n✓ Can create treatments" : "\n✗ Missing api:treatments:create: give the subject the 'careportal' role");
        }
      } else {
        result += "\n\nPermission lookup: HTTP " + String(c2);
      }
      h2.end();
    }
  }
  doc["result"] = result;
  sendJson(doc);
}

static void handleWifiScan() {
  int n = WiFi.scanNetworks();
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (int i = 0; i < n; i++) {
    if (WiFi.SSID(i).isEmpty()) continue;
    bool dup = false;
    for (JsonObject o : arr) dup |= o["ssid"] == WiFi.SSID(i);
    if (dup) continue;
    JsonObject o = arr.add<JsonObject>();
    o["ssid"] = WiFi.SSID(i);
    o["rssi"] = WiFi.RSSI(i);
    o["secure"] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
  }
  WiFi.scanDelete();
  sendJson(doc);
}

static void handleScanGet() {
  JsonDocument doc;
  doc["scanning"] = gDiscoverReq || gDiscovering;
  JsonArray arr = doc["devices"].to<JsonArray>();
  xSemaphoreTake(gLock, portMAX_DELAY);
  for (auto& f : gDiscovered) {
    JsonObject o = arr.add<JsonObject>();
    o["addr"] = f.addr;
    o["name"] = f.name;
    o["rssi"] = f.rssi;
    o["glucose"] = f.glucose;
  }
  xSemaphoreGive(gLock);
  sendJson(doc);
}

static void handleScanPost() {
  gDiscoverAll = web.arg("all") == "1";
  gDiscoverReq = true;
  handleScanGet();
}

static void handleMeter() {
  xSemaphoreTake(gLock, portMAX_DELAY);
  cfg.meterAddr = web.arg("addr");
  cfg.meterName = web.arg("name");
  xSemaphoreGive(gLock);
  saveConfig();
  logf("Meter set to %s", cfg.meterAddr.length() ? (cfg.meterName + " " + cfg.meterAddr).c_str() : "automatic");
  JsonDocument doc;
  doc["ok"] = true;
  sendJson(doc);
}

static void forgetMeter() {
  NimBLEDevice::deleteAllBonds();
  prefs.remove("lastSeq");
  logf("Pairing cleared. Put the meter in pairing mode to pair again.");
}

static void setupWeb() {
  web.on("/", HTTP_GET, [] { web.send_P(200, "text/html", INDEX_HTML); });
  web.on("/api/status", HTTP_GET, handleStatus);
  web.on("/api/config", HTTP_GET, handleGetConfig);
  web.on("/api/config", HTTP_POST, handlePostConfig);
  web.on("/api/nstest", HTTP_POST, handleNsTest);
  web.on("/api/wifiscan", HTTP_GET, handleWifiScan);
  web.on("/api/scan", HTTP_GET, handleScanGet);
  web.on("/api/scan", HTTP_POST, handleScanPost);
  web.on("/api/meter", HTTP_POST, handleMeter);
  web.on("/api/pin", HTTP_POST, [] {
    JsonDocument doc;
    doc["ok"] = submitPin(web.arg("pin"));
    doc["msg"] = gPinResult;
    sendJson(doc);
  });
  web.on("/api/alerttest", HTTP_POST, [] {
    JsonDocument doc;
    if (cfg.alertUrl.isEmpty()) {
      doc["ok"] = false;
      doc["msg"] = "Save an alert webhook URL first";
    } else {
      queueAlert("test", "Test alert from the bridge's web page. Clock-drift alerts will arrive here.", 0);
      doc["ok"] = true;
      doc["msg"] = "Queued. It goes out within a few seconds (watch the log)";
    }
    sendJson(doc);
  });
  web.on("/api/meterdelete", HTTP_POST, [] {
    gDeleteReq = web.arg("cancel") != "1";
    logf(gDeleteReq ? "Meter delete requested: runs at the next sync once everything is uploaded" : "Meter delete cancelled");
    JsonDocument doc;
    doc["ok"] = true;
    sendJson(doc);
  });
  web.on("/api/forget", HTTP_POST, [] {
    forgetMeter();
    JsonDocument doc;
    doc["ok"] = true;
    sendJson(doc);
  });
  // Captive portal: send any other host/path to the setup page while the hotspot is up.
  web.onNotFound([] {
    if (gApActive) {
      web.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/");
      web.send(302, "text/plain", "");
    } else {
      web.send(404, "text/plain", "Not found");
    }
  });
  web.begin();
}

// ---------- Improv + serial console ----------
static improv::Transport* gImprov;

static void serialTick() {
  static String line;
  String text;
  while (Serial.available()) gImprov->feed((uint8_t)Serial.read(), text);
  for (char c : text) {
    if (c == '\r' || c == '\n') {
      line.trim();
      if (line == "forget") forgetMeter();
      else if (line == "reset") {
        cfgStore.begin("cfg", false);
        cfgStore.clear();
        cfgStore.end();
        logf("Settings erased, restarting");
        delay(300);
        ESP.restart();
      } else if (line.length() && !submitPin(line)) {
        logf("Commands: <6-digit PIN> while pairing | forget | reset");
      }
      line = "";
    } else if (line.length() < 64) {
      line += c;
    }
  }
}

// ---------- Setup / loop ----------
void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);  // never block when no computer is reading the USB port (it stalls Bluetooth)
  gLock = xSemaphoreCreateMutex();
  gSerialLock = xSemaphoreCreateMutex();
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, HIGH);
  delay(1000);

  loadConfig();
  applyConfig();
  prefs.begin("contour", false);
  static const char* const RESET_NAMES[] = {"unknown", "power-on", "external pin", "software restart", "crash (panic)",
                                             "interrupt watchdog", "task watchdog", "other watchdog", "deep sleep",
                                             "brownout", "SDIO", "USB", "JTAG", "eFuse", "power glitch", "CPU lockup"};
  esp_reset_reason_t rr = esp_reset_reason();
  logf("%s %s starting (reset: %s), last record #%d", FW_NAME, FW_VERSION,
       (unsigned)rr < sizeof(RESET_NAMES) / sizeof(RESET_NAMES[0]) ? RESET_NAMES[rr] : "?", lastUploadedSeq());

  improv::Hooks hooks;
  hooks.connect = improvConnect;
  hooks.isConnected = [] { return WiFi.status() == WL_CONNECTED; };
  hooks.url = [] { return "http://" + WiFi.localIP().toString() + "/"; };
  hooks.write = serialWrite;
  hooks.firmware = FW_NAME;
  hooks.version = FW_VERSION;
  hooks.chip = "ESP32-C3";
  hooks.deviceName = DEVICE_NAME;
  gImprov = new improv::Transport(hooks);

  WiFi.persistent(false);
  WiFi.setHostname(DEVICE_NAME);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.enableIPv6(true);  // lets mDNS answer AAAA queries; phones that ask for both otherwise stall on .local
  if (cfg.ssid.length()) beginSta();
  else startAP();
  configTzTime(cfg.tz.c_str(), "pool.ntp.org", "time.google.com");
  setupWeb();

  xTaskCreate(bleTask, "ble", 12288, nullptr, 2, nullptr);  // also runs uploads (TLS needs the stack)
}

void loop() {
  serialTick();
  netTick();
  web.handleClient();
  // LED: fast blink = waiting for PIN, slow blink = setup hotspot, solid = no Wi-Fi, blip = OK
  uint32_t ms = millis();
  bool on;
  if (pinPending()) on = (ms / 150) % 2;
  else if (gApActive) on = (ms / 1000) % 2;
  else if (WiFi.status() != WL_CONNECTED) on = true;
  else on = (ms % 3000) < 40;
  digitalWrite(STATUS_LED_PIN, on ? LOW : HIGH);

  delay(2);
}
