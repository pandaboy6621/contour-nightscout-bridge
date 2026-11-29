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
#define FW_VERSION "1.2.0"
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
};

struct Config {
  String ssid, pass;
  String nsUrl, nsSecret;
  String tz = DEFAULT_TZ;
  bool treat = true, mbg = false;
  int backfill = 48;
  String meterAddr, meterName;  // empty = auto (first Contour found)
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

static std::vector<Reading> gSession;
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
  cfgStore.end();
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
  gSession.push_back(r);
  xSemaphoreGive(gLock);
  logf("  record #%u  %.0f mg/dL  %s", r.seq, r.mgdl, isoUtc(r.ts).c_str());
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
  for (auto& r : gSession)
    if (r.seq == seq) r.meal = meal;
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

// ---------- Meter clock (Current Time Service 0x1805 / 0x2A2B) ----------
static void syncMeterClock(NimBLEClient* client) {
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
      if (labs(diff) < 60) { logf("Meter clock OK (%+ld s)", diff); return; }
      logf("Meter clock is off by %+ld min, correcting", diff / 60);
    }
  }
  if (!ct->canWrite() && !ct->canWriteNoResponse()) { logf("Meter doesn't allow setting its clock over Bluetooth"); return; }
  struct tm lt;
  localtime_r(&now, &lt);
  uint8_t b[10] = {(uint8_t)((lt.tm_year + 1900) & 0xFF), (uint8_t)((lt.tm_year + 1900) >> 8), (uint8_t)(lt.tm_mon + 1),
                   (uint8_t)lt.tm_mday, (uint8_t)lt.tm_hour, (uint8_t)lt.tm_min, (uint8_t)lt.tm_sec,
                   (uint8_t)(lt.tm_wday == 0 ? 7 : lt.tm_wday), 0,
                   0x01 | 0x02};  // adjust reason: manual update, external reference
  bool ok = ct->writeValue(b, sizeof b, ct->canWrite());
  if (ok) logf("Set meter clock to %02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
  else logf("Meter rejected the clock update");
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

  xSemaphoreTake(gLock, portMAX_DELAY);
  gSession.clear();
  xSemaphoreGive(gLock);

  int32_t last = lastUploadedSeq();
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

  time_t now = time(nullptr);
  bool clockOk = now > 1700000000;
  int added = 0, skipped = 0;
  xSemaphoreTake(gLock, portMAX_DELAY);
  for (auto& r : gSession) {
    bool dup = (int32_t)r.seq <= last;
    for (auto& q : gQueue) dup |= q.seq == r.seq;
    if (dup) continue;
    bool control = r.sampleLoc == 4;  // control solution test
    if (isnan(r.mgdl) || control) {
      skipped++;
      Reading marker = r;
      marker.mgdl = NAN;  // advances the record position without uploading
      gQueue.push_back(marker);
      continue;
    }
    gQueue.push_back(r);
    added++;
  }
  gSession.clear();
  xSemaphoreGive(gLock);
  logf("Sync done: %d new reading(s) queued, %d skipped", added, skipped);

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

static void bleTask(void*) {
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&scanCB, false);
  scan->setActiveScan(true);
  scan->setInterval(100);
  scan->setWindow(60);

  NimBLEClient* client = NimBLEDevice::createClient();
  client->setClientCallbacks(&clientCB, false);
  client->setConnectTimeout(10 * 1000);

  for (;;) {
    if (gDiscoverReq) { runDiscovery(scan); continue; }

    setState("scanning for meter");
    gFound = false;
    scan->start(0, false, true);
    while (!gFound && !gDiscoverReq) delay(50);
    if (!gFound) { scan->stop(); continue; }
    delay(100);

    setState("connecting");
    if (!client->connect(gFoundAddr)) {
      logf("Connect failed");
      delay(1000);
      continue;
    }
    gFreshPairing = false;
    if (!client->secureConnection()) {
      logf("Could not encrypt link");
      if (!gFreshPairing && NimBLEDevice::isBonded(gFoundAddr)) {
        logf("Meter seems to have forgotten us; clearing bond so it can be paired again");
        NimBLEDevice::deleteBond(gFoundAddr);
      }
      client->disconnect();
      delay(2000);
      continue;
    }
    if (gFreshPairing) {
      logf("New pairing: resetting record position");
      prefs.remove("lastSeq");
    }
    syncMeterClock(client);
    syncSession(client);
    if (client->isConnected()) client->disconnect();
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

static bool upload(const Config& c, const Reading& r) {
  int mg = (int)lroundf(r.mgdl);
  String when = isoUtc(r.ts);
  String notes;
  if (const char* m = mealText(r.meal)) notes = m;
  if (r.status) notes += String(notes.length() ? "; " : "") + "meter status 0x" + String(r.status, HEX);

  if (c.treat) {
    JsonDocument doc;
    JsonObject t = doc.add<JsonObject>();
    t["eventType"] = "BG Check";
    t["glucose"] = mg;
    t["glucoseType"] = "Finger";
    t["units"] = "mg/dl";
    t["created_at"] = when;
    t["enteredBy"] = DEVICE_NAME;
    if (notes.length()) t["notes"] = notes;
    String body;
    serializeJson(doc, body);
    if (!postJson(c, "/api/v1/treatments", body)) return false;
  }
  if (c.mbg) {
    JsonDocument doc;
    JsonObject e = doc.add<JsonObject>();
    e["type"] = "mbg";
    e["mbg"] = mg;
    e["date"] = (int64_t)r.ts * 1000;
    e["dateString"] = when;
    e["device"] = DEVICE_NAME;
    String body;
    serializeJson(doc, body);
    if (!postJson(c, "/api/v1/entries", body)) return false;
  }
  return true;
}

static void serviceUploadQueue() {
  static uint32_t retryAt = 0;
  if (WiFi.status() != WL_CONNECTED || (int32_t)(millis() - retryAt) < 0) return;
  Config c = cfgSnapshot();
  if (c.nsUrl.isEmpty()) return;
  xSemaphoreTake(gLock, portMAX_DELAY);
  bool have = !gQueue.empty();
  Reading r;
  if (have) r = gQueue.front();
  xSemaphoreGive(gLock);
  if (!have) return;

  // Need real time before deciding what is "old history"; NTP needs Wi-Fi, so wait for it.
  time_t now = time(nullptr);
  if (now < 1700000000) return;
  if (!isnan(r.mgdl) && c.backfill > 0 && now - r.ts > (time_t)c.backfill * 3600) {
    static uint32_t lastNote = 0;
    if (millis() - lastNote > 5000) logf("Skipping old history (#%u from %s)", r.seq, isoUtc(r.ts).c_str());
    lastNote = millis();
    r.mgdl = NAN;  // just advance the record position
  }

  bool ok = isnan(r.mgdl) ? true : upload(c, r);
  if (ok) {
    if (!isnan(r.mgdl)) {
      logf("Uploaded #%u: %d mg/dL @ %s", r.seq, (int)lroundf(r.mgdl), isoUtc(r.ts).c_str());
      xSemaphoreTake(gLock, portMAX_DELAY);
      gLastReading = String((int)lroundf(r.mgdl)) + " mg/dL (" + String(r.mgdl / 18.0182f, 1) + " mmol/L) @ " + isoUtc(r.ts);
      xSemaphoreGive(gLock);
    }
    if ((int32_t)r.seq > lastUploadedSeq()) prefs.putInt("lastSeq", r.seq);
    xSemaphoreTake(gLock, portMAX_DELAY);
    gQueue.pop_front();
    xSemaphoreGive(gLock);
  } else {
    retryAt = millis() + 30000;
  }
}

static void uploadTask(void*) {
  for (;;) {
    serviceUploadQueue();
    delay(100);
  }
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
  doc["result"] = String("Auth method: ") + (looksLikeToken(secret) ? "access token" : "API_SECRET") +
                  "\nHTTP " + String(code) + "\n" + body.substring(0, 600);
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
  gLock = xSemaphoreCreateMutex();
  gSerialLock = xSemaphoreCreateMutex();
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, HIGH);
  delay(1000);

  loadConfig();
  applyConfig();
  prefs.begin("contour", false);
  logf("%s %s starting, last record #%d", FW_NAME, FW_VERSION, lastUploadedSeq());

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

  NimBLEDevice::init(DEVICE_NAME);
  NimBLEDevice::setPower(9);
  // Bonding + MITM, keyboard-only IO: the meter displays a PIN and we enter it.
  NimBLEDevice::setSecurityAuth(true, true, true);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_KEYBOARD_ONLY);

  xTaskCreate(bleTask, "ble", 8192, nullptr, 2, nullptr);
  xTaskCreate(uploadTask, "upload", 12288, nullptr, 1, nullptr);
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
