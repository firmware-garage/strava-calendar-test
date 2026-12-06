/*
 * garmin-epd
 *
 * FireBeetle 2 ESP32-E + 7.5" e-paper (800x480, B/W) + DESPI-C02
 * Shows this week's Garmin stats (Sunday start, miles) alongside a
 * generic month calendar. Refreshes twice a day — midnight, plus a
 * second refresh at a configurable hour (default 4 PM) — then deep
 * sleeps between refreshes.
 *
 * Power: 3x AA (4.5 V) -> low-quiescent 3.3 V buck -> FireBeetle 3V3.
 * Do NOT feed 4.5 V straight into 3V3. See README.md "Power".
 *
 * Layout (800x480, landscape) — matches docs/sample-layout.webp:
 *   Top bar    : Tuesday, December 1, 2026 | Week: Sun Nov 29 - Sat Dec 5
 *   Left       : December 2026 month grid, Sunday start, today highlighted
 *   Right top  : THIS WEEK — total distance / time / elevation
 *   Right mid  : CYCLING — max power, Zone 2 time, avg power, longest ride
 *   Right bot  : TIME BY SPORT pie chart, by moving time (not distance)
 *
 * Garmin flow (per wake) — via a Cloudflare Worker relay, NOT
 * directly to Garmin. The ESP32's Arduino mbedTLS build only
 * speaks TLS 1.2, and personal.connectapi.garmin.com requires
 * TLS 1.3 (proven Dec 4, 2026: TLS 1.2 fails with a
 * protocol_version fatal alert, TLS 1.3 succeeds, on the same
 * PC/network — and the ESP32, Windows schannel and mbedTLS all
 * fail while Python/OpenSSL succeeds). Direct ESP32 -> Garmin
 * therefore cannot work at all, and no amount of retrying the
 * token exchange will fix it. The Worker (see worker/) does the
 * TLS 1.3 part — it exchanges the Garmin Personal API key for a
 * 24-hour token and fetches the activity search — and hands the
 * ESP32 the same JSON over HTTPS to Cloudflare's edge, which the
 * ESP32 can reach over TLS 1.2. The Garmin key lives only as a
 * Worker secret, never on the ESP32; the ESP32 authenticates to
 * the Worker with a relay token (X-Relay-Token header).
 *   GET <worker-url>/activities
 *     ?startDate=<Sunday, YYYY-MM-DD>&endDate=<today, YYYY-MM-DD>
 *   The Worker returns one page of SummarizedActivityDTO records.
 *   Zone 2 time comes straight from each ride's powerTimeInZone_2
 *   field in that same summary — no extra per-ride calls, unlike
 *   the old Strava version.
 *
 * Web preview (no e-paper needed):
 *   With WEB_PREVIEW_ENABLED in include/config.h (default on), the ESP32
 *   serves the exact same 800x480 image as a 1-bit BMP on your home
 *   Wi-Fi, in station mode only — no access point, except in setup
 *   mode (see below). Reach it at http://<mdns-name>.local/ (the
 *   mDNS name is printed on Serial at boot, e.g. garmin-epd-a1b2,
 *   unique per device from its chip ID) or at its DHCP IP, also
 *   printed on Serial. The page shows it at native size, 1:1 pixels.
 *   The drawing code below is shared: drawFrame() draws once to the
 *   e-paper and once to an in-memory GFXcanvas1, so the web image is
 *   pixel-for-pixel what the panel would show. Preview mode stays awake
 *   (no deep sleep) so the page keeps serving — use USB power, not the
 *   3x AA pack, while previewing. Set WEB_PREVIEW_ENABLED to 0 for the
 *   normal battery-powered daily mode.
 *   Setup mode (no credentials stored yet) is the one exception: the
 *   device starts an open Wi-Fi access point "garmin-epd" at
 *   192.168.4.1 and serves the setup page there, because it cannot
 *   join your home Wi-Fi until you give it the SSID/password.
 *   STA-only after setup is deliberate: station mode uses only
 *   your home router for DNS and gateway, like any other client
 *   on the network. (AP+STA was once suspected of causing the
 *   Garmin HTTP -1; that turned out to be TLS 1.3, not AP+STA —
 *   see the Garmin flow above. STA-only is kept anyway, it is
 *   simpler and the mDNS name is unique per device.)
 *
 * Everything runs in setup(). loop() is empty in normal mode — the chip
 * deep sleeps. In preview mode loop() serves the web server.
 * Cut the FireBeetle's low-power pad (see README) to kill the RGB LED
 * on battery and drop sleep current to ~13 uA.
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <SPI.h>
#include <time.h>
#include <math.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Adafruit_GFX.h>
#include <GxEPD2_BW.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSans12pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold18pt7b.h>
#include <Fonts/FreeSansBold24pt7b.h>

#include "config.h"
#include <Preferences.h>
// NOTE: there is no include/secrets.h in this project any more.
// Wi-Fi, the Worker URL + relay token, timezone and refresh hour
// are stored in Preferences (NVS) and entered on the web setup
// page — see "settings" below and README.md "First-time setup".
// The Garmin Personal API key itself is NOT on the device: it
// lives only as a secret on the Cloudflare Worker (see worker/).

// ---------------------------------------------------------------- display
// GDEY075T7 driver covers the Good Display GDEY075T7 and the Waveshare
// 7.5" V2 (same UC8179 panel, 800x480). For the older GDEW075T7 panel,
// change this line to GxEPD2_750_T7.
GxEPD2_BW<GxEPD2_750_GDEY075T7, GxEPD2_750_GDEY075T7::HEIGHT>
    display(GxEPD2_750_GDEY075T7(EPD_CS_PIN, EPD_DC_PIN, EPD_RST_PIN, EPD_BUSY_PIN));

// Web preview canvas: the same 800x480, 1-bit framebuffer the e-paper
// would show. GxEPD_BLACK is 0 and GxEPD_WHITE is 1, which is also the
// bit polarity of GFXcanvas1, so the same draw calls produce the same
// bytes for both targets.
static GFXcanvas1 previewCanvas(DISPLAY_WIDTH, DISPLAY_HEIGHT);
static WebServer webServer(80);
static bool previewEnabled = false;
static bool epaperEnabled = false;
static bool previewOk = false;

// ---------------------------------------------------------------- types
struct WeekStats {
  double totalDistanceM = 0;   // metres, all sports
  long totalMovingSec = 0;
  double totalElevationM = 0;
  int activityCount = 0;

  // Time by sport, in seconds of moving_time. The pie chart is drawn
  // from these three (+ other). Slices with 0 seconds are hidden.
  long rideSec = 0;
  long runSec = 0;
  long swimSec = 0;
  long otherSec = 0;
  double rideDistM = 0;
  double runDistM = 0;
  double swimDistM = 0;

  // Cycling only
  long maxWatts = 0;           // best max_watts across rides this week
  long z2Sec = 0;              // summed power Zone 2 time across rides
  double rideAvgWattsSum = 0;  // weighted by ride time, for avg power
  long rideAvgWattsSec = 0;
  double longestRideM = 0;
  int rideCount = 0;
  bool hasPower = false;       // true if any ride reported power / zones
};

static WeekStats stats;
// One flag per day of the current month (index 1-31): true when at
// least one activity started that day. Filled in fetchWeek() from
// the month's activities, drawn as a dot in drawCalendar().
static bool activityDays[32] = {false};
// Year-to-date total distance (metres), all sports, Jan 1 to today.
// -1 means the /ytd call has not succeeded yet; the row shows "--".
static double g_ytdDistanceM = -1;
static String lastError = "";

// Distinct error shown when the Garmin key is expired or invalid
// (the Worker returns 401 when Garmin rejects the key). Kept short
// so it fits drawError's single 12pt line; the preview page adds
// the pointer. The key lives on the Worker, not the device —
// replacing it is `wrangler secret put GARMIN_API_KEY` + deploy,
// no ESP32 change. The 24-hour access token is auto-renewed on
// every Worker call — only the key itself (max 1 year) needs
// manual replacement.
static const char* KEY_EXPIRED_MSG = "Garmin key expired or invalid";
// Distinct error shown when the Worker rejects the relay token
// (HTTP 401 from the Worker for a bad/missing X-Relay-Token).
static const char* RELAY_TOKEN_MSG = "Relay token rejected - check Setup";
static struct tm nowLocal;

// ---------------------------------------------------------------- settings
// Wi-Fi, Worker URL + relay token, timezone and the second refresh
// hour are NOT hard-coded and NOT in a secrets.h file. They live in
// Preferences (NVS, namespace "garmin-epd") and are entered on the
// web setup page at http://192.168.4.1/setup — the same pattern as
// the Portal e-ink calendar (plug in USB, the AP comes up, open the
// page). The Wi-Fi password and relay token are never printed to
// Serial and never echoed back in the setup form. The Garmin key is
// not stored here at all — it is a Worker secret (see worker/).
// Refresh schedule (see sleepUntilNextRefresh): twice a day —
// midnight, plus a second refresh at g_secondRefreshHour (default
// 16:00, set on the setup page). Midnight is fixed, not a setting.
static String g_wifiSsid = "";
static String g_wifiPass = "";
static String g_workerUrl = "";
static String g_relayToken = "";
static String g_tzStr = DEFAULT_TIMEZONE_STR;
static int g_secondRefreshHour = DEFAULT_SECOND_REFRESH_HOUR;
static bool setupMode = false;  // true when no credentials are stored
// mDNS name, unique per device: "garmin-epd-" + low 16 bits of the
// chip ID in hex, e.g. garmin-epd-a1b2. Two devices on the same
// home Wi-Fi must not share an mDNS name, or neither resolves
// reliably. Also used as the DHCP hostname.
static String g_mdnsName = "";
static String previewBaseUrl() {
  if (setupMode) return "http://192.168.4.1";
  if (g_mdnsName.length() > 0) return "http://" + g_mdnsName + ".local";
  return "http://garmin-epd.local";
}
static bool rebootPending = false;
static unsigned long rebootAt = 0;
// /refresh is handled asynchronously (see handleRefresh): the web
// handler only sets this flag and redirects, and loop() does the
// fetch. Doing the fetch inside the handler blocked the web server
// for seconds and Chrome showed ERR_CONNECTION_RESET, even though
// the fetch itself succeeded.
static bool refreshRequested = false;
// Web-preview auto-refresh: the scheduled instant (epoch) of the last
// auto refresh, and when the clock was last checked. Checked every
// 30 s in loop() while preview stays awake.
static time_t lastAutoRefreshEpoch = 0;
static unsigned long lastPreviewCheckMs = 0;

static void loadSettings() {
  Preferences prefs;
  if (!prefs.begin("garmin-epd", true)) return;  // read-only
  g_wifiSsid = prefs.getString("wifi_ssid", "");
  g_wifiPass = prefs.getString("wifi_pass", "");
  g_workerUrl = prefs.getString("worker_url", "");
  g_relayToken = prefs.getString("relay_token", "");
  // Old firmware stored a Garmin key here; it is no longer used —
  // the key lives on the Worker now. The stored value is ignored
  // (and cleared on the next save from the setup page).
  g_tzStr = prefs.getString("tz", DEFAULT_TIMEZONE_STR);
  g_secondRefreshHour = prefs.getUChar("refresh2_hr", DEFAULT_SECOND_REFRESH_HOUR);
  prefs.end();
  if (g_secondRefreshHour < 0 || g_secondRefreshHour > 23) g_secondRefreshHour = DEFAULT_SECOND_REFRESH_HOUR;
}

static bool hasCredentials() {
  return g_wifiSsid.length() > 0 && g_workerUrl.length() > 0 &&
         g_relayToken.length() > 0;
}

// Escape text for a value="..." attribute in the setup form.
static String htmlEscape(const String &s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out += c;
  }
  return out;
}

// ---------------------------------------------------------------- helpers
static double toMiles(double metres) { return metres / METERS_PER_MILE; }
static double toFeet(double metres) { return metres / METERS_PER_FOOT; }

static String fmtHours(long seconds) {
  long h = seconds / 3600;
  long m = (seconds % 3600) / 60;
  char buf[16];
  snprintf(buf, sizeof(buf), "%ldh %02ldm", h, m);
  return String(buf);
}
static String fmtHours1dp(long seconds) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%.1f h", seconds / 3600.0);
  return String(buf);
}
static String fmtMiles(double metres, int decimals = 1) {
  char buf[24];
  snprintf(buf, sizeof(buf), "%.*f mi", decimals, toMiles(metres));
  return String(buf);
}

static bool connectWiFi() {
  Serial.print("WiFi: connecting to ");
  Serial.println(g_wifiSsid);
  // Station mode only — deliberately no AP+STA. The access point
  // is started only in setup mode (startWebPreview), where there
  // are no credentials to join with yet. After setup the device
  // is a plain station on your home Wi-Fi, using only your home
  // router for DNS and gateway. AP+STA was suspected of
  // interfering with the outbound TLS connection to Garmin
  // (token exchange returning HTTP -1, while the same key worked
  // from a PC on the same network).
  if (g_mdnsName.length() == 0) {
    char buf[24];
    snprintf(buf, sizeof(buf), "garmin-epd-%04x",
             (unsigned)(ESP.getEfuseMac() & 0xffff));
    g_mdnsName = String(buf);
  }
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(g_mdnsName.c_str());
  WiFi.begin(g_wifiSsid.c_str(), g_wifiPass.c_str());
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_TIMEOUT_MS) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() != WL_CONNECTED) {
    lastError = "WiFi failed";
    Serial.println("WiFi: FAILED");
    return false;
  }
  Serial.print("WiFi: connected, IP ");
  Serial.println(WiFi.localIP());
  // mDNS, so the preview is reachable by name on the home
  // network: http://<name>.local/ (e.g. garmin-epd-a1b2.local).
  // Windows usually resolves .local in Chrome; if it does not,
  // use the DHCP IP printed above.
  if (MDNS.begin(g_mdnsName.c_str())) {
    MDNS.addService("http", "tcp", 80);
    Serial.print("mDNS: http://");
    Serial.print(g_mdnsName);
    Serial.println(".local/");
  } else {
    Serial.println("mDNS: failed to start — use the DHCP IP above");
  }
  return true;
}

static bool syncTime() {
  configTime(0, 0, NTP_SERVER_1, NTP_SERVER_2);
  setenv("TZ", g_tzStr.c_str(), 1);
  tzset();
  // Wait up to 10 s for NTP.
  for (int i = 0; i < 20; i++) {
    time_t t = time(nullptr);
    if (t > 1700000000L) {
      localtime_r(&t, &nowLocal);
      // Note: struct tm has no tm_zone in this toolchain, so the
      // zone is not printed here.
      Serial.printf("Time: %04d-%02d-%02d %02d:%02d\n",
                    nowLocal.tm_year + 1900, nowLocal.tm_mon + 1, nowLocal.tm_mday,
                    nowLocal.tm_hour, nowLocal.tm_min);
      return true;
    }
    delay(500);
  }
  lastError = "NTP failed";
  return false;
}

// Epoch (UTC seconds) for the most recent Sunday at 00:00 local time.
// Today is included: if today is Sunday, after = today 00:00.
static time_t sundayEpoch() {
  struct tm s = nowLocal;
  s.tm_hour = 0; s.tm_min = 0; s.tm_sec = 0;
  s.tm_isdst = -1;
  // tm_wday: 0 = Sunday. Subtract that many days.
  time_t midnight = mktime(&s);
  return midnight - (time_t)nowLocal.tm_wday * 86400;
}

static time_t saturdayEpoch() { return sundayEpoch() + 6 * 86400; }

// ---------------------------------------------------------------- Garmin
// Garmin data comes via the Cloudflare Worker relay (see worker/),
// NOT directly from Garmin. The ESP32 cannot speak TLS 1.3 and
// Garmin requires it — see the file header. The Worker returns
// Garmin's SummarizedActivityDTO array unchanged, so the parsing
// below is the same as it was for a direct Garmin response.
static String isoDate(const struct tm &d) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
           d.tm_year + 1900, d.tm_mon + 1, d.tm_mday);
  return String(buf);
}

// Sport group from Garmin's activityType.typeKey (a string, e.g.
// "cycling", "road_biking", "trail_running", "lap_swimming").
static String sportGroup(const String &typeKey) {
  if (typeKey == "cycling" || typeKey == "road_biking" ||
      typeKey == "mountain_biking" || typeKey == "indoor_cycling" ||
      typeKey == "virtual_ride")
    return "Ride";
  if (typeKey == "running" || typeKey == "trail_running" ||
      typeKey == "treadmill_running" || typeKey == "track_running" ||
      typeKey == "indoor_running")
    return "Run";
  if (typeKey == "swimming" || typeKey == "lap_swimming" ||
      typeKey == "open_water_swimming")
    return "Swim";
  return "Other";
}

// Format a local date as YYYY-MM-DD for the Worker's startDate/endDate.
static bool fetchWeek() {
  struct tm sun; time_t su = sundayEpoch(); localtime_r(&su, &sun);
  // Fetch the whole month, not just the week: the calendar dots
  // need every activity day from the 1st through today. Week stats
  // are still computed only from activities on or after Sunday
  // (see the date check in the loop below), so the totals do not
  // change — only the date range fetched does.
  struct tm first; time_t f = mktime(&nowLocal); localtime_r(&f, &first);
  first.tm_mday = 1; first.tm_hour = 0; first.tm_min = 0; first.tm_sec = 0;
  first.tm_isdst = -1;
  mktime(&first);
  String monthStart = isoDate(first);
  String weekStart = isoDate(sun);
  String todayStr = isoDate(nowLocal);
  // The Worker URL is stored as the full /activities URL. If the
  // user pasted just the Worker root, append /activities here.
  String url = g_workerUrl;
  url.trim();
  if (!url.endsWith("/activities")) {
    if (url.endsWith("/")) url += "activities";
    else url += "/activities";
  }
  url += "?startDate=" + monthStart +
         "&endDate=" + todayStr;
  WiFiClientSecure client;
  client.setInsecure();  // Cloudflare edge, personal display. See README.
  client.setTimeout(HTTP_TIMEOUT_MS / 1000);
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.begin(client, url);
  http.addHeader("X-Relay-Token", g_relayToken);
  http.addHeader("Accept", "application/json");
  unsigned long t0 = millis();
  int code = http.GET();
  Serial.printf("Worker GET: HTTP %d in %lu ms, error: %s\n",
                code, millis() - t0, http.errorToString(code).c_str());
  String payload = http.getString();
  http.end();
  if (code != HTTP_CODE_OK) {
    Serial.printf("Worker activities: HTTP %d %s\n", code, payload.c_str());
    if (code == 401) {
      // The Worker returns 401 for two different reasons, and the
      // body tells them apart: "unauthorized" is the relay token,
      // "garmin token failed" is the Garmin key. The display shows
      // the matching distinct error so the fix is obvious.
      if (payload.indexOf("garmin") >= 0) {
        Serial.println("Worker: Garmin key expired or invalid — rotate it on the Worker (wrangler secret put GARMIN_API_KEY)");
        lastError = KEY_EXPIRED_MSG;
      } else {
        Serial.println("Worker: relay token rejected — check the token in Setup");
        lastError = RELAY_TOKEN_MSG;
      }
    } else {
      lastError = "Garmin relay failed";
    }
    return false;
  }
  // Garmin's SummarizedActivityDTO has ~225 fields per activity
  // (about 3-4 KB each), far more than this display needs. Parse
  // only the fields below — without a filter, a full week of
  // activities would not fit in RAM.
  JsonDocument filter;
  filter[0]["distance"] = true;
  filter[0]["movingDuration"] = true;
  filter[0]["duration"] = true;
  filter[0]["elevationGain"] = true;
  filter[0]["avgPower"] = true;
  filter[0]["maxPower"] = true;
  filter[0]["powerTimeInZone_2"] = true;
  filter[0]["startTimeLocal"] = true;
  filter[0]["activityType"]["typeKey"] = true;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload,
      DeserializationOption::Filter(filter));
  if (err) {
    Serial.printf("Garmin parse failed: %s\n", err.c_str());
    lastError = "Garmin parse failed";
    return false;
  }
  JsonArray acts = doc.as<JsonArray>();
  for (int d = 1; d < 32; d++) activityDays[d] = false;
  Serial.printf("Garmin: %d activities this month\n", acts.size());

  stats.activityCount = 0;
  for (JsonObject a : acts) {
    // Activity date, from startTimeLocal ("2026-12-04 10:30:00").
    // The dot is set for every activity in the month, even one
    // before Sunday; the week stats below are only for activities
    // on or after Sunday.
    String actDate = "";
    const char* stl = a["startTimeLocal"];
    if (stl) actDate = String(stl).substring(0, 10);
    int actDay = 0;
    if (actDate.length() == 10 && actDate.substring(0, 7) == todayStr.substring(0, 7)) {
      actDay = actDate.substring(8, 10).toInt();
      if (actDay >= 1 && actDay <= 31) activityDays[actDay] = true;
    }
    if (actDate.length() > 0 && actDate < weekStart) {
      // Before this week: dot only, no week stats.
      continue;
    }
    stats.activityCount++;
    // activityType is an object: {"typeKey": "cycling", ...}.
    String typeKey = "";
    const char* tk = a["activityType"]["typeKey"];
    if (tk) typeKey = tk;
    String group = sportGroup(typeKey);
    // movingDuration is seconds of moving time. Fall back to the
    // timer duration if an activity has no movingDuration.
    long moving = a["movingDuration"].as<long>();
    if (moving == 0 && !a["duration"].isNull()) moving = a["duration"].as<long>();
    double dist = a["distance"].as<double>();
    double elev = a["elevationGain"].as<double>();

    stats.totalMovingSec += moving;
    stats.totalDistanceM += dist;
    stats.totalElevationM += elev;

    if (group == "Ride") {
      stats.rideSec += moving; stats.rideDistM += dist; stats.rideCount++;
      if (dist > stats.longestRideM) stats.longestRideM = dist;
      if (!a["maxPower"].isNull()) {
        long mw = a["maxPower"].as<long>();
        if (mw > stats.maxWatts) stats.maxWatts = mw;
      }
      if (!a["avgPower"].isNull()) {
        double aw = a["avgPower"].as<double>();
        stats.rideAvgWattsSum += aw * moving;
        stats.rideAvgWattsSec += moving;
        stats.hasPower = true;
      }
      // Zone 2 time comes straight from the summary:
      // powerTimeInZone_2 is seconds in power zone 2 (Garmin's power
      // zones). No extra per-ride call, no FIT parsing. If there is
      // no power meter the field is null and the display shows "--".
      if (!a["powerTimeInZone_2"].isNull()) {
        long z2 = a["powerTimeInZone_2"].as<long>();
        if (z2 > 0) { stats.z2Sec += z2; stats.hasPower = true; }
      }
    } else if (group == "Run") {
      stats.runSec += moving; stats.runDistM += dist;
    } else if (group == "Swim") {
      stats.swimSec += moving; stats.swimDistM += dist;
    } else {
      stats.otherSec += moving;
    }
  }
  return true;
}

// YTD total from the Worker (GET /ytd, year defaults to this year).
// The Worker pages through Jan 1 to today and sums the distance
// server-side; the ESP32 only parses one small number. Non-fatal:
// if it fails (e.g. the Worker has not been redeployed with /ytd
// yet), the row shows "--" and the week data still stands.
static void fetchYtd() {
  String base = g_workerUrl;
  base.trim();
  if (base.endsWith("/activities")) base.remove(base.length() - 11);
  if (base.endsWith("/")) base.remove(base.length() - 1);
  String url = base + "/ytd";
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(HTTP_TIMEOUT_MS / 1000);
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.begin(client, url);
  http.addHeader("X-Relay-Token", g_relayToken);
  http.addHeader("Accept", "application/json");
  unsigned long t0 = millis();
  int code = http.GET();
  Serial.printf("Worker YTD: HTTP %d in %lu ms, error: %s\n",
                code, millis() - t0, http.errorToString(code).c_str());
  if (code != 200) { http.end(); return; }
  String payload = http.getString();
  http.end();
  JsonDocument filter;
  filter["ytdDistanceM"] = true;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload, DeserializationOption::Filter(filter));
  if (err) { Serial.printf("YTD parse failed: %s\n", err.c_str()); return; }
  if (!doc["ytdDistanceM"].isNull()) {
    g_ytdDistanceM = doc["ytdDistanceM"].as<double>();
    Serial.printf("YTD distance: %.1f m\n", g_ytdDistanceM);
  }
}

// One full data update: Wi-Fi + NTP + Worker relay. Stats are reset
// first so a /refresh does not double-count the week.
static bool updateData() {
  stats = WeekStats();
  lastError = "";
  bool ok = connectWiFi() && syncTime();
  if (ok) ok = fetchWeek();
  if (ok) fetchYtd();  // non-fatal: week data stands without it
  return ok;
}

// ---------------------------------------------------------------- drawing
// Every draw function takes an Adafruit_GFX & so the same code draws to
// the e-paper (GxEPD2_BW, a GFX subclass) and to the web-preview canvas
// (GFXcanvas1). No drawing code is duplicated, so the two images match.
static const char* MONTH_NAMES[] = {"January","February","March","April","May","June",
  "July","August","September","October","November","December"};
static const char* DAY_NAMES[] = {"Sunday","Monday","Tuesday","Wednesday",
  "Thursday","Friday","Saturday"};

static int daysInMonth(int y, int m) {  // m: 0-11
  static const int dm[] = {31,28,31,30,31,30,31,31,30,31,30,31};
  if (m == 1) {
    bool leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
    return leap ? 29 : 28;
  }
  return dm[m];
}

static void drawHeader(Adafruit_GFX &gfx) {
  gfx.drawRect(16, 12, 768, 72, GxEPD_BLACK);
  // Date at 18pt on the left. The week range used to live on the
  // right here and overlapped the date on long days ("Saturday,
  // December 5, 2026"); it now heads the stats panel instead.
  gfx.setFont(&FreeSansBold18pt7b);
  gfx.setTextColor(GxEPD_BLACK);
  // Baseline 56: the 18pt text then sits centred in the 12-84 box
  // (top ~38, bottom ~61, centre ~49 vs box centre 48).
  gfx.setCursor(32, 56);
  gfx.printf("%s, %s %d, %d", DAY_NAMES[nowLocal.tm_wday],
                  MONTH_NAMES[nowLocal.tm_mon], nowLocal.tm_mday,
                  nowLocal.tm_year + 1900);
  // "Updated" stacked above the time, both right-aligned to x=768
  // (box right edge 784 minus 16 margin), in 9pt, in the lower
  // right corner of the header box.
  int h12 = nowLocal.tm_hour % 12;
  if (h12 == 0) h12 = 12;
  char timeBuf[16];
  snprintf(timeBuf, sizeof(timeBuf), "%d:%02d %s",
           h12, nowLocal.tm_min, nowLocal.tm_hour < 12 ? "AM" : "PM");
  int16_t bx, by; uint16_t bw, bh;
  gfx.setFont(&FreeSans9pt7b);
  gfx.getTextBounds("Updated", 0, 0, &bx, &by, &bw, &bh);
  gfx.setCursor(768 - bw, 48);
  gfx.print("Updated");
  gfx.getTextBounds(timeBuf, 0, 0, &bx, &by, &bw, &bh);
  gfx.setCursor(768 - bw, 68);
  gfx.print(timeBuf);
}

static void drawCalendar(Adafruit_GFX &gfx, int x, int y, int w, int h) {
  gfx.drawRect(x, y, w, h, GxEPD_BLACK);
  int year = nowLocal.tm_year + 1900;
  int mon = nowLocal.tm_mon;  // 0-11
  int today = nowLocal.tm_mday;

  gfx.setFont(&FreeSansBold18pt7b);
  gfx.setTextColor(GxEPD_BLACK);
  gfx.setCursor(x + 28, y + 44);
  gfx.printf("%s %d", MONTH_NAMES[mon], year);

  // Weekday header, Sunday first.
  const char* wd[] = {"Su","Mo","Tu","We","Th","Fr","Sa"};
  int gridX = x + 16, gridY = y + 66;
  int cellW = (w - 32) / 7;
  // Cell height was a fixed 52, so a 5- or 6-row month ran past the
  // panel and the "Today highlighted" note at y+h-12 overlapped the
  // last row. Size the cells to the rows this month actually needs.
  int dim0 = daysInMonth(year, mon);
  struct tm first0 = nowLocal;
  first0.tm_mday = 1; first0.tm_hour = 0; first0.tm_min = 0; first0.tm_sec = 0;
  first0.tm_isdst = -1;
  mktime(&first0);
  int rows0 = (first0.tm_wday + dim0 + 6) / 7;
  int cellH = (h - 92 - 20) / rows0;
  if (cellH > 52) cellH = 52;
  if (cellH < 34) cellH = 34;
  gfx.setFont(&FreeSansBold12pt7b);
  for (int i = 0; i < 7; i++) {
    gfx.setCursor(gridX + i * cellW + 14, gridY + 18);
    gfx.print(wd[i]);
  }
  gridY += 26;

  // First weekday of the month: use mktime on the 1st.
  struct tm first = nowLocal;
  first.tm_mday = 1; first.tm_hour = 0; first.tm_min = 0; first.tm_sec = 0;
  first.tm_isdst = -1;
  mktime(&first);
  int startWd = first.tm_wday;  // 0 = Sunday
  int dim = daysInMonth(year, mon);

  gfx.setFont(&FreeSans12pt7b);
  for (int d = 1; d <= dim; d++) {
    int idx = startWd + d - 1;
    int col = idx % 7, row = idx / 7;
    int cx = gridX + col * cellW, cy = gridY + row * cellH;
    if (d == today) {
      gfx.fillRect(cx, cy, cellW, cellH, GxEPD_BLACK);
      gfx.setTextColor(GxEPD_WHITE);
    } else {
      gfx.setTextColor(GxEPD_BLACK);
    }
    // Centre the number in its cell, measured rather than fixed
    // at +14: two-digit dates were sitting left of centre while
    // single digits looked centred.
    char numBuf[4];
    snprintf(numBuf, sizeof(numBuf), "%d", d);
    int16_t nbx, nby; uint16_t nbw, nbh;
    gfx.getTextBounds(numBuf, 0, 0, &nbx, &nby, &nbw, &nbh);
    gfx.setCursor(cx + (cellW - nbw) / 2, cy + cellH / 2 + 5);
    gfx.print(numBuf);
    gfx.setTextColor(GxEPD_BLACK);
    // Dot in the lower right corner of any day with an activity.
    // The day number is top-left, so the dot cannot run into it.
    // Today's cell is black, so a black dot would vanish — use
    // a white dot on the current day instead.
    if (d >= 1 && d <= 31 && activityDays[d]) {
      uint16_t dotCol = (d == nowLocal.tm_mday) ? GxEPD_WHITE : GxEPD_BLACK;
      gfx.fillCircle(cx + cellW - 9, cy + cellH - 9, 3, dotCol);
    }
  }
  // Grid, drawn once as shared lines: one vertical line per column
  // boundary (8 lines) and one horizontal line per row boundary.
  // The old code drew a rect per day, so every interior divider
  // was two 1px lines 1px apart (2px thick) while the outside
  // edges were a single 1px line — exactly the thin-outside /
  // thick-inside pattern on the 1st and every exterior box. Now
  // every line is drawn once, so all of them are 1px. The full
  // grid is drawn, including the empty cells before the 1st and
  // after the last day, so the calendar reads as one grid.
  // Lines go down after the numbers: they sit on cell boundaries,
  // and the centred numbers and dots do not reach them.
  for (int c = 0; c <= 7; c++) {
    gfx.drawLine(gridX + c * cellW, gridY,
                 gridX + c * cellW, gridY + rows0 * cellH, GxEPD_BLACK);
  }
  for (int r = 0; r <= rows0; r++) {
    gfx.drawLine(gridX, gridY + r * cellH,
                 gridX + 7 * cellW, gridY + r * cellH, GxEPD_BLACK);
  }
  // No footer note: the highlighted day is self-evident, and the
  // note used to overlap the last calendar row.
}

// Donut slice, from angle a0 to a1 (radians), between rIn and rOut.
// 1-bit e-paper has no colour, so slices are told apart by pattern:
// 0 = solid black, 1 = diagonal hatch, 2 = dotted, 3 = white w/ outline.
// The old filled pie failed at this: hatch was a single line and
// dots were a single dot per slice, so a 3-sport week read as a
// black blob with white cutouts. A donut fixes two things at once:
// the patterns are real (sampled per pixel across the whole slice)
// and the ring uses far less black ink, so the chart stops
// dominating the panel. The centre stays empty white.
static void fillDonutSlice(Adafruit_GFX &gfx, int cx, int cy, int rOut, int rIn,
                           double a0, double a1, int pattern) {
  for (int y = cy - rOut; y <= cy + rOut; y++) {
    for (int x = cx - rOut; x <= cx + rOut; x++) {
      int dx = x - cx, dy = y - cy;
      int r2 = dx * dx + dy * dy;
      if (r2 > rOut * rOut || r2 < rIn * rIn) continue;
      double a = atan2((double)dy, (double)dx);
      while (a < a0) a += 2 * M_PI;
      if (a >= a1) continue;
      bool on = false;
      if (pattern == 0) on = true;
      else if (pattern == 1) on = ((x + y) % 6 == 0);
      else if (pattern == 2) on = ((x % 6 == 0) && (y % 6 == 0));
      else on = false;  // pattern 3: white, outline only
      if (on) gfx.drawPixel(x, y, GxEPD_BLACK);
    }
  }
  // Radial divider lines, inner and outer arcs.
  int x0o = cx + (int)(rOut * cos(a0)), y0o = cy + (int)(rOut * sin(a0));
  int x0i = cx + (int)(rIn * cos(a0)), y0i = cy + (int)(rIn * sin(a0));
  int x1o = cx + (int)(rOut * cos(a1)), y1o = cy + (int)(rOut * sin(a1));
  int x1i = cx + (int)(rIn * cos(a1)), y1i = cy + (int)(rIn * sin(a1));
  gfx.drawLine(x0i, y0i, x0o, y0o, GxEPD_BLACK);
  gfx.drawLine(x1i, y1i, x1o, y1o, GxEPD_BLACK);
}

static void drawStatsAndPie(Adafruit_GFX &gfx, int x, int y, int w, int h) {
  // Budget for the 364px-tall panel: THIS WEEK ~110, CYCLING ~86
  // (12pt header), TIME BY SPORT the rest, pie radius sized to
  // the space left. No footer notes — they crowded the panel.
  gfx.drawRect(x, y, w, h, GxEPD_BLACK);
  int cx = x + 18;
  int cy = y + 14;

  // The week range heads this panel now, in place of "THIS WEEK":
  // "Sun Nov 29 - Sat Dec 5, 2026", 12pt bold, fits the panel
  // width where 18pt would not.
  struct tm sat; time_t s = saturdayEpoch(); localtime_r(&s, &sat);
  struct tm sun; time_t su = sundayEpoch(); localtime_r(&su, &sun);
  char weekBuf[64];
  snprintf(weekBuf, sizeof(weekBuf), "Sun %s %d - Sat %s %d, %d",
           (sun.tm_mon == 0 ? "Jan" : sun.tm_mon == 1 ? "Feb" : sun.tm_mon == 2 ? "Mar" :
            sun.tm_mon == 3 ? "Apr" : sun.tm_mon == 4 ? "May" : sun.tm_mon == 5 ? "Jun" :
            sun.tm_mon == 6 ? "Jul" : sun.tm_mon == 7 ? "Aug" : sun.tm_mon == 8 ? "Sep" :
            sun.tm_mon == 9 ? "Oct" : sun.tm_mon == 10 ? "Nov" : "Dec"),
           sun.tm_mday,
           (sat.tm_mon == 0 ? "Jan" : sat.tm_mon == 1 ? "Feb" : sat.tm_mon == 2 ? "Mar" :
            sat.tm_mon == 3 ? "Apr" : sat.tm_mon == 4 ? "May" : sat.tm_mon == 5 ? "Jun" :
            sat.tm_mon == 6 ? "Jul" : sat.tm_mon == 7 ? "Aug" : sat.tm_mon == 8 ? "Sep" :
            sat.tm_mon == 9 ? "Oct" : sat.tm_mon == 10 ? "Nov" : "Dec"),
           sat.tm_mday, sat.tm_year + 1900);
  gfx.setFont(&FreeSansBold12pt7b);
  gfx.setCursor(cx, cy + 16); gfx.print(weekBuf);
  gfx.drawLine(cx, cy + 22, x + w - 18, cy + 22, GxEPD_BLACK);
  cy += 28;

  gfx.setFont(&FreeSansBold12pt7b);
  auto row2 = [&](const char* label, const String &value) {
    gfx.setCursor(cx, cy + 16);
    gfx.print(label);
    int16_t bx, by; uint16_t bw, bh;
    gfx.getTextBounds(value, 0, 0, &bx, &by, &bw, &bh);
    gfx.setCursor(x + w - 18 - bw, cy + 16);
    gfx.print(value);
    cy += 24;
  };
  row2("Total Distance", fmtMiles(stats.totalDistanceM));
  row2("Total Time", fmtHours(stats.totalMovingSec));
  char elevBuf[24]; snprintf(elevBuf, sizeof(elevBuf), "%d ft", (int)toFeet(stats.totalElevationM));
  row2("Elevation", String(elevBuf));
  row2("YTD Distance", g_ytdDistanceM >= 0 ? fmtMiles(g_ytdDistanceM) : "--");

  // Upper line 2px higher, so the space above the letters matches
  // the space below them.
  gfx.drawLine(cx, cy - 2, x + w - 18, cy - 2, GxEPD_BLACK);
  cy += 6;
  gfx.setFont(&FreeSansBold12pt7b);
  // Baseline +14 (was +16) and the upper line 2px higher: the
  // descenders of "y" and "g" now stop ~4px above the lower line
  // instead of touching it.
  gfx.setCursor(cx, cy + 14); gfx.print("Cycling");
  gfx.drawLine(cx, cy + 22, x + w - 18, cy + 22, GxEPD_BLACK);
  cy += 26;

  // 2x2 grid, label stacked above value in each half-width cell:
  // label in 9pt, value in 12pt bold below it, both left-aligned.
  // The old same-line label + right-aligned value still overlapped
  // ("Max Powe500 W") because the label itself was wider than the
  // gap to the value. Stacked, a value has the full cell width.
  int halfW = (w - 36) / 2;
  // Rows are 46px now (was 52): the extra stats row is paid for
  // here and in the 24px stats rows above, so the donut and legend
  // below still fit. Label at +16, value at +40, so the pair
  // still sits centred in the row.
  auto cycleCell = [&](int cellX, const char* label, const String &value) {
    gfx.setFont(&FreeSans9pt7b);
    gfx.setCursor(cellX, cy + 16);
    gfx.print(label);
    gfx.setFont(&FreeSansBold12pt7b);
    gfx.setCursor(cellX, cy + 40);
    gfx.print(value);
  };
  cycleCell(cx, "Max Power",
            stats.hasPower || stats.maxWatts > 0 ? String(stats.maxWatts) + " W" : "--");
  cycleCell(cx + halfW, "Zone 2 Time",
            stats.z2Sec > 0 ? fmtHours1dp(stats.z2Sec) : "--");
  cy += 46;
  cycleCell(cx, "Avg Power",
            stats.rideAvgWattsSec > 0
              ? String((int)(stats.rideAvgWattsSum / stats.rideAvgWattsSec)) + " W" : "--");
  cycleCell(cx + halfW, "Longest Ride",
            stats.longestRideM > 0 ? fmtMiles(stats.longestRideM) : "--");
  cy += 46;

  // Upper line 2px higher, same as Cycling.
  gfx.drawLine(cx, cy - 2, x + w - 18, cy - 2, GxEPD_BLACK);
  cy += 6;
  gfx.setFont(&FreeSansBold12pt7b);
  // Same as Cycling: word up so the "y" in "by" clears the line.
  gfx.setCursor(cx, cy + 14); gfx.print("Time by sport");
  gfx.drawLine(cx, cy + 22, x + w - 18, cy + 22, GxEPD_BLACK);
  cy += 26;

  // Donut chart, by moving time. Slices with 0 are skipped, so a
  // ride-only week shows a single solid ring. Radius is sized to
  // the space left, not a fixed 58; inner radius is 55% of outer,
  // so the ring is thick enough for the hatch/dot patterns to read.
  long total = stats.rideSec + stats.runSec + stats.swimSec + stats.otherSec;
  int pieTop = cy;
  int pieAvail = (y + h - 20) - pieTop;
  int pr = pieAvail / 2 - 4;
  if (pr > 48) pr = 48;
  if (pr < 28) pr = 28;
  int prIn = pr * 55 / 100;
  int px = cx + pr + 6, py = pieTop + pr + 4;
  if (total > 0) {
    double a = -M_PI / 2;  // start at top
    struct Slice { long sec; int pattern; };
    // Triathlon order around the ring, starting at the top: Swim,
    // Ride, Run, then Other. Patterns stay with the sport (Ride
    // solid, Run hatch, Swim dots, Other white), so the legend
    // swatches still match their slices.
    Slice slices[4] = {{stats.swimSec, 2}, {stats.rideSec, 0}, {stats.runSec, 1}, {stats.otherSec, 3}};
    for (auto &s : slices) {
      if (s.sec <= 0) continue;
      double span = 2 * M_PI * (double)s.sec / (double)total;
      fillDonutSlice(gfx, px, py, pr, prIn, a, a + span, s.pattern);
      a += span;
    }
    gfx.drawCircle(px, py, pr, GxEPD_BLACK);
    gfx.drawCircle(px, py, prIn, GxEPD_BLACK);
  } else {
    gfx.drawCircle(px, py, pr, GxEPD_BLACK);
    gfx.drawCircle(px, py, prIn, GxEPD_BLACK);
    gfx.setFont(&FreeSans9pt7b);
    gfx.setCursor(px - 28, py + 4); gfx.print("No rides");
  }

  // Legend, right of the pie: one compact 9pt line per sport, so
  // even four sports fit in the pie's height. The old two-line
  // rows (42px each) ran past the panel.
  int lx = px + pr + 14, ly = pieTop + 6;
  gfx.setFont(&FreeSans9pt7b);
  // Column edges for the legend numbers, measured from the widest
  // plausible field in each column. Every row's time is right-
  // aligned to timeEdge, distance to distEdge, percent to the
  // panel's right edge, so the two commas in each line sit at the
  // same x as the commas in the lines above and below.
  auto textW = [&](const char* t) {
    int16_t bx, by; uint16_t bw, bh;
    gfx.getTextBounds(t, 0, 0, &bx, &by, &bw, &bh);
    return (int)bw;
  };
  int pctEdge = x + w - 18;
  int distEdge = pctEdge - textW("100%") - 8;
  int timeEdge = distEdge - textW("100.0 mi,") - 8;
  auto legendRow = [&](int pattern, const char* name, long sec, double distM) {
    // Swatch matches the donut slice pattern: solid, hatch, dots,
    // or white outline.
    if (pattern == 0) gfx.fillRect(lx, ly, 14, 10, GxEPD_BLACK);
    else gfx.drawRect(lx, ly, 14, 10, GxEPD_BLACK);
    if (pattern == 1) {
      gfx.drawLine(lx + 2, ly + 10, lx + 12, ly, GxEPD_BLACK);
      gfx.drawLine(lx + 7, ly + 10, lx + 14, ly + 3, GxEPD_BLACK);
    }
    if (pattern == 2) {
      gfx.fillCircle(lx + 4, ly + 5, 1, GxEPD_BLACK);
      gfx.fillCircle(lx + 10, ly + 5, 1, GxEPD_BLACK);
    }
    // Sport name stays left-justified; each number field is right-
    // aligned to its own column edge, so the commas line up.
    gfx.setCursor(lx + 20, ly + 9);
    gfx.print(name);
    int pct = total > 0 ? (int)(100.0 * sec / total + 0.5) : 0;
    int16_t bx, by; uint16_t bw, bh;
    char fieldBuf[24];
    snprintf(fieldBuf, sizeof(fieldBuf), "%s,", fmtHours(sec).c_str());
    gfx.getTextBounds(fieldBuf, 0, 0, &bx, &by, &bw, &bh);
    gfx.setCursor(timeEdge - bw, ly + 9);
    gfx.print(fieldBuf);
    snprintf(fieldBuf, sizeof(fieldBuf), "%s,", fmtMiles(distM).c_str());
    gfx.getTextBounds(fieldBuf, 0, 0, &bx, &by, &bw, &bh);
    gfx.setCursor(distEdge - bw, ly + 9);
    gfx.print(fieldBuf);
    snprintf(fieldBuf, sizeof(fieldBuf), "%d%%", pct);
    gfx.getTextBounds(fieldBuf, 0, 0, &bx, &by, &bw, &bh);
    gfx.setCursor(pctEdge - bw, ly + 9);
    gfx.print(fieldBuf);
    ly += 20;
  };
  if (stats.swimSec > 0) legendRow(2, "Swim", stats.swimSec, stats.swimDistM);
  if (stats.rideSec > 0) legendRow(0, "Ride", stats.rideSec, stats.rideDistM);
  if (stats.runSec > 0) legendRow(1, "Run", stats.runSec, stats.runDistM);
  if (stats.otherSec > 0) legendRow(3, "Other", stats.otherSec, 0);
  if (total == 0) {
    gfx.setFont(&FreeSans9pt7b);
    gfx.setCursor(lx, ly + 9);
    gfx.print("No activities yet this week.");
  }
  // No footer note here either — the pie is by moving time and
  // the values are all for this week; the note just crowded the
  // bottom of the panel.
}

static void drawError(Adafruit_GFX &gfx, const String &msg) {
  // In the right-hand panel, not over the calendar: the old
  // position (x=32, y=220-320) sat inside the calendar box.
  gfx.setFont(&FreeSansBold18pt7b);
  gfx.setCursor(408, 180);
  gfx.print("Update failed");
  gfx.setFont(&FreeSans12pt7b);
  gfx.setCursor(408, 214);
  gfx.print(msg);
  gfx.setCursor(408, 244);
  gfx.print("Will retry in 1 hour. Last image kept");
  gfx.setCursor(408, 274);
  gfx.print("until the next successful refresh.");
}

// Draw one full 800x480 frame to any GFX target.
static void drawFrame(Adafruit_GFX &gfx, bool ok) {
  gfx.fillScreen(GxEPD_WHITE);
  if (ok) {
    drawHeader(gfx);
    drawCalendar(gfx, 16, 100, 360, 364);
    drawStatsAndPie(gfx, 392, 100, 392, 364);
  } else {
    // Keep the header/calendar if we have time, otherwise show error.
    if (nowLocal.tm_year > 120) {
      drawHeader(gfx);
      drawCalendar(gfx, 16, 100, 360, 364);
    }
    drawError(gfx, lastError.length() ? lastError : "Update failed");
  }
}

static void renderAll(bool ok) {
  if (previewEnabled) drawFrame(previewCanvas, ok);
  if (epaperEnabled) {
    display.firstPage();
    do {
      drawFrame(display, ok);
    } while (display.nextPage());
  }
}

// ---------------------------------------------------------------- web preview
static void handleRoot() {
  // In setup mode the preview page is the setup page.
  if (setupMode) {
    webServer.sendHeader("Location", "/setup");
    webServer.send(303, "text/plain", "");
    return;
  }
  String html =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
    "<title>Garmin EPD — 800x480 preview</title>"
    "<style>body{margin:0;background:#555;font-family:sans-serif;color:#eee}"
    "main{width:800px;margin:24px auto}"
    "img{display:block;width:800px;height:480px;background:#fff;"
    "image-rendering:pixelated;border:1px solid #000}"
    "p{margin:12px 0;font-size:14px}"
    "a{color:#fff}</style></head><body><main>"
    "<img src=\"/display.bmp?t=" + String(millis()) + "\" "
    "width=\"800\" height=\"480\" "
    "alt=\"Garmin e-paper display, 800 by 480\">"
    "<p>This is the exact 800x480 image the e-paper panel would show, "
    "at native size — no scaling. "
    "<a href=\"/refresh\">Refresh from Garmin</a> &nbsp;|&nbsp; "
    "<a href=\"/display.bmp\">Direct BMP</a> &nbsp;|&nbsp; "
    "<a href=\"/setup\">Setup</a></p>"
    "<p>Preview mode: the ESP32 stays awake to serve this page. "
    "Use USB power, not the 3x AA pack. "
    "Set WEB_PREVIEW_ENABLED to 0 in include/config.h for normal "
    "battery-powered daily operation. "
    "Station mode only (no access point after setup) — this page is at " +
    previewBaseUrl() + "/ and at http://" +
    WiFi.localIP().toString() + "/</p>";
  if (lastError.length() > 0) {
    html += "<p>Last update failed: " + htmlEscape(lastError) + ".";
    if (lastError == KEY_EXPIRED_MSG) {
      html += " The Garmin key has expired (keys last at most 1 year) "
              "or is invalid — rotate it on the Worker with "
              "`wrangler secret put GARMIN_API_KEY`, then deploy. "
              "No ESP32 change needed.";
    }
    if (lastError == RELAY_TOKEN_MSG) {
      html += " The relay token does not match the Worker's "
              "RELAY_TOKEN secret — <a href=\"/setup\">check it in "
              "Setup</a>.";
    }
    html += "</p>";
  }
  html += "</main></body></html>";
  webServer.send(200, "text/html", html);
}

static void putLe32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xff);
  p[1] = (uint8_t)((v >> 8) & 0xff);
  p[2] = (uint8_t)((v >> 16) & 0xff);
  p[3] = (uint8_t)((v >> 24) & 0xff);
}
static void putLe16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xff);
  p[1] = (uint8_t)((v >> 8) & 0xff);
}

// Serve the preview canvas as a 1-bit BMP, 800x480.
// BMP rows are bottom-up, MSB first, 100 bytes per row (no padding
// needed at this width). Palette index 0 is black, 1 is white, matching
// the canvas bit polarity (1 = white).
static void handleBmp() {
  const uint32_t rowBytes = DISPLAY_WIDTH / 8;  // 100
  const uint32_t imageBytes = rowBytes * DISPLAY_HEIGHT;  // 48000
  const uint32_t fileBytes = 62 + imageBytes;  // 48062
  uint8_t header[62];
  memset(header, 0, sizeof(header));
  header[0] = 'B'; header[1] = 'M';
  putLe32(header + 2, fileBytes);
  putLe32(header + 10, 62);
  putLe32(header + 14, 40);
  putLe32(header + 18, DISPLAY_WIDTH);
  putLe32(header + 22, DISPLAY_HEIGHT);
  putLe16(header + 26, 1);
  putLe16(header + 28, 1);
  putLe32(header + 34, imageBytes);
  putLe32(header + 38, 2835);  // 72 dpi
  putLe32(header + 42, 2835);
  putLe32(header + 46, 2);
  // Palette: index 0 black, index 1 white (B, G, R, reserved).
  header[54] = 0; header[55] = 0; header[56] = 0; header[57] = 0;
  header[58] = 255; header[59] = 255; header[60] = 255; header[61] = 0;

  webServer.setContentLength(fileBytes);
  webServer.send(200, "image/bmp", "");
  webServer.sendContent((const char *)header, sizeof(header));
  uint8_t *buf = previewCanvas.getBuffer();
  // Send 8 rows at a time, bottom row first.
  const int rowsPerChunk = 8;
  uint8_t chunk[rowsPerChunk * rowBytes];
  for (int y = DISPLAY_HEIGHT - 1; y >= 0; y -= rowsPerChunk) {
    int rows = rowsPerChunk;
    if (rows > y + 1) rows = y + 1;
    for (int i = 0; i < rows; i++) {
      int srcY = y - i;
      memcpy(chunk + (size_t)i * rowBytes, buf + (size_t)srcY * rowBytes, rowBytes);
    }
    webServer.sendContent((const char *)chunk, (size_t)rows * rowBytes);
  }
}

static void handleRefresh() {
  refreshRequested = true;
  webServer.sendHeader("Location", "/");
  webServer.send(303, "text/plain", "");
}

// ---------------------------------------------------------------- setup page
// GET /setup — the settings form. The Wi-Fi password and relay
// token are never echoed back: those fields are left blank, and
// blank means "keep the saved value". Only the SSID, Worker URL,
// timezone and refresh hour are prefilled. Nothing secret is
// printed to Serial, ever. The Garmin key is not a field here at
// all — it lives only as a Worker secret (see worker/README.md).
static void handleSetup() {
  String html =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
    "<title>Garmin EPD — setup</title>"
    "<style>body{margin:0;background:#555;font-family:sans-serif;color:#eee}"
    "main{width:480px;margin:24px auto;background:#444;padding:20px}"
    "h1{font-size:20px;margin:0 0 4px} p{font-size:14px;line-height:1.4}"
    "label{display:block;font-size:14px;margin:14px 0 4px}"
    "input{width:100%;box-sizing:border-box;padding:8px;font-size:15px}"
    "input[type=submit]{margin-top:18px;background:#222;color:#fff;"
    "border:1px solid #888;cursor:pointer}"
    "a{color:#fff}</style></head><body><main>"
    "<h1>Garmin EPD — setup</h1>"
    "<p>Settings are stored on the device (Preferences) — nothing is "
    "hard-coded in the firmware. Wi-Fi SSID saved: " +
    String(g_wifiSsid.length() > 0 ? "yes" : "no") +
    ". Worker URL saved: " +
    String(g_workerUrl.length() > 0 ? "yes" : "no") +
    ". Relay token saved: " +
    String(g_relayToken.length() > 0 ? "yes" : "no") + ".</p>"
    "<form method=\"POST\" action=\"/save\">"
    "<label>Wi-Fi SSID</label>"
    "<input type=\"text\" name=\"ssid\" value=\"" + htmlEscape(g_wifiSsid) + "\" required>"
    "<label>Wi-Fi password</label>"
    "<input type=\"password\" name=\"pass\" placeholder=\"Leave blank to keep the saved password\">"
    "<label>Cloudflare Worker URL</label>"
    "<input type=\"text\" name=\"worker_url\" value=\"" + htmlEscape(g_workerUrl) + "\" required>"
    "<p>Full /activities URL from the deployed Worker, e.g. "
    "https://garmin-epd-relay.&lt;your-subdomain&gt;.workers.dev/activities "
    "— see worker/README.md. The ESP32 cannot call Garmin directly: "
    "Garmin requires TLS 1.3 and this device only speaks TLS 1.2, so "
    "the Worker does the Garmin call and hands the device the data.</p>"
    "<label>Relay token</label>"
    "<input type=\"password\" name=\"relay_token\" placeholder=\"Leave blank to keep the saved token\">"
    "<p>The same RELAY_TOKEN secret set on the Worker with "
    "`wrangler secret put RELAY_TOKEN`. The Garmin key itself is "
    "not entered here — it lives only as the Worker's GARMIN_API_KEY "
    "secret, and is rotated there (see worker/README.md), not on "
    "this page.</p>"
    "<label>Timezone (POSIX TZ string)</label>"
    "<input type=\"text\" name=\"tz\" value=\"" + htmlEscape(g_tzStr) + "\">"
    "<p>Default is America/Chicago. Only change this if you move timezones.</p>"
    "<label>Second refresh hour (0-23)</label>"
    "<input type=\"number\" name=\"refresh2_hour\" min=\"0\" max=\"23\" value=\"" +
    String(g_secondRefreshHour) + "\">"
    "<p>The display also refreshes at midnight, every day — that time "
    "is fixed. The second refresh is in the evening so the display "
    "already shows that day's ride: default 16 (4 PM), since most "
    "rides finish by about 3 PM. Set it to 0 for midnight only.</p>"
    "<input type=\"submit\" value=\"Save settings\">"
    "</form>"
    "<p><a href=\"/\">Back to the display</a></p>"
    "<form method=\"POST\" action=\"/clear\" "
    "onsubmit=\"return confirm('Forget the saved Wi-Fi, Worker URL, relay token and settings, and reboot into setup?');\">"
    "<input type=\"submit\" value=\"Forget saved settings\">"
    "</form>"
    "</main></body></html>";
  webServer.send(200, "text/html", html);
}

// POST /save — store the form values in Preferences, then reboot so
// the device comes back up with the new settings and fetches via
// the Worker relay.
static void handleSave() {
  String ssid = webServer.arg("ssid"); ssid.trim();
  String pass = webServer.arg("pass");  // blank = keep saved password
  String workerUrl = webServer.arg("worker_url"); workerUrl.trim();
  String relayToken = webServer.arg("relay_token"); relayToken.trim();  // blank = keep saved token
  String tz = webServer.arg("tz"); tz.trim();
  String hrArg = webServer.arg("refresh2_hour");
  int hour = hrArg.length() > 0 ? hrArg.toInt() : g_secondRefreshHour;

  String newSsid = ssid.length() > 0 ? ssid : g_wifiSsid;
  String newPass = pass.length() > 0 ? pass : g_wifiPass;
  String newWorkerUrl = workerUrl.length() > 0 ? workerUrl : g_workerUrl;
  String newRelayToken = relayToken.length() > 0 ? relayToken : g_relayToken;
  String newTz = tz.length() > 0 ? tz : g_tzStr;
  if (hour < 0 || hour > 23) hour = g_secondRefreshHour;

  if (newSsid.length() == 0 || newWorkerUrl.length() == 0 || newRelayToken.length() == 0) {
    webServer.send(400, "text/html",
      "<!DOCTYPE html><html><body><p>Wi-Fi SSID, Worker URL and relay "
      "token are all required. <a href=\"/setup\">Back to setup</a></p></body></html>");
    return;
  }

  Preferences prefs;
  prefs.begin("garmin-epd", false);
  prefs.putString("wifi_ssid", newSsid);
  prefs.putString("wifi_pass", newPass);
  prefs.putString("worker_url", newWorkerUrl);
  prefs.putString("relay_token", newRelayToken);
  prefs.remove("garmin_key");  // old firmware stored the key here; it is no longer used
  prefs.putString("tz", newTz);
  prefs.putUChar("refresh2_hr", (uint8_t)hour);
  prefs.end();
  g_wifiSsid = newSsid; g_wifiPass = newPass;
  g_workerUrl = newWorkerUrl; g_relayToken = newRelayToken;
  g_tzStr = newTz; g_secondRefreshHour = hour;
  Serial.println("Setup: settings saved.");
  // After reboot the device is in station mode only, so the
  // preview is at http://<mdns-name>.local/ (or the DHCP IP
  // printed on Serial), not at 192.168.4.1 — that address is
  // only the setup-mode access point. The mDNS name is fixed
  // per device from its chip ID, so it can be computed here
  // even before the first station connection.
  char mdnsBuf[24];
  snprintf(mdnsBuf, sizeof(mdnsBuf), "garmin-epd-%04x",
           (unsigned)(ESP.getEfuseMac() & 0xffff));
  String afterUrl = String("http://") + mdnsBuf + ".local";
  webServer.send(200, "text/html",
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta http-equiv=\"refresh\" content=\"4; url=/\">"
    "<title>Saved</title></head><body>"
    "<p>Settings saved. Rebooting — the display will fetch Garmin. "
    "After setup the preview is on your home Wi-Fi only: open "
    "<a href=\"/\">" + afterUrl + "/</a> "
    "(or the DHCP IP printed on Serial) in a few seconds. "
    "192.168.4.1 is only the setup-mode access point.</p>"
    "</body></html>");
  rebootPending = true;
  rebootAt = millis() + 2500;
}

// POST /clear — forget all saved settings and reboot into setup mode.
static void handleClear() {
  Preferences prefs;
  prefs.begin("garmin-epd", false);
  prefs.clear();
  prefs.end();
  Serial.println("Setup: saved settings cleared.");
  webServer.send(200, "text/html",
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta http-equiv=\"refresh\" content=\"4; url=/setup\">"
    "<title>Cleared</title></head><body>"
    "<p>Saved settings forgotten. Rebooting into setup — join the "
    "garmin-epd network and open "
    "<a href=\"/setup\">http://192.168.4.1/setup</a>.</p>"
    "</body></html>");
  rebootPending = true;
  rebootAt = millis() + 2500;
}

static void startWebPreview() {
  // Setup mode only: start the open access point, because the
  // device has no credentials to join the home Wi-Fi yet.
  // ESP32 SoftAP default address is 192.168.4.1; set it explicitly.
  if (setupMode) {
    IPAddress apIP(192, 168, 4, 1);
    WiFi.mode(WIFI_AP);
    WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
    WiFi.softAP(WEB_PREVIEW_AP_SSID);
    Serial.print("Web setup AP: ");
    Serial.print(WEB_PREVIEW_AP_SSID);
    Serial.print(" at http://192.168.4.1/ (AP IP ");
    Serial.print(WiFi.softAPIP());
    Serial.println(")");
  } else {
    // Normal preview: station mode only, no access point.
    // Must be called AFTER connectWiFi(), not before it:
    // webServer.begin() with no Wi-Fi driver initialized yet
    // crashes the S3 with "assert failed: xQueueSemaphoreTake"
    // and a boot loop. In the old AP+STA code the softAP call
    // had initialized the driver before begin(), which hid this.
    // connectWiFi() sets WIFI_STA, joins, and starts mDNS, so
    // by the time this runs the mDNS name is known.
    Serial.print("Web preview: station mode only (no AP) — reachable at ");
    Serial.print(previewBaseUrl());
    Serial.print("/ and http://");
    Serial.print(WiFi.localIP());
    Serial.println("/");
  }
  webServer.on("/", HTTP_GET, handleRoot);
  webServer.on("/display.bmp", HTTP_GET, handleBmp);
  webServer.on("/refresh", HTTP_GET, handleRefresh);
  webServer.on("/setup", HTTP_GET, handleSetup);
  webServer.on("/save", HTTP_POST, handleSave);
  webServer.on("/clear", HTTP_POST, handleClear);
  webServer.onNotFound([]() { webServer.send(404, "text/plain", "Not found"); });
  webServer.begin();
}

// ---------------------------------------------------------------- sleep
// The most recent scheduled refresh instant at or before `now`:
// today at midnight, or today at the second refresh hour, whichever
// is later and not in the future. Returns 0 if neither has happened
// yet today (only possible before midnight, i.e. never in practice —
// midnight today has always passed once the day has started).
static time_t latestScheduledRefresh(time_t now) {
  struct tm lt; localtime_r(&now, &lt);
  struct tm mid = lt; mid.tm_hour = 0; mid.tm_min = 0; mid.tm_sec = 0;
  mid.tm_isdst = -1;
  time_t midT = mktime(&mid);
  struct tm second = lt; second.tm_hour = g_secondRefreshHour;
  second.tm_min = 0; second.tm_sec = 0; second.tm_isdst = -1;
  time_t secT = mktime(&second);
  time_t latest = 0;
  if (midT <= now) latest = midT;
  if (secT <= now && secT > latest) latest = secT;
  return latest;
}

// Sleep until the next scheduled refresh: midnight, or the second
// refresh hour — whichever comes first. After a midnight refresh the
// device sleeps until the second hour; after the second refresh it
// sleeps until midnight. If the second hour is 0 (midnight), both
// times coincide and the device refreshes once a day, at midnight.
static void sleepUntilNextRefresh() {
  time_t now = mktime(&nowLocal);
  struct tm mid = nowLocal; mid.tm_hour = 0; mid.tm_min = 0; mid.tm_sec = 0;
  mid.tm_isdst = -1;
  time_t midT = mktime(&mid);
  if (midT <= now) midT += 86400;  // next midnight
  struct tm second = nowLocal; second.tm_hour = g_secondRefreshHour;
  second.tm_min = 0; second.tm_sec = 0; second.tm_isdst = -1;
  time_t secT = mktime(&second);
  if (secT <= now) secT += 86400;  // next second refresh
  time_t nextT = midT < secT ? midT : secT;
  uint64_t sleepUs = (uint64_t)(nextT - now) * 1000000ULL;
  struct tm nt; localtime_r(&nextT, &nt);
  Serial.printf("Sleeping %.1f hours until next refresh (%02d:00)\n",
                (nextT - now) / 3600.0, nt.tm_hour);
  if (epaperEnabled) display.hibernate();  // cut power to the panel drivers
  WiFi.disconnect(true);
  esp_sleep_enable_timer_wakeup(sleepUs);
  esp_deep_sleep_start();
}

static void sleepOnError() {
  Serial.println("Sleeping 1 hour after error");
  if (epaperEnabled) display.hibernate();
  WiFi.disconnect(true);
  esp_sleep_enable_timer_wakeup((uint64_t)SLEEP_ON_ERROR_SEC * 1000000ULL);
  esp_deep_sleep_start();
}

// ---------------------------------------------------------------- main
void setup() {
  Serial.begin(115200);
#ifdef BOARD_ESP32S3_SUPERMINI
  // S3 native USB CDC needs a moment before the first prints, or the
  // early serial output is lost.
  delay(2000);
#else
  delay(500);
#endif
  Serial.println("\ngarmin-epd starting");

  loadSettings();
  // No credentials stored yet -> setup mode: bring the AP up and
  // serve the setup page instead of trying to fetch Garmin data.
  // (No button-hold trigger: holding BOOT/GPIO0 at reset puts the
  // chip into the ROM download bootloader, so the sketch never runs.
  // To get back into setup later, use the Setup link on the preview
  // page, or the "Forget saved settings" button on the setup page.)
  setupMode = !hasCredentials();

  previewEnabled = WEB_PREVIEW_ENABLED != 0 || setupMode;
  // Without a panel attached, e-paper init can stall on the BUSY pin,
  // so in preview mode the panel is skipped unless explicitly wanted.
  epaperEnabled = !previewEnabled || WEB_PREVIEW_DRAW_EPAPER != 0;

  // In setup mode the AP must come up first, so the setup page
  // can be served. In normal mode the web server must NOT start
  // here: webServer.begin() before Wi-Fi is initialized crashes
  // with "assert failed: xQueueSemaphoreTake" and a boot loop
  // (Dec 4, 2026, first STA-only test). It is started below,
  // after updateData() -> connectWiFi(), instead.
  if (previewEnabled && setupMode) startWebPreview();

  if (epaperEnabled) {
    SPI.begin(EPD_SCK_PIN, -1, EPD_MOSI_PIN, EPD_CS_PIN);
    display.init(115200, true, 2, false);
    display.setRotation(0);
    display.setTextColor(GxEPD_BLACK);
    display.setFullWindow();
  }

  if (setupMode) {
    lastError = "No setup yet — join garmin-epd, open 192.168.4.1/setup";
    Serial.println("No Wi-Fi/Worker credentials stored.");
    Serial.println("Setup mode: join the garmin-epd network and open http://192.168.4.1/setup");
    renderAll(false);
    Serial.println("Web setup running at http://192.168.4.1/setup — staying awake, no deep sleep.");
    return;  // loop() serves the web server
  }

  bool ok = updateData();
  previewOk = ok;
  renderAll(ok);
  // Remember which scheduled refresh the boot fetch covers, so the
  // preview auto-refresh below does not re-fetch for a refresh time
  // that just passed before boot.
  lastAutoRefreshEpoch = latestScheduledRefresh(time(nullptr));

  Serial.println("Display updated");
  if (previewEnabled) {
    // Now Wi-Fi is initialized (connectWiFi ran inside
    // updateData), so starting the web server here is safe.
    // If Wi-Fi failed, connectWiFi still set WIFI_STA mode, so
    // begin() does not crash — the server just has no station
    // IP to serve on until Wi-Fi comes up.
    startWebPreview();
    Serial.print("Web preview running at ");
    Serial.print(previewBaseUrl());
    Serial.print("/ and http://");
    Serial.print(WiFi.localIP());
    Serial.println("/ — station mode only, no AP, staying awake, no deep sleep.");
    Serial.println("Preview auto-refreshes at midnight and at the configured second hour.");
    return;  // loop() serves the web server
  }
  if (ok) sleepUntilNextRefresh();
  else sleepOnError();
}

void loop() {
  if (previewEnabled) {
    webServer.handleClient();
    if (rebootPending && millis() >= rebootAt) {
      delay(100);
      ESP.restart();
    }
    if (refreshRequested && !setupMode) {
      refreshRequested = false;
      Serial.println("Manual refresh requested — fetching Garmin");
      bool ok = updateData();
      previewOk = ok;
      renderAll(ok);
      lastAutoRefreshEpoch = latestScheduledRefresh(time(nullptr));
    }
    // Preview mode stays awake, so re-fetch at the scheduled times
    // instead of only on manual /refresh. Checked every 30 s: if
    // the latest scheduled refresh (midnight or the second hour)
    // is newer than the last auto refresh, fetch and redraw.
    if (!setupMode && millis() - lastPreviewCheckMs >= 30000) {
      lastPreviewCheckMs = millis();
      time_t now = time(nullptr);
      if (now > 1700000000L) {
        time_t due = latestScheduledRefresh(now);
        if (due > 0 && due > lastAutoRefreshEpoch) {
          lastAutoRefreshEpoch = due;
          Serial.println("Scheduled refresh time reached — fetching Garmin");
          bool ok = updateData();
          previewOk = ok;
          renderAll(ok);
        }
      }
    }
    delay(2);
  }
  // Never reached in normal mode — setup() ends in deep sleep.
}
