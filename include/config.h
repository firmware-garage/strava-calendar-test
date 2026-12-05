#pragma once
// garmin-epd — shared config (no secrets in this file).
// Settings (Wi-Fi, Worker URL + relay token, timezone, second
// refresh hour) live in Preferences (NVS) and are entered on the web
// setup page at http://192.168.4.1/setup. There is no secrets.h
// file any more. The Garmin key lives only as a Worker secret.

// ---------- Display ----------
// 7.5" 800x480 B/W. GDEY075T7 driver covers both the Good Display
// GDEY075T7 and the Waveshare 7.5" V2 (same UC8179 panel).
// If your panel is the older GDEW075T7 (EK79655), change the driver in
// src/main.cpp to GxEPD2_750_T7 and rebuild.
#define DISPLAY_WIDTH 800
#define DISPLAY_HEIGHT 480

// DESPI-C02 wiring depends on the board (see platformio.ini envs).
// FireBeetle 2 ESP32-E (default):
//   DESPI-C02 BUSY -> GPIO 14
//   DESPI-C02 RES  -> GPIO 21
//   DESPI-C02 D/C  -> GPIO 22
//   DESPI-C02 CS   -> GPIO 13
//   DESPI-C02 SCK  -> GPIO 18
//   DESPI-C02 SDI  -> GPIO 23 (MOSI)
//   DESPI-C02 GND  -> GND
//   DESPI-C02 3.3V -> 3V3
//   DESPI-C02 RESE switch -> 0.47
//
// ESP32-S3 Supermini (BOARD_ESP32S3_SUPERMINI, env esp32s3_supermini):
//   The FireBeetle pins do not exist on the Supermini headers — only
//   GPIO 1-13, 43 and 44 are on the headers; 14, 18 and 21 are back
//   solder pads, and 22/23 are not broken out at all. This remap uses
//   header pins only, on the default FSPI bus (SCK 12, MOSI 11, SS 10):
//   DESPI-C02 BUSY -> GPIO 5
//   DESPI-C02 RES  -> GPIO 4
//   DESPI-C02 D/C  -> GPIO 2
//   DESPI-C02 CS   -> GPIO 10
//   DESPI-C02 SCK  -> GPIO 12
//   DESPI-C02 SDI  -> GPIO 11 (MOSI)
//   DESPI-C02 GND  -> GND
//   DESPI-C02 3.3V -> 3V3
//   DESPI-C02 RESE switch -> 0.47
//   All of these are safe, non-strapping header pins. Check your own
//   board's silkscreen first — "Supermini" is a generic third-party
//   format, not an official Espressif board, and variants differ.
#ifdef BOARD_ESP32S3_SUPERMINI
#define EPD_CS_PIN 10
#define EPD_DC_PIN 2
#define EPD_RST_PIN 4
#define EPD_BUSY_PIN 5
#define EPD_SCK_PIN 12
#define EPD_MOSI_PIN 11
#else
#define EPD_CS_PIN 13
#define EPD_DC_PIN 22
#define EPD_RST_PIN 21
#define EPD_BUSY_PIN 14
#define EPD_SCK_PIN 18
#define EPD_MOSI_PIN 23
#endif

// ---------- Time ----------
// America/Chicago. Week starts Sunday. Refresh is twice a day —
// midnight, plus a second refresh at the hour set on the setup page
// (default 16:00, see DEFAULT_SECOND_REFRESH_HOUR below). These are
// only the defaults: the stored Preferences values win once the
// device has been set up (see src/main.cpp "settings").
#define DEFAULT_TIMEZONE_STR "CST6CDT,M3.2.0,M11.1.0"  // POSIX TZ for Chicago
#define NTP_SERVER_1 "pool.ntp.org"
#define NTP_SERVER_2 "time.nist.gov"
#define DEFAULT_SECOND_REFRESH_HOUR 16  // 4 PM; midnight is also a refresh, fixed

// ---------- Units ----------
// Miles, feet, watts. Change only if you also change the labels in main.cpp.
#define METERS_PER_MILE 1609.344
#define METERS_PER_FOOT 0.3048

// ---------- Garmin (via Cloudflare Worker relay) ----------
// The device fetches only this week's activities (Sunday local date
// through today, via startDate/endDate) from the Worker in worker/,
// which does the Garmin Personal API calls (token + activity search)
// with TLS 1.3. The ESP32 cannot call Garmin directly: Garmin
// requires TLS 1.3 and this device's Arduino mbedTLS build only
// speaks TLS 1.2 (proven Dec 4, 2026). No per-ride calls — Zone 2
// time comes from powerTimeInZone_2 in the search summary itself.
// The business Garmin Connect Developer Program is NOT used here; it
// is enterprise-only. The Worker uses the free Personal API for one
// person's own data; the key is a Worker secret, never on the device.
// The Worker URL + relay token are entered on the setup page and
// stored in Preferences — there is no secrets.h file any more.
#define GARMIN_ACTIVITIES_PER_PAGE 50

// ---------- Web preview (no e-paper needed) ----------
// With WEB_PREVIEW_ENABLED set to 1, the ESP32 serves the exact
// 800x480 display image on your home Wi-Fi, in station mode only,
// at http://<mdns-name>.local/ (mDNS name is garmin-epd-<chip-id>,
// printed on Serial at boot) or at its DHCP IP (see src/main.cpp).
// The same drawing code renders to the e-paper and to a web canvas, so
// the page shows pixel-for-pixel what the panel would show, at native
// size. Preview mode stays awake to serve the page — use USB power,
// not the 3x AA pack. Set to 0 for normal battery-powered daily mode.
// The open Wi-Fi access point named WEB_PREVIEW_AP_SSID at
// 192.168.4.1 is started ONLY in setup mode (no credentials stored
// yet), because the device cannot join home Wi-Fi until you give it
// the SSID/password. After setup there is no AP: AP+STA mode was
// suspected of interfering with the outbound TLS connection to
// Garmin (token exchange HTTP -1, while the same key worked from a
// PC on the same network).
// WEB_PREVIEW_DRAW_EPAPER: in preview mode, also draw to the panel.
// Leave 0 while you have no panel attached — e-paper init can stall
// waiting on the BUSY pin with nothing connected. Set to 1 once the
// panel is wired and you want both the panel and the web page.
#define WEB_PREVIEW_ENABLED 1
#define WEB_PREVIEW_AP_SSID "garmin-epd"
#define WEB_PREVIEW_DRAW_EPAPER 0

// ---------- Power ----------
// Wake, fetch, draw, hibernate, then deep sleep until the next
// scheduled refresh (midnight or the second refresh hour).
// On a fetch/WiFi error, sleep 1 hour and retry so one bad refresh
// does not blank the display until the next scheduled time.
#define SLEEP_ON_ERROR_SEC (60 * 60)
#define WIFI_TIMEOUT_MS 20000
#define HTTP_TIMEOUT_MS 15000
