// wdg_link.h -- "WDG Link": Watch Dogs Go companion service for Camillia.
//
// Exposes this Meshtastic node to the Watch Dogs Go game (uConsole) over a
// BLE Nordic UART Service, speaking the same newline-delimited JSON protocol
// as LOCOSP/WDGWatch (PipBoy-3000), so the game can talk to a T-Deck the
// way it talks to the watch:
//
//   status / version / gps_on / gps_off / sensor_data
//   lora_send / lora_history / lora_advert / lora_start / lora_stop  (Meshtastic)
//   recon_wifi / recon_ble / recon_stop / recon_results               (passive)
//   nodes / wardrive                                                  (T-Deck extras)
//
// Events pushed to the game: lora_msg, scan_done, nodes (count grew).
//
// The NUS characteristics need an authenticated (PIN) link, exactly like
// WDGWatch after its BLE_PAIRING_CHANGE: the 6-digit PIN is shown on the
// T-Deck screen the first time the uConsole pairs; afterwards the bond is kept.
//
// Active attacks from WDGWatch (deauth, evil twin, sniffer) are intentionally
// not implemented; those commands answer {"error":"unsupported"}.
//
// Compiled only where HAS_WDG_LINK=1 (build flag). Everything here runs on the
// Arduino loop task except the NimBLE callbacks, which only set flags / copy
// bytes into buffers that wdgLinkService() drains.
#pragma once

#include <stdint.h>
#include <stddef.h>

#ifndef HAS_WDG_LINK
#define HAS_WDG_LINK 0
#endif

// Name prefix the game scans for. WDGWatch advertises "PipBoy-xxxxx"; keeping
// the prefix is what makes an unmodified game find the T-Deck.
#ifndef WDG_LINK_NAME_PREFIX
#define WDG_LINK_NAME_PREFIX "PipBoy-"
#endif

// Off until switched on ("wdg on" on the serial console, saved in NVS): the
// NimBLE stack costs internal RAM and forces Wi-Fi modem sleep while it runs.
#ifndef WDG_LINK_DEFAULT_ON
#define WDG_LINK_DEFAULT_ON 0
#endif

// Callbacks into main_lvgl.cpp, which owns the node identity, the UI refresh
// and the send paths. Any member may be null.
struct WdgLinkHooks {
    uint32_t    (*myNodeId)();
    const char *(*longName)();
    const char *(*shortName)();
    // Broadcast on a channel. ch < 0 = primary channel (index 0).
    bool        (*sendChannelText)(int ch, const char *text);
    bool        (*sendDirectText)(uint32_t to, const char *text);
    bool        (*sendNodeInfo)();
    void        (*reboot)();
    // Turn the panel on (the pairing PIN must be readable).
    void        (*wakeScreen)();
};

#if HAS_WDG_LINK

void wdgLinkSetHooks(const WdgLinkHooks &hooks);

// Persisted on/off switch (NVS namespace "wdglink").
bool wdgLinkLoadEnabled();
void wdgLinkSaveEnabled(bool on);

bool wdgLinkBegin();          // brings the NimBLE stack up and advertises
void wdgLinkEnd();            // tears the stack down (frees its DRAM)
bool wdgLinkRunning();
bool wdgLinkConnected();
const char *wdgLinkName();    // advertised name, "" when not running
uint32_t    wdgLinkPin();     // pairing PIN for this boot
void wdgLinkForgetBonds();

// Call every loop pass.
void wdgLinkService(uint32_t nowMs);

// Feed from the RX path: one received text message.
void wdgLinkNoteText(int chanIdx, uint32_t fromNodeId, bool isDm,
                     const char *text, float rssi, float snr, int hops);

// Espressif Wi-Fi/BT coexistence needs Wi-Fi modem sleep while BT is up;
// web_config.cpp asks this before turning modem sleep off.
bool wdgLinkHoldsWifiModemSleep();

// One-line status for the serial console.
void wdgLinkStatusText(char *out, size_t outLen);

#else  // !HAS_WDG_LINK

inline void wdgLinkSetHooks(const WdgLinkHooks &) {}
inline bool wdgLinkRunning() { return false; }
inline bool wdgLinkConnected() { return false; }
inline void wdgLinkService(uint32_t) {}
inline void wdgLinkNoteText(int, uint32_t, bool, const char *, float, float, int) {}
inline bool wdgLinkHoldsWifiModemSleep() { return false; }

#endif  // HAS_WDG_LINK
