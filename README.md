[README.md](https://github.com/user-attachments/files/36266160/README.md)
# 📡 ESP32 Field Logger (`ALFA_V_3`) - FWCube Labs

An ultra-lightweight, standalone field logger based on the ESP32, specifically designed for ham radio operators doing portable activations (**POTA**, **SOTA**, and **Satellite**).

This firmware lets you log contacts in a 100% offline environment using your smartphone, tablet, or laptop with **instant local-first saving (<50 ms)**. When an internet connection is available, a background worker on **Core 0** automatically syncs your queue of pending QSOs with your main logbook via its REST API — without freezing the web interface during pileups.

**Built for Wavelog (and standalone ADIF):** This project integrates seamlessly with the open-source [Wavelog](https://github.com/wavelog/wavelog) logging platform, while remaining 100% usable without Wavelog via standard **ADIF 3.1.4** file downloads.

---

## ✨ Main Features (`ALFA_V_3`)

* **Dual Operating Modes:**
  * **Online (STA):** Connects automatically to your strongest known WiFi (`WiFiMulti`), starts mDNS (`http://logger.local`), and syncs UTC time via NTP.
  * **Offline (SoftAP + Captive Portal):** Starts the `POTA_LOGGER` WiFi access point with automatic UTC clock fallback from your phone/PC browser.
* **Instant Local-First QSO Saving (AJAX + Core 0 Sync):**
  * `POST /log` saves directly to LittleFS (`/log.adi` + `/queue.adi`) and updates the UI optimistically in **<50 ms** with zero page reloads.
  * A dedicated FreeRTOS background task on **Core 0** uploads pending QSOs to Wavelog asynchronously and updates sync badges (`⏳ Queued` → `✓ Wavelog`).
* **Smart Wavelog Station & Grid Sync:**
  * Fetches and caches your Wavelog station profiles (`/station_info`) so you can switch logbooks even when offline.
  * **Automatic `My Grid (TX)` Auto-Fill:** Automatically populates your station's `station_gridsquare` from the active Wavelog profile, while keeping the field **100% editable** (for non-Wavelog users or portable overrides) with a non-blocking mismatch warning and one-click restore link.
* **Collapsible Activation Panel (`POTA` / `SOTA` / `Satellite`):**
  * **POTA:** Writes `MY_SIG`, `MY_SIG_INFO`, `MY_POTA_REF` and Park-to-Park (`SIG`, `SIG_INFO`, `POTA_REF`).
  * **SOTA:** Writes `MY_SIG`, `MY_SIG_INFO`, `MY_SOTA_REF` and Summit-to-Summit (`SIG`, `SIG_INFO`, `SOTA_REF`).
  * **Satellite:** Writes `PROP_MODE=SAT`, `SAT_NAME`, `FREQ_RX`, and `BAND_RX`. Accepts both OSCAR designators (`SO-50`, `AO-123`) and commercial names (`SAUDISAT-1C`, `ASRTU-1`). In **FM** mode, known satellite TX/RX frequencies and bands auto-fill automatically; in **SSB** mode, TX/RX fields clear for manual transponder entry.
* **Field-Ready Logging Helpers:**
  * **Auto RST:** Defaults to `59` for voice/FM/digital-voice modes (`SSB`, `FM`, `AM`, `DMR`, `DSTAR`, `C4FM`) and `599` for `CW`, `RTTY`, `FT8`, `FT4`, `JS8`, resetting automatically after every QSO.
  * **Live Dupe Check:** Non-blocking warning banner when `Callsign + Band + Mode` matches an existing contact on the same UTC day.
  * **Session Stats Bar:** Shows **Today (UTC)** with a `X / 10` POTA activation progress indicator, **Total Log**, and **Wavelog Queue**.
  * **Live Distance & Azimuth:** Calculates Haversine distance (`km`) and beam heading (`°` + compass) from `My Grid` and `Contact Grid`.
* **Inline QSO Management:**
  * View the last 10 QSOs (or expand all), search by callsign/reference/satellite, **edit** any field in a modal, or **delete** contacts (atomically updating both `/log.adi` and `/queue.adi`).
* **Fast, Bilingual, Mobile-First Web UI (`EN / ES`):**
  * Responsive layout for both smartphones and desktop browsers, pre-compressed with **Gzip (`~17 KB`)** in `PROGMEM` with `ETag` / `304 Not Modified` caching.
  * Built-in **Leaflet Map** with contact markers, TX→RX path lines, and distance popups.

---

## 📦 Folder Structure (`ALFA_V_3/`)

```text
ALFA_V_3/
├── ALFA_V_3.ino       # Main ESP32 firmware (WiFi, LittleFS, ADIF, Wavelog API, WebServer)
├── web_ui.h           # Pre-compressed Gzip Web UI array in PROGMEM (required to compile)
├── extras/
│   └── index.html     # Uncompressed HTML/CSS/JS source (ignored by Arduino IDE)
└── README.md          # This guide
```

> [!NOTE]
> `web_ui.h` must remain in the same folder as `ALFA_V_3.ino` when compiling in Arduino IDE. The `extras/` folder is automatically ignored by Arduino IDE and holds the readable source of the Web UI.

---

## 🛠️ 1. Requirements & Flashing (Arduino IDE)

* **Board:** Any standard ESP32 board (tested on **ESP32-D0WD-V3 / ESP32 Dev Module**).
* **Board Package:** **ESP32 Arduino Core 3.x** (tested on `3.3.12`).
* **External Libraries:** **None required** — uses only built-in ESP32 libraries (`WiFi`, `WiFiMulti`, `WebServer`, `LittleFS`, `ESPmDNS`, `DNSServer`, `HTTPClient`, `WiFiClientSecure`).
* **Partition Scheme:** Default 4MB with spiffs/LittleFS (`1.3 MB` app partition — sketch uses ~95% flash).

---

## ⚙️ 2. Pre-Flight Configuration

Before flashing, open `ALFA_V_3.ino` and customize your Wavelog and default WiFi settings:

### Wavelog API Setup (Optional — skip if using ADIF-only)

```cpp
// --- Wavelog API Setup (Don't forget to edit this before flashing!) ---
const char* wavelog_api_url = "https://YOUR_DOMAIN/index.php/api/qso"; // URL pointing to your Wavelog/Cloudlog QSO API endpoint
const char* wavelog_api_key = "YOUR_API_KEY_HERE";                     // Your Wavelog API key (Read/Write permissions required)
```

### Default WiFi Setup

```cpp
wifiMulti.addAP("YOUR_WIFI_SSID", "YOUR_WIFI_PASSWORD"); // Change this to your home or phone hotspot WiFi details!
```

> [!TIP]
> You can add or remove additional WiFi networks (such as mobile hotspots or club repeaters) directly from the Web UI later using the ⚙️ and 🗑️ toolbar buttons — no reflashing needed.

---

## 🔑 3. Setting Up the Wavelog API & Grid Sync

1. Log into your **Wavelog** account.
2. Go to **Admin → API**.
3. Click **Create API Key** and ensure **Read & Write** permissions are enabled.
4. Paste the URL and API key into `ALFA_V_3.ino`.

### Automatic Station Grid Sync
When online (or using cached profiles offline), `ALFA_V_3` queries `/station_info` and **automatically fills `My Grid (TX)`** with the `station_gridsquare` configured in your selected Wavelog profile.

* If you edit `My Grid (TX)` manually to a different locator, `ALFA_V_3` keeps it editable and displays a non-blocking warning (`⚠️ Wavelog uses <GRID> [Use <GRID>]`) so you can fix it in one tap and avoid `HTTP 400` rejections from Wavelog.

---

## 💻 4. Web Interface Guide

* **Online Mode:** Connect to `http://logger.local` (or check the IP printed in the Serial Monitor at `115200` baud).
* **Offline Mode:** Connect your phone/PC to the **`POTA_LOGGER`** WiFi network. A captive portal will open automatically, or navigate to `http://logger.local` / `http://192.168.4.1`.

### 🛠️ Toolbar
* **⚙️ Add WiFi:** Scan nearby networks or enter a hidden SSID and save to flash.
* **🗑️ Manage Saved WiFis:** Remove custom WiFi networks stored in LittleFS.
* **🗺️ View Map:** Toggle the interactive Leaflet contact map (requires internet on your viewing device for OpenStreetMap tiles).
* **🔄 Reboot:** Soft-reset the ESP32 (useful to force a fresh WiFi scan after enabling a mobile hotspot).
* **EN / ES:** Instant language toggle persisted in your browser.

### 🛰️ Built-in FM Satellite Presets
When **Program = `SAT`** and **Mode = `FM`**, typing any of these names (with or without hyphens/spaces, OSCAR or commercial name) auto-fills TX frequency, TX band, and RX frequency:

| Satellite (OSCAR) | Commercial Alias | TX / Uplink (MHz) | RX / Downlink (MHz) |
| :--- | :--- | :---: | :---: |
| `SO-50` | `SAUDISAT-1C` | `145.850` (2m) | `436.795` (70cm) |
| `ISS` | `ARISS` / `ZARYA` | `145.990` (2m) | `437.800` (70cm) |
| `AO-91` | `RADFXSAT` | `435.250` (70cm) | `145.960` (2m) |
| `AO-92` | `FOX-1D` | `435.350` (70cm) | `145.880` (2m) |
| `AO-85` | `FOX-1A` | `435.170` (70cm) | `145.980` (2m) |
| `PO-101` | `DIWATA-2` | `437.500` (70cm) | `145.900` (2m) |
| `SO-121` | `HADES-D` | `145.875` (2m) | `436.663` (70cm) |
| `SO-124` | `HADES-R` | `145.925` (2m) | `436.888` (70cm) |
| `SO-125` | `HADES-ICM` | `145.875` (2m) | `436.663` (70cm) |
| `MO-122` | `MESAT-1` | `145.910` (2m) | `435.810` (70cm) |
| `AO-123` | `ASRTU-1` | `145.850` (2m) | `435.400` (70cm) |
| `SONATE-2` | `SO-120` | `145.825` (2m) | `437.025` (70cm) |
| `AO-27` | `EYESAT-1` | `145.850` (2m) | `436.795` (70cm) |
| `IO-86` | `LAPAN-A2` | `145.880` (2m) | `435.880` (70cm) |
| `CAS-3H` | `LILACSAT-2` | `144.350` (2m) | `437.200` (70cm) |
| `FO-118` | `CAS-5A` | `145.925` (2m) | `435.600` (70cm) |
| `TEVEL-1`..`8` | `TEVEL` | `145.970` (2m) | `436.400` (70cm) |

> [!TIP]
> When **Mode = `SSB`**, TX and RX frequencies are cleared automatically so you can enter linear transponder frequencies manually.

### 📡 Data Management
* **Edit / Delete QSOs:** If a QSO is still `⏳ Queued`, editing or deleting it updates both `/log.adi` and `/queue.adi`. If it was already uploaded (`✓ Wavelog`), changes apply locally to `/log.adi` (Wavelog's `/api/qso` endpoint only supports inserting QSOs, so remember to update/delete it in Wavelog as well).
* **Download ADIF Log:** Exports `/log.adi` (`FWCUBE_pota_log.adi`) with ADIF 3.1.4 headers.
* **Sync Offline QSOs:** Manually triggers queue synchronization with Wavelog.
* **Erase Log Memory:** Wipes `/log.adi` and `/queue.adi`. Always download your ADIF log first!

---

## ⚡ 5. Performance & Customizing the Web UI

* **Gzip Web UI (`web_ui.h`):** Serving pre-compressed Gzip HTML (`~17 KB` vs `~72 KB` raw) saves ~55 KB of flash and speeds up loading over SoftAP.
* **Low Latency:** `WiFi.setSleep(false)` and `server.enableDelay(false)` (`TCP_NODELAY`) combined with RAM-cached counters (`cachedLogCount`, `cachedQueueCount`), chunked `/getlog` streaming, and non-blocking LED feedback keep `POST /log` around **~35 ms** with **~190 KB** free heap.
* **Modifying the UI:** If you edit `extras/index.html`, re-compress it into `web_ui.h` (keeping `\n` line breaks intact for JS comments) before compiling in Arduino IDE.

---

## 📄 License and Credits

**ESP32 FIELD LOGGER © 2026 by EA1FWG (FWCube Labs)**  
Licensed under **CC BY-NC-ND 4.0**

🌐 Visit us at: [www.fwcubelabs.radiogalena.es](https://www.fwcubelabs.radiogalena.es)

A special thanks to the [Wavelog](https://github.com/wavelog/wavelog) project for providing such a robust, open-source logging platform.
