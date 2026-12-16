// wdg_link.cpp -- see wdg_link.h.
//
// Protocol-compatible with LOCOSP/WDGWatch (src/api/command_handler.cpp and
// BLE_API_GUIDE.md): JSON lines, '\n' terminated, both directions, over NUS.
// Written against NimBLE-Arduino 1.4.x, the line this platform (Arduino core
// 2.0.17) can build; WDGWatch itself uses the 2.x API.
#include "config.h"
#include "wdg_link.h"

#if HAS_WDG_LINK

#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include <lvgl.h>
#include <time.h>
#include <esp_system.h>

#include "mesh_proto.h"
#include "channel_mgr.h"
#include "node_db.h"
#include "gps.h"
#include "battery_util.h"
#include "wardrive_log.h"
#include "live_feed.h"

#ifndef APP_VERSION
#define APP_VERSION "dev"
#endif

namespace {

// ── Constants ────────────────────────────────────────────────────────────────
constexpr const char *kNusService = "6E400001-B5A3-F393-E0A9-E50E24DCCA9E";
constexpr const char *kNusRx      = "6E400002-B5A3-F393-E0A9-E50E24DCCA9E";
constexpr const char *kNusTx      = "6E400003-B5A3-F393-E0A9-E50E24DCCA9E";

constexpr size_t   kRxLineMax       = 512;
constexpr size_t   kTxBufSize       = 16384;   // PSRAM; one large reply fits
constexpr int      kChunksPerPass   = 6;       // notifications sent per loop pass
constexpr uint32_t kHeartbeatMs     = 60000;   // same watchdog as WDGWatch
constexpr uint32_t kPinOverlayDelay = 600;     // bonded peers encrypt before this
constexpr int      kHistoryMax      = 20;
constexpr int      kWifiMax         = 48;
constexpr int      kBleMax          = 64;
constexpr int      kNodesPageMax    = 40;

// ── State ────────────────────────────────────────────────────────────────────
WdgLinkHooks s_hooks = {};

bool     s_running = false;
char     s_name[24] = "";
uint32_t s_pin = 0;

NimBLEServer         *s_server = nullptr;
NimBLECharacteristic *s_tx     = nullptr;

volatile bool     s_connected     = false;
volatile bool     s_encrypted     = false;
volatile uint16_t s_connHandle    = 0xFFFF;
volatile uint32_t s_connectedAtMs = 0;
volatile bool     s_evConnect     = false;
volatile bool     s_evDisconnect  = false;
volatile bool     s_evAuthOk      = false;
volatile bool     s_evAuthFail    = false;
volatile uint32_t s_lastRxMs      = 0;

// RX: bytes from the NimBLE host task, assembled into complete lines here.
// Lines are handed over through a small queue so a burst of commands written
// back to back is not lost while the loop is busy.
portMUX_TYPE s_rxMux = portMUX_INITIALIZER_UNLOCKED;
char   s_rxAsm[kRxLineMax];
size_t s_rxAsmLen = 0;
constexpr int kRxQueue = 4;
char   s_rxQueue[kRxQueue][kRxLineMax];
int    s_rxHead = 0, s_rxCount = 0;

// TX: ring buffer drained a few MTU-sized notifications per loop pass, so a
// long reply never blocks the UI.
char  *s_txBuf = nullptr;
size_t s_txHead = 0, s_txLen = 0;

// Message history (newest last).
struct HistMsg {
    char     ch[16];
    char     text[MESH_TEXT_MAX_LEN + 32];
    char     from[12];
    char     name[8];
    bool     dm;
    int8_t   hops;
    int16_t  rssi;
    float    snr;
    uint32_t ts;
};
HistMsg *s_hist = nullptr;
int      s_histHead = 0, s_histCount = 0;
bool     s_pendingMsgEvent = false;
int      s_pendingMsgIdx = -1;

// Recon results.
struct WifiRes { char ssid[33]; char bssid[18]; int8_t rssi; uint8_t ch; char auth[12]; };
struct BleRes  { char mac[18]; char name[24]; int8_t rssi; bool airtag; };
WifiRes *s_wifi = nullptr;  int s_wifiCount = 0;
BleRes  *s_ble  = nullptr;  volatile int s_bleCount = 0;
portMUX_TYPE s_bleMux = portMUX_INITIALIZER_UNLOCKED;

enum ScanState : uint8_t { SCAN_IDLE, SCAN_WIFI, SCAN_BLE };
ScanState s_scan = SCAN_IDLE;
bool      s_wifiWasOff = false;
volatile bool s_bleScanDone = false;

int s_lastNodeCount = -1;

// On-screen overlay (PIN while pairing, short notices otherwise).
lv_obj_t *s_overlay = nullptr;
lv_obj_t *s_overlayTitle = nullptr;
lv_obj_t *s_overlayBody = nullptr;
uint32_t  s_overlayHideAtMs = 0;   // 0 = stays until hidden explicitly
bool      s_overlayIsPin = false;

// ── Small helpers ────────────────────────────────────────────────────────────
void nodeIdStr(uint32_t id, char *out, size_t n) { snprintf(out, n, "!%08lx", (unsigned long)id); }

uint32_t parseNodeId(const char *s) {
    if (!s || !*s) return 0;
    if (*s == '!') s++;
    return (uint32_t)strtoul(s, nullptr, 16);
}

uint32_t epochNow() {
    time_t t = time(nullptr);
    return (t > 1600000000) ? (uint32_t)t : 0;
}

void *psAlloc(size_t n) {
    void *p = heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(1, n);
}

const char *authName(wifi_auth_mode_t a) {
    switch (a) {
        case WIFI_AUTH_OPEN:            return "OPEN";
        case WIFI_AUTH_WEP:             return "WEP";
        case WIFI_AUTH_WPA_PSK:         return "WPA";
        case WIFI_AUTH_WPA2_PSK:        return "WPA2";
        case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2";
        case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-EAP";
        case WIFI_AUTH_WPA3_PSK:        return "WPA3";
        case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3";
        default:                        return "?";
    }
}

const char *chanName(int idx) {
    if (idx < 0 || idx >= MESH_CHANNELS) return "dm";
    const char *n = Channels.get(idx).name;
    return (n && *n) ? n : "public";
}

int chanByName(const char *name) {
    if (!name || !*name) return -1;
    for (int i = 0; i < MESH_CHANNELS; i++) {
        const char *n = Channels.get(i).name;
        if (n && strcasecmp(n, name) == 0) return i;
    }
    return -1;
}

// ── TX queue ─────────────────────────────────────────────────────────────────
void txQueue(const char *s, size_t len) {
    if (!s_txBuf || !s_connected) return;
    if (len + 1 > kTxBufSize - s_txLen) {
        Serial.println("[wdg] tx buffer full, reply dropped");
        return;
    }
    for (size_t i = 0; i <= len; i++) {
        const char c = (i == len) ? '\n' : s[i];
        s_txBuf[(s_txHead + s_txLen) % kTxBufSize] = c;
        s_txLen++;
    }
}
void txQueue(const char *s) { txQueue(s, strlen(s)); }

void txDoc(const JsonDocument &doc) {
    const size_t n = measureJson(doc);
    char *buf = (char *)psAlloc(n + 1);
    if (!buf) return;
    serializeJson(doc, buf, n + 1);
    txQueue(buf, n);
    free(buf);
}

void txPump() {
    if (!s_tx || !s_connected || !s_encrypted || s_txLen == 0) return;
    size_t mtu = 20;
    if (s_server && s_connHandle != 0xFFFF) {
        const uint16_t m = s_server->getPeerMTU(s_connHandle);
        if (m > 3) mtu = m - 3;
    }
    if (mtu > 180) mtu = 180;
    uint8_t chunk[184];
    for (int k = 0; k < kChunksPerPass && s_txLen > 0; k++) {
        const size_t n = (s_txLen < mtu) ? s_txLen : mtu;
        for (size_t i = 0; i < n; i++) chunk[i] = (uint8_t)s_txBuf[(s_txHead + i) % kTxBufSize];
        s_tx->setValue(chunk, n);
        s_tx->notify();
        s_txHead = (s_txHead + n) % kTxBufSize;
        s_txLen -= n;
    }
}

// ── Overlay ──────────────────────────────────────────────────────────────────
const lv_font_t *bigFont() {
#if LV_FONT_MONTSERRAT_28
    return &lv_font_montserrat_28;
#else
    return LV_FONT_DEFAULT;
#endif
}
const lv_font_t *smallFont() {
#if LV_FONT_MONTSERRAT_16
    return &lv_font_montserrat_16;
#else
    return LV_FONT_DEFAULT;
#endif
}

void overlayHide() {
    if (s_overlay) {
        lv_obj_del(s_overlay);
        s_overlay = s_overlayTitle = s_overlayBody = nullptr;
    }
    s_overlayHideAtMs = 0;
    s_overlayIsPin = false;
}

void overlayShow(const char *title, const char *body, bool big, uint32_t forMs) {
    overlayHide();
    const lv_color_t green = lv_color_hex(0x39FF14);
    s_overlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_overlay, LV_PCT(80), LV_SIZE_CONTENT);
    lv_obj_center(s_overlay);
    lv_obj_set_style_bg_color(s_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_90, 0);
    lv_obj_set_style_border_color(s_overlay, green, 0);
    lv_obj_set_style_border_width(s_overlay, 2, 0);
    lv_obj_set_style_radius(s_overlay, 6, 0);
    lv_obj_set_style_pad_all(s_overlay, 10, 0);
    lv_obj_set_flex_flow(s_overlay, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_overlay, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);

    s_overlayTitle = lv_label_create(s_overlay);
    lv_label_set_text(s_overlayTitle, title);
    lv_obj_set_style_text_color(s_overlayTitle, green, 0);
    lv_obj_set_style_text_font(s_overlayTitle, smallFont(), 0);

    s_overlayBody = lv_label_create(s_overlay);
    lv_label_set_text(s_overlayBody, body);
    lv_obj_set_style_text_color(s_overlayBody, green, 0);
    lv_obj_set_style_text_font(s_overlayBody, big ? bigFont() : smallFont(), 0);
    lv_obj_set_style_text_align(s_overlayBody, LV_TEXT_ALIGN_CENTER, 0);

    s_overlayHideAtMs = forMs ? (millis() + forMs) : 0;
    if (s_overlayHideAtMs == 0 && forMs) s_overlayHideAtMs = 1;
}

// ── NimBLE callbacks (host task) ─────────────────────────────────────────────
class ServerCb : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer *, ble_gap_conn_desc *desc) override {
        s_connHandle    = desc->conn_handle;
        s_encrypted     = desc->sec_state.encrypted && desc->sec_state.authenticated;
        s_connected     = true;
        s_connectedAtMs = millis();
        s_lastRxMs      = millis();
        s_evConnect     = true;
    }
    void onDisconnect(NimBLEServer *) override {
        s_connected  = false;
        s_encrypted  = false;
        s_connHandle = 0xFFFF;
        s_evDisconnect = true;
        NimBLEDevice::startAdvertising();
    }
    uint32_t onPassKeyRequest() override { return s_pin; }
    bool onConfirmPIN(uint32_t pin) override { return pin == s_pin; }
    void onAuthenticationComplete(ble_gap_conn_desc *desc) override {
        if (desc->sec_state.encrypted && desc->sec_state.authenticated) {
            s_encrypted = true;
            s_evAuthOk = true;
        } else {
            s_evAuthFail = true;
            if (s_server) s_server->disconnect(desc->conn_handle);
        }
    }
};

class RxCb : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic *c) override {
        const std::string v = c->getValue();
        s_lastRxMs = millis();
        portENTER_CRITICAL(&s_rxMux);
        for (char ch : v) {
            if (ch == '\n' || ch == '\r') {
                if (s_rxAsmLen && s_rxCount < kRxQueue) {
                    const int slot = (s_rxHead + s_rxCount) % kRxQueue;
                    memcpy(s_rxQueue[slot], s_rxAsm, s_rxAsmLen);
                    s_rxQueue[slot][s_rxAsmLen] = '\0';
                    s_rxCount++;
                }
                s_rxAsmLen = 0;
            } else if (s_rxAsmLen < kRxLineMax - 1) {
                s_rxAsm[s_rxAsmLen++] = ch;
            }
        }
        portEXIT_CRITICAL(&s_rxMux);
    }
};

bool isAirTag(const std::string &mfg) {
    // Apple company id 0x004C, little endian, then Find My type 0x12.
    return mfg.size() >= 3 && (uint8_t)mfg[0] == 0x4C && (uint8_t)mfg[1] == 0x00
        && (uint8_t)mfg[2] == 0x12;
}

class ScanCb : public NimBLEAdvertisedDeviceCallbacks {
    void onResult(NimBLEAdvertisedDevice *d) override {
        if (!s_ble) return;
        const std::string mac = d->getAddress().toString();
        const std::string name = d->haveName() ? d->getName() : std::string();
        const bool airtag = d->haveManufacturerData() && isAirTag(d->getManufacturerData());
        const int rssi = d->getRSSI();
        portENTER_CRITICAL(&s_bleMux);
        int idx = -1;
        for (int i = 0; i < s_bleCount; i++) {
            if (strcmp(s_ble[i].mac, mac.c_str()) == 0) { idx = i; break; }
        }
        if (idx < 0 && s_bleCount < kBleMax) idx = s_bleCount++;
        if (idx >= 0) {
            BleRes &r = s_ble[idx];
            strlcpy(r.mac, mac.c_str(), sizeof(r.mac));
            if (!name.empty()) strlcpy(r.name, name.c_str(), sizeof(r.name));
            r.rssi = (int8_t)rssi;
            r.airtag = r.airtag || airtag;
        }
        portEXIT_CRITICAL(&s_bleMux);
    }
};
ScanCb s_scanCb;

void onBleScanEnd(NimBLEScanResults) { s_bleScanDone = true; }

// ── Recon ────────────────────────────────────────────────────────────────────
const char *startWifiScan() {
    if (s_scan != SCAN_IDLE) return "scan already running";
    s_wifiWasOff = (WiFi.getMode() == WIFI_OFF);
    if (s_wifiWasOff) {
        WiFi.mode(WIFI_STA);
        WiFi.setSleep(true);   // BT coexistence
    }
    s_wifiCount = 0;
    const int16_t rc = WiFi.scanNetworks(/*async=*/true, /*show_hidden=*/true);
    if (rc == WIFI_SCAN_FAILED) {
        if (s_wifiWasOff) WiFi.mode(WIFI_OFF);
        return "wifi scan failed (radio busy)";
    }
    s_scan = SCAN_WIFI;
    return nullptr;
}

void finishWifiScan(int16_t n) {
    for (int i = 0; i < n && s_wifiCount < kWifiMax; i++) {
        WifiRes &r = s_wifi[s_wifiCount++];
        strlcpy(r.ssid, WiFi.SSID(i).c_str(), sizeof(r.ssid));
        strlcpy(r.bssid, WiFi.BSSIDstr(i).c_str(), sizeof(r.bssid));
        r.rssi = (int8_t)WiFi.RSSI(i);
        r.ch   = (uint8_t)WiFi.channel(i);
        strlcpy(r.auth, authName(WiFi.encryptionType(i)), sizeof(r.auth));
    }
    WiFi.scanDelete();
    if (s_wifiWasOff) WiFi.mode(WIFI_OFF);
    s_wifiWasOff = false;
}

const char *startBleScan(int seconds, bool active) {
    if (s_scan != SCAN_IDLE) return "scan already running";
    if (seconds < 1) seconds = 1;
    if (seconds > 60) seconds = 60;
    portENTER_CRITICAL(&s_bleMux);
    s_bleCount = 0;
    portEXIT_CRITICAL(&s_bleMux);
    NimBLEScan *scan = NimBLEDevice::getScan();
    scan->setAdvertisedDeviceCallbacks(&s_scanCb, /*wantDuplicates=*/false);
    scan->setActiveScan(active);
    scan->setInterval(100);
    scan->setWindow(60);
    s_bleScanDone = false;
    if (!scan->start((uint32_t)seconds, onBleScanEnd, /*is_continue=*/false)) {
        return "ble scan failed";
    }
    s_scan = SCAN_BLE;
    return nullptr;
}

void stopScans() {
    if (s_scan == SCAN_BLE) NimBLEDevice::getScan()->stop();
    if (s_scan == SCAN_WIFI) {
        WiFi.scanDelete();
        if (s_wifiWasOff) WiFi.mode(WIFI_OFF);
        s_wifiWasOff = false;
    }
    s_scan = SCAN_IDLE;
}

void emitScanDone() {
    char buf[96];
    snprintf(buf, sizeof(buf), "{\"event\":\"scan_done\",\"wifi\":%d,\"ble\":%d}",
             s_wifiCount, (int)s_bleCount);
    txQueue(buf);
}

void serviceScans() {
    if (s_scan == SCAN_WIFI) {
        const int16_t n = WiFi.scanComplete();
        if (n == WIFI_SCAN_RUNNING) return;
        if (n >= 0) finishWifiScan(n);
        else if (s_wifiWasOff) { WiFi.mode(WIFI_OFF); s_wifiWasOff = false; }
        s_scan = SCAN_IDLE;
        emitScanDone();
    } else if (s_scan == SCAN_BLE && s_bleScanDone) {
        NimBLEDevice::getScan()->clearResults();
        s_scan = SCAN_IDLE;
        emitScanDone();
    }
}

// ── Command handlers ─────────────────────────────────────────────────────────
void replyOk(const char *msg = nullptr) {
    if (msg) {
        JsonDocument d; d["ok"] = true; d["msg"] = msg; txDoc(d);
    } else {
        txQueue("{\"ok\":true}");
    }
}
void replyErr(const char *err) { JsonDocument d; d["error"] = err; txDoc(d); }

void addGps(JsonDocument &doc) {
    doc["gps_on"] = gpsIsEnabled();
    doc["gps_fix"] = gpsHasFix();
    doc["gps_sats"] = gpsSats();
    if (gpsHasFix()) {
        doc["gps_lat"] = gpsLatI() / 1e7;
        doc["gps_lon"] = gpsLonI() / 1e7;
        doc["gps_alt"] = gpsAltM();
        doc["gps_hdop"] = gpsHdop();
        doc["gps_speed"] = gpsSpeedKmh();
    }
}

void cmdStatus() {
    JsonDocument doc;
    doc["type"] = "status";
    struct tm ti;
    if (getLocalTime(&ti, 0)) {
        char t[12], d[16];
        strftime(t, sizeof(t), "%H:%M:%S", &ti);
        strftime(d, sizeof(d), "%Y-%m-%d", &ti);
        doc["time"] = t;
        doc["date"] = d;
        doc["ntp"] = true;
    } else {
        doc["ntp"] = false;
    }
    doc["bat"] = batteryReadPercent();
    doc["bat_v"] = batteryReadVoltage();
    bool known = false;
    const bool ext = batteryExternalPowerPresent(&known);
    doc["charging"] = known && ext;
    doc["heap"] = ESP.getFreeHeap() / 1024;
    doc["lora"] = true;
    doc["mesh"] = "meshtastic";
    doc["nfc"] = false;
    if (s_hooks.myNodeId) {
        char id[12]; nodeIdStr(s_hooks.myNodeId(), id, sizeof(id));
        doc["node_id"] = id;
    }
    if (s_hooks.shortName) doc["node_short"] = s_hooks.shortName();
    doc["nodes"] = Nodes.count();
    addGps(doc);
    txDoc(doc);
}

void cmdVersion() {
    JsonDocument doc;
    doc["version"] = "Camillia WDGwars EDITION " APP_VERSION;
    doc["codename"] = "T-Deck Link";
    doc["hw"] = "LilyGO T-Deck Plus ESP32-S3";
    JsonArray f = doc["features"].to<JsonArray>();
    f.add("lora"); f.add("meshtastic"); f.add("gps"); f.add("recon");
    f.add("nodes"); f.add("wardrive"); f.add("keyboard");
    txDoc(doc);
}

void cmdSensorData() {
    JsonDocument doc;
    doc["bat"] = batteryReadPercent();
    doc["bat_v"] = batteryReadVoltage();
    doc["heap_kb"] = ESP.getFreeHeap() / 1024;
    doc["psram_kb"] = ESP.getFreePsram() / 1024;
    doc["uptime_s"] = millis() / 1000;
    addGps(doc);
    txDoc(doc);
}

void cmdLoraSend(JsonVariantConst p) {
    const char *text = p["text"] | "";
    if (!*text) { replyErr("empty text"); return; }
    if (strlen(text) > MESH_TEXT_MAX_LEN) { replyErr("text too long"); return; }

    const char *to = p["to"] | "";
    if (*to) {
        const uint32_t dest = parseNodeId(to);
        if (!dest || !s_hooks.sendDirectText) { replyErr("bad destination"); return; }
        if (!s_hooks.sendDirectText(dest, text)) { replyErr("send failed"); return; }
        replyOk("dm queued");
        return;
    }
    int ch = -1;
    if (p["ch"].is<int>()) ch = p["ch"].as<int>();
    else if (p["ch"].is<const char *>()) ch = chanByName(p["ch"].as<const char *>());
    if (ch >= MESH_CHANNELS) { replyErr("bad channel"); return; }
    if (!s_hooks.sendChannelText || !s_hooks.sendChannelText(ch, text)) {
        replyErr("send failed");
        return;
    }
    replyOk();
}

void histToJson(const HistMsg &m, JsonObject o) {
    o["ch"] = m.ch; o["text"] = m.text; o["from"] = m.from; o["name"] = m.name;
    o["dm"] = m.dm; o["hops"] = m.hops; o["rssi"] = m.rssi; o["snr"] = m.snr;
    o["ts"] = m.ts;
}

void cmdLoraHistory() {
    JsonDocument doc;
    JsonArray arr = doc["messages"].to<JsonArray>();
    for (int i = 0; i < s_histCount; i++) {
        const int idx = (s_histHead + kHistoryMax - s_histCount + i) % kHistoryMax;
        histToJson(s_hist[idx], arr.add<JsonObject>());
    }
    txDoc(doc);
}

void cmdChannels() {
    JsonDocument doc;
    JsonArray arr = doc["channels"].to<JsonArray>();
    for (int i = 0; i < MESH_CHANNELS; i++) {
        const char *n = Channels.get(i).name;
        if (!n || !*n) continue;
        JsonObject o = arr.add<JsonObject>();
        o["idx"] = i; o["name"] = n;
    }
    txDoc(doc);
}

void cmdNodes(JsonVariantConst p) {
    int offset = p["offset"] | 0;
    int limit  = p["limit"] | 20;
    const bool posOnly = p["pos_only"] | false;
    if (offset < 0) offset = 0;
    if (limit < 1) limit = 1;
    if (limit > kNodesPageMax) limit = kNodesPageMax;

    const uint32_t me = s_hooks.myNodeId ? s_hooks.myNodeId() : 0;
    const uint32_t now = millis();
    JsonDocument doc;
    doc["type"] = "nodes";
    JsonArray arr = doc["nodes"].to<JsonArray>();
    int matched = 0, emitted = 0;
    const int total = Nodes.count();
    for (int r = 0; r < total; r++) {
        const NodeEntry *e = Nodes.getByRank(r);
        if (!e || !e->nodeId || e->nodeId == me) continue;
        const bool ownPos   = e->hasPosition && (e->latI || e->lonI);
        const bool heardPos = e->hasHeardPosition;
        if (posOnly && !ownPos && !heardPos) continue;
        if (matched++ < offset) continue;
        if (emitted >= limit) continue;   // keep counting for "total"
        emitted++;
        JsonObject o = arr.add<JsonObject>();
        char id[12]; nodeIdStr(e->nodeId, id, sizeof(id));
        o["id"] = id;
        o["short"] = e->shortName;
        o["long"] = e->longName;
        if (ownPos) {
            o["lat"] = e->latI / 1e7; o["lon"] = e->lonI / 1e7; o["pos"] = "node";
        } else if (heardPos) {
            o["lat"] = e->heardLatI / 1e7; o["lon"] = e->heardLonI / 1e7; o["pos"] = "heard";
        }
        if (e->heardRssi) o["rssi"] = e->heardRssi;
        o["snr"] = e->snr;
        if (e->hasHops) o["hops"] = e->hops;
        o["direct"] = e->heardDirect;
        o["mqtt"] = e->lastHeardViaMqtt;
        o["age_s"] = e->lastHeardMs ? (now - e->lastHeardMs) / 1000 : -1;
        if (e->hasDeviceTelemetry) o["bat"] = (int)e->battPct;
    }
    doc["total"] = matched;
    doc["offset"] = offset;
    doc["count"] = emitted;
    txDoc(doc);
}

void cmdWardrive() {
    JsonDocument doc;
    doc["type"] = "wardrive";
    doc["log_on"] = wardriveLogIsEnabled();
    doc["sd"] = wardriveLogAvailable();
    doc["lines"] = wardriveLogLines();
    doc["nodes_logged"] = wardriveLogNodes();
    doc["skipped_no_fix"] = wardriveLogSkippedNoFix();
    doc["full"] = wardriveLogIsFull();
    doc["nodes_known"] = Nodes.count();
    addGps(doc);
    txDoc(doc);
}

void cmdReconResults() {
    JsonDocument doc;
    JsonArray wf = doc["wifi"].to<JsonArray>();
    for (int i = 0; i < s_wifiCount; i++) {
        JsonObject o = wf.add<JsonObject>();
        o["ssid"] = s_wifi[i].ssid; o["bssid"] = s_wifi[i].bssid;
        o["rssi"] = s_wifi[i].rssi; o["ch"] = s_wifi[i].ch; o["auth"] = s_wifi[i].auth;
    }
    JsonArray bl = doc["ble"].to<JsonArray>();
    BleRes copy;
    for (int i = 0; i < s_bleCount; i++) {
        portENTER_CRITICAL(&s_bleMux);
        copy = s_ble[i];
        portEXIT_CRITICAL(&s_bleMux);
        JsonObject o = bl.add<JsonObject>();
        o["mac"] = copy.mac; o["name"] = copy.name;
        o["rssi"] = copy.rssi; o["airtag"] = copy.airtag;
    }
    if (gpsHasFix()) { doc["lat"] = gpsLatI() / 1e7; doc["lon"] = gpsLonI() / 1e7; }
    txDoc(doc);
}

void handleLine(const char *line) {
    JsonDocument doc;
    if (deserializeJson(doc, line)) { replyErr("invalid json"); return; }
    const char *cmd = doc["cmd"] | "";
    JsonVariantConst p = doc["params"];
    Serial.printf("[wdg] cmd %s\n", cmd);

    if (!strcmp(cmd, "status"))        return cmdStatus();
    if (!strcmp(cmd, "version"))       return cmdVersion();
    if (!strcmp(cmd, "sensor_data"))   return cmdSensorData();
    if (!strcmp(cmd, "gps_on"))        { gpsSetEnabled(true);  return replyOk(); }
    if (!strcmp(cmd, "gps_off"))       { gpsSetEnabled(false); return replyOk(); }
    if (!strcmp(cmd, "haptic"))        return replyOk("no haptic on t-deck");
    if (!strcmp(cmd, "ping"))          return replyOk("pong");
    if (!strcmp(cmd, "reboot")) {
        replyOk("rebooting");
        for (int i = 0; i < 20 && s_txLen; i++) { txPump(); delay(20); }
        delay(200);
        if (s_hooks.reboot) s_hooks.reboot(); else ESP.restart();
        return;
    }

    // Meshtastic (WDGWatch's "lora_*" names, MeshCore there).
    if (!strcmp(cmd, "lora_start"))    return replyOk("meshtastic always on");
    if (!strcmp(cmd, "lora_stop"))     return replyOk("meshtastic always on");
    if (!strcmp(cmd, "lora_send"))     return cmdLoraSend(p);
    if (!strcmp(cmd, "lora_history"))  return cmdLoraHistory();
    if (!strcmp(cmd, "lora_channels")) return cmdChannels();
    if (!strcmp(cmd, "lora_advert")) {
        if (s_hooks.sendNodeInfo && s_hooks.sendNodeInfo()) return replyOk("nodeinfo sent");
        return replyErr("nodeinfo not sent");
    }

    // T-Deck extras.
    if (!strcmp(cmd, "nodes"))         return cmdNodes(p);
    if (!strcmp(cmd, "wardrive"))      return cmdWardrive();

    // Passive recon.
    if (!strcmp(cmd, "recon_wifi")) {
        const char *e = startWifiScan();
        return e ? replyErr(e) : replyOk("wifi scanning");
    }
    if (!strcmp(cmd, "recon_ble")) {
        const char *e = startBleScan(p["duration"] | 10, p["active"] | false);
        return e ? replyErr(e) : replyOk("ble scanning");
    }
    if (!strcmp(cmd, "recon_stop"))    { stopScans(); return replyOk(); }
    if (!strcmp(cmd, "recon_results")) return cmdReconResults();

    // WDGWatch commands with no T-Deck equivalent.
    static const char *const kUnsupported[] = {
        "recon_deauth", "deauth_all", "sniffer_start", "sniffer_stop",
        "deauth_detect", "evil_twin", "evil_twin_stop",
        "nfc_scan", "nfc_stop", "nfc_save", "nfc_list", "nfc_delete",
        "nfc_download", "nfc_export", "compass", "watchface", "brightness",
    };
    for (const char *u : kUnsupported) {
        if (!strcmp(cmd, u)) return replyErr("unsupported");
    }
    replyErr("unknown command");
}

// ── Event bookkeeping on the loop task ───────────────────────────────────────
void serviceConnectionEvents(uint32_t now) {
    if (s_evConnect) {
        s_evConnect = false;
        Serial.println("[wdg] game connected");
        s_txHead = s_txLen = 0;
    }
    if (s_evAuthOk) {
        s_evAuthOk = false;
        Serial.println("[wdg] paired / encrypted");
        if (s_hooks.wakeScreen) s_hooks.wakeScreen();
        overlayShow("WDG LINK", "WATCH_DOGS\nconnected", false, 2500);
        liveFeedAddLine("[wdg] Watch Dogs Go connected", 0x07E0);
    }
    if (s_evAuthFail) {
        s_evAuthFail = false;
        Serial.println("[wdg] pairing failed");
        overlayShow("WDG LINK", "pairing failed", false, 3000);
    }
    if (s_evDisconnect) {
        s_evDisconnect = false;
        Serial.println("[wdg] game disconnected");
        s_txHead = s_txLen = 0;
        if (s_overlayIsPin) overlayHide();
        liveFeedAddLine("[wdg] Watch Dogs Go disconnected", 0xFD20);
    }
    // Not encrypted shortly after connecting: the peer is new and the OS is
    // about to ask for the PIN. Show it big, like WDGWatch's PAIRING overlay.
    if (s_connected && !s_encrypted && !s_overlayIsPin
        && (uint32_t)(now - s_connectedAtMs) >= kPinOverlayDelay) {
        char pin[8]; snprintf(pin, sizeof(pin), "%06lu", (unsigned long)s_pin);
        if (s_hooks.wakeScreen) s_hooks.wakeScreen();
        overlayShow("PAIRING - BLE PIN", pin, true, 0);
        s_overlayIsPin = true;
    }
    if (s_overlayIsPin && s_encrypted) overlayHide();
    if (s_overlay && s_overlayHideAtMs && (int32_t)(now - s_overlayHideAtMs) >= 0) overlayHide();

    if (s_connected && s_lastRxMs && (uint32_t)(now - s_lastRxMs) > kHeartbeatMs) {
        Serial.println("[wdg] heartbeat timeout - disconnecting");
        s_lastRxMs = 0;
        if (s_server && s_connHandle != 0xFFFF) s_server->disconnect(s_connHandle);
    }
}

void serviceCommands() {
    char line[kRxLineMax];
    for (;;) {
        bool have = false;
        portENTER_CRITICAL(&s_rxMux);
        if (s_rxCount) {
            memcpy(line, s_rxQueue[s_rxHead], kRxLineMax);
            s_rxHead = (s_rxHead + 1) % kRxQueue;
            s_rxCount--;
            have = true;
        }
        portEXIT_CRITICAL(&s_rxMux);
        if (!have) break;
        if (s_encrypted) handleLine(line);
    }
}

void serviceMeshEvents() {
    if (s_pendingMsgEvent && s_pendingMsgIdx >= 0) {
        s_pendingMsgEvent = false;
        if (s_connected && s_encrypted) {
            JsonDocument doc;
            doc["event"] = "lora_msg";
            const HistMsg &m = s_hist[s_pendingMsgIdx];
            doc["channel"] = m.ch; doc["text"] = m.text; doc["from"] = m.from;
            doc["name"] = m.name; doc["dm"] = m.dm; doc["hops"] = m.hops;
            doc["rssi"] = m.rssi; doc["snr"] = m.snr; doc["ts"] = m.ts;
            txDoc(doc);
        }
    }
    const int n = Nodes.count();
    if (s_lastNodeCount >= 0 && n > s_lastNodeCount && s_connected && s_encrypted) {
        char buf[64];
        snprintf(buf, sizeof(buf), "{\"event\":\"nodes\",\"count\":%d,\"new\":%d}",
                 n, n - s_lastNodeCount);
        txQueue(buf);
    }
    s_lastNodeCount = n;
}

void makeName() {
    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    static const char charset[] = "0123456789abcdefghjkmnpqrstuvwxyz";
    uint32_t seed = ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16)
                  | ((uint32_t)mac[4] << 8) | mac[5];
    char suffix[6];
    for (int i = 0; i < 5; i++) { suffix[i] = charset[seed % 32]; seed /= 32; }
    suffix[5] = '\0';
    snprintf(s_name, sizeof(s_name), "%s%s", WDG_LINK_NAME_PREFIX, suffix);
}

}  // namespace

// ── Public API ───────────────────────────────────────────────────────────────
void wdgLinkSetHooks(const WdgLinkHooks &hooks) { s_hooks = hooks; }

bool wdgLinkLoadEnabled() {
    Preferences p;
    if (!p.begin("wdglink", true)) return WDG_LINK_DEFAULT_ON;
    const bool on = p.getBool("on", WDG_LINK_DEFAULT_ON);
    p.end();
    return on;
}

void wdgLinkSaveEnabled(bool on) {
    Preferences p;
    if (!p.begin("wdglink", false)) return;
    p.putBool("on", on);
    p.end();
}

bool wdgLinkBegin() {
    if (s_running) return true;

    if (!s_txBuf) s_txBuf = (char *)psAlloc(kTxBufSize);
    if (!s_hist)  s_hist  = (HistMsg *)psAlloc(sizeof(HistMsg) * kHistoryMax);
    if (!s_wifi)  s_wifi  = (WifiRes *)psAlloc(sizeof(WifiRes) * kWifiMax);
    if (!s_ble)   s_ble   = (BleRes *)psAlloc(sizeof(BleRes) * kBleMax);
    if (!s_txBuf || !s_hist || !s_wifi || !s_ble) {
        Serial.println("[wdg] out of memory");
        return false;
    }

    // Wi-Fi/BT software coexistence aborts inside coex_core_enable() if Wi-Fi
    // modem sleep is off when the controller starts (see ble_keyboard.cpp).
    if (WiFi.getMode() != WIFI_OFF) WiFi.setSleep(true);

    makeName();
    s_pin = 100000 + (esp_random() % 900000);

    const size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    NimBLEDevice::init(s_name);
    if (!NimBLEDevice::getInitialized()) {
        Serial.println("[wdg] NimBLE host did not come up");
        return false;
    }
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
    NimBLEDevice::setSecurityAuth(/*bond=*/true, /*mitm=*/true, /*sc=*/true);
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_DISPLAY_ONLY);
    NimBLEDevice::setSecurityPasskey(s_pin);

    s_server = NimBLEDevice::createServer();
    s_server->setCallbacks(new ServerCb());
    NimBLEService *svc = s_server->createService(kNusService);
    s_tx = svc->createCharacteristic(kNusTx,
        NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::READ_AUTHEN);
    NimBLECharacteristic *rx = svc->createCharacteristic(kNusRx,
        NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::WRITE_AUTHEN);
    rx->setCallbacks(new RxCb());
    svc->start();

    NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
    NimBLEAdvertisementData advData;
    advData.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
    advData.setName(s_name);
    adv->setAdvertisementData(advData);
    NimBLEAdvertisementData scanData;
    scanData.setCompleteServices(NimBLEUUID(kNusService));
    adv->setScanResponseData(scanData);
    adv->start();

    s_running = true;
    s_lastNodeCount = Nodes.count();
    const size_t after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    Serial.printf("[wdg] advertising as %s  PIN %06lu  (%u KB internal RAM used, %d bond(s))\n",
                  s_name, (unsigned long)s_pin,
                  (unsigned)((before > after ? before - after : 0) / 1024),
                  NimBLEDevice::getNumBonds());
    char line[64];
    snprintf(line, sizeof(line), "[wdg] %s  PIN %06lu", s_name, (unsigned long)s_pin);
    liveFeedAddLine(line, 0x07E0);
    return true;
}

void wdgLinkEnd() {
    if (!s_running) return;
    stopScans();
    if (s_server && s_connHandle != 0xFFFF) s_server->disconnect(s_connHandle);
    NimBLEDevice::stopAdvertising();
    NimBLEDevice::deinit(true);
    s_server = nullptr;
    s_tx = nullptr;
    s_connected = s_encrypted = false;
    s_connHandle = 0xFFFF;
    s_txHead = s_txLen = 0;
    s_running = false;
    overlayHide();
    s_name[0] = '\0';
    Serial.println("[wdg] stopped");
}

bool wdgLinkRunning()   { return s_running; }
bool wdgLinkConnected() { return s_running && s_connected && s_encrypted; }
const char *wdgLinkName() { return s_name; }
uint32_t wdgLinkPin() { return s_pin; }

void wdgLinkForgetBonds() {
    if (s_running) NimBLEDevice::deleteAllBonds();
}

bool wdgLinkHoldsWifiModemSleep() { return s_running; }

void wdgLinkService(uint32_t nowMs) {
    if (!s_running) return;
    serviceConnectionEvents(nowMs);
    serviceCommands();
    serviceScans();
    serviceMeshEvents();
    txPump();
}

void wdgLinkNoteText(int chanIdx, uint32_t fromNodeId, bool isDm,
                     const char *text, float rssi, float snr, int hops) {
    if (!s_running || !s_hist || !text || !*text) return;
    HistMsg &m = s_hist[s_histHead];
    memset(&m, 0, sizeof(m));
    strlcpy(m.ch, isDm ? "dm" : chanName(chanIdx), sizeof(m.ch));
    nodeIdStr(fromNodeId, m.from, sizeof(m.from));
    const NodeEntry *e = Nodes.find(fromNodeId);
    if (e && e->shortName[0]) strlcpy(m.name, e->shortName, sizeof(m.name));
    else                      strlcpy(m.name, m.from + 5, sizeof(m.name));   // last 4 hex
    // "NAME: text", as WDGWatch shows MeshCore messages ("PipBoy: hello").
    snprintf(m.text, sizeof(m.text), "%s: %s", m.name, text);
    m.dm = isDm;
    m.hops = (int8_t)hops;
    m.rssi = (int16_t)rssi;
    m.snr = snr;
    m.ts = epochNow();
    s_pendingMsgIdx = s_histHead;
    s_pendingMsgEvent = true;
    s_histHead = (s_histHead + 1) % kHistoryMax;
    if (s_histCount < kHistoryMax) s_histCount++;
}

void wdgLinkStatusText(char *out, size_t outLen) {
    if (!s_running) { snprintf(out, outLen, "WDG Link off"); return; }
    snprintf(out, outLen, "WDG Link %s  PIN %06lu  %s  bonds=%d",
             s_name, (unsigned long)s_pin,
             wdgLinkConnected() ? "connected" : (s_connected ? "pairing" : "advertising"),
             NimBLEDevice::getNumBonds());
}

#endif  // HAS_WDG_LINK
