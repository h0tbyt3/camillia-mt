# WDG Link — T-Deck as a Watch Dogs Go companion

WDG Link turns a T-Deck / T-Deck Plus running Camillia into a BLE
companion for the Watch Dogs Go game (uConsole), speaking the same JSON-lines
protocol as LOCOSP's [WDGWatch / PipBoy-3000](https://github.com/LOCOSP/WDGWatch)
(`BLE_API_GUIDE.md`). The radio side is **Meshtastic** instead of MeshCore.

Code: `src/wdg_link.h`, `src/wdg_link.cpp`, plus a few hooks in `src/main_lvgl.cpp`.
Built only in the `tdeck` env (`-DHAS_WDG_LINK=1`).

## Use

- Off by default. Turn it on once from the serial console (115200) with
  `wdg on`. It stays on across reboots. At boot the Live feed then shows
  `[wdg] PipBoy-xxxxx  PIN nnnnnn`.
- The T-Deck advertises as `PipBoy-xxxxx`, which is the prefix the game scans for.
- First connection: the T-Deck wakes the screen and shows **PAIRING - BLE PIN**
  with 6 large digits. Type them on the uConsole. The bond is stored and later
  connections don't ask again.
- The PIN changes on every boot (as on WDGWatch). It only matters for the first pairing.
- Serial console (115200): `wdg` (status), `wdg on`, `wdg off` (saved in NVS),
  `wdg forget` (delete bonds).
- When the game connects, the T-Deck shows *WATCH_DOGS connected* for a moment.
  The mesh UI stays usable.

Pairing on Linux/uConsole without an agent in the game (same as WDGWatch):

```
bluetoothctl
agent KeyboardDisplay
default-agent
scan on            # wait for PipBoy-xxxxx
pair AA:BB:CC:DD:EE:FF   # type the PIN shown on the T-Deck
trust AA:BB:CC:DD:EE:FF
```

## Transport

| | |
|---|---|
| Service | `6E400001-B5A3-F393-E0A9-E50E24DCCA9E` (NUS) |
| RX (game → T-Deck) | `6E400002-…` write, needs an authenticated link |
| TX (T-Deck → game) | `6E400003-…` notify, needs an authenticated link |
| Framing | JSON, one object per line, `\n` terminated, chunked to the MTU |
| Watchdog | the link is dropped after 60 s with nothing received (send `ping`) |

## Commands

WDGWatch-compatible:

| Command | Answer / effect |
|---|---|
| `status` | `type, time, date, ntp, bat, bat_v, charging, heap, lora, mesh:"meshtastic", node_id, node_short, nodes, gps_*` |
| `version` | `version, codename:"T-Deck Link", hw, features[]` |
| `sensor_data` | battery, heap, PSRAM, uptime, GPS |
| `gps_on` / `gps_off` | turns the GPS on or off |
| `lora_send` `{"text":"…"}` | Meshtastic broadcast on the primary channel (index 0). Optional `"ch"`: index or name. Optional `"to":"!a1b2c3d4"` sends a DM. The message also appears in the T-Deck chat. |
| `lora_history` | `{"messages":[{ch,text,from,name,dm,hops,rssi,snr,ts}]}`: the last 20 messages received |
| `lora_advert` | sends our NODEINFO (the equivalent of MeshCore's advert) |
| `lora_start` / `lora_stop` | `ok`: Meshtastic stays on all the time |
| `recon_wifi` | passive Wi-Fi scan (async). A `scan_done` event follows. |
| `recon_ble` `{"duration":10,"active":false}` | BLE scan with AirTag (Find My) detection. A `scan_done` event follows. |
| `recon_stop` | stops the scan |
| `recon_results` | `{"wifi":[{ssid,bssid,rssi,ch,auth}],"ble":[{mac,name,rssi,airtag}],"lat","lon"}` |
| `haptic` | `ok` (the T-Deck has no vibration motor) |
| `reboot` | answers, then reboots |

T-Deck extras:

| Command | Answer |
|---|---|
| `ping` | `{"ok":true,"msg":"pong"}` (keepalive) |
| `lora_channels` | `{"channels":[{idx,name}]}` |
| `nodes` `{"offset":0,"limit":20,"pos_only":false}` | `{"type":"nodes","total","offset","count","nodes":[{id,short,long,lat,lon,pos:"node"/"heard",rssi,snr,hops,direct,mqtt,age_s,bat}]}`. `pos:"heard"` is the wardriving position (your GPS at the best sighting), the same one that goes to WDGWars. Max 40 per page. |
| `wardrive` | state of the SD log (`log_on, sd, lines, nodes_logged, skipped_no_fix, full`) + GPS |

Not supported (they answer `{"error":"unsupported"}`): `recon_deauth`,
`deauth_all`, `sniffer_*`, `deauth_detect`, `evil_twin*`, `nfc_*`, `compass`,
`watchface`, `brightness`.

## Events (pushed without a request)

```json
{"event":"lora_msg","channel":"LongFast","text":"ABCD: hola","from":"!a1b2c3d4","name":"ABCD","dm":false,"hops":1,"rssi":-97,"snr":6.5,"ts":1765900000}
{"event":"scan_done","wifi":23,"ble":41}
{"event":"nodes","count":57,"new":1}
```

As on WDGWatch, `text` in `lora_msg` carries the sender in front
(`"NAME: text"`), so a game that only shows `text` still shows who wrote it.

## Notes

- BLE and Wi-Fi share the radio: while WDG Link is on, Wi-Fi modem sleep stays
  on (required by the ESP32 coexistence), so the web config is a bit slower.
  `wdg off` restores full speed.
- The NimBLE stack takes ~30–40 KB of internal RAM. The buffers (TX, history,
  scan results) go to PSRAM.
- Test client: `tools/wdg_link_client.py` (`pip install bleak`).
