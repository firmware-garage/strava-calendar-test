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
 * Garmin flow (per wake) — Garmin Connect Personal API (free, for
 * individuals; NOT the business Garmin Connect Developer Program,
 * which is enterprise-only):
 *   1. POST the stored personal API key to the Personal API token
 *      endpoint -> 24-hour access token (plain text, not JSON).
 *      No refresh tokens: a fresh token is fetched on every wake.
 *   2. GET /activitylist-service/activities/search/activities
 *      ?startDate=<Sunday, YYYY-MM-DD>&endDate=<today, YYYY-MM-DD>
 *      The search returns one page of SummarizedActivityDTO records.
 *      Zone 2 time comes straight from each ride's
 *      powerTimeInZone_2 field in that same summary — no extra
 *      per-ride calls, unlike the old Strava version.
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
 *   STA-only after setup is deliberate: AP+STA mode (AP at
 *   192.168.4.1 alongside the station) was suspected of interfering
 *   with the outbound TLS connection to Garmin (HTTP -1 on the token
 *   exchange, while the same key worked from a PC on the same
 *   network). Station mode uses only your home router for DNS and
 *   gateway, like any other client on the network.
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
// Wi-Fi, the Garmin key, timezone and refresh hour are stored in
// Preferences (NVS) and entered on the web setup page — see
// "settings" below and README.md "First-time setup".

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
static String lastError = "";

// Distinct error shown when the Garmin key is expired or invalid
// (HTTP 401/403 on the token or activities call). Kept short so it
// fits drawError's single 12pt line; the preview page adds the
// "enter a new key in Setup" pointer. The 24-hour access token is
// auto-renewed on every refresh — only the key itself (max 1 year)
// needs manual replacement, on the setup page.
static const char* KEY_EXPIRED_MSG = "Garmin key expired or invalid";
static struct tm nowLocal;

// ---------------------------------------------------------------- settings
// Wi-Fi, Garmin key, timezone and the second refresh hour are NOT
// hard-coded and NOT in a secrets.h file. They live in Preferences
// (NVS, namespace "garmin-epd") and are entered on the web setup page
// at http://192.168.4.1/setup — the same pattern as the Portal e-ink
// calendar (plug in USB, the AP comes up, open the page). The Wi-Fi
// password and Garmin key are never printed to Serial and never
// echoed back in the setup form.
// Refresh schedule (see sleepUntilNextRefresh): twice a day —
// midnight, plus a second refresh at g_secondRefreshHour (default
// 16:00, set on the setup page). Midnight is fixed, not a setting.
static String g_wifiSsid = "";
static String g_wifiPass = "";
static String g_garminKey = "";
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
  g_garminKey = prefs.getString("garmin_key", "");
  g_tzStr = prefs.getString("tz", DEFAULT_TIMEZONE_STR);
  g_secondRefreshHour = prefs.getUChar("refresh2_hr", DEFAULT_SECOND_REFRESH_HOUR);
  prefs.end();
  if (g_secondRefreshHour < 0 || g_secondRefreshHour > 23) g_secondRefreshHour = DEFAULT_SECOND_REFRESH_HOUR;
}

static bool hasCredentials() {
  return g_wifiSsid.length() > 0 && g_garminKey.length() > 0;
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
// Garmin Connect Personal API (free, for individuals — NOT the business
// Garmin Connect Developer Program, which is enterprise-only).
// Auth: a personal API key created on Garmin Connect Web, exchanged for
// a 24-hour access token. The token endpoint returns the token as
// plain text, NOT JSON, and there are no refresh tokens: a fresh token
// is fetched on every wake. See README.md "Garmin setup".
static String httpGet(const String &url, const String &bearer, int &outCode) {
  WiFiClientSecure client;
  client.setInsecure();  // Simplicity for a personal display. See README
                         // if you want to pin Garmin's cert instead.
  client.setTimeout(HTTP_TIMEOUT_MS / 1000);
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.begin(client, url);
  http.addHeader("Authorization", "Bearer " + bearer);
  http.addHeader("Accept", "application/json");
  unsigned long t0 = millis();
  outCode = http.GET();
  Serial.printf("Garmin GET: HTTP %d in %lu ms, error: %s\n",
                outCode, millis() - t0, http.errorToString(outCode).c_str());
  // Always read the body, not only on 200: Garmin's error body is
  // what tells a 401 (bad/expired key) apart from a 403 or a 400
  // (bad query parameter). Without it a failed call gives no reason.
  String payload = http.getString();
  http.end();
  return payload;
}

// Diagnostic probe: a plain HTTPS GET to the Garmin API base
// URL, before the token POST. The base URL has no page, so a
// working connection returns 404 — that still proves DNS + TLS
// to this host work. If this also returns -1, the problem is
// DNS/TLS to the host in general, not the token POST itself.
// Added Dec 4, 2026, while the token exchange returned HTTP -1
// on the ESP32 (STA-only, Pi-hole and timeout already ruled out)
// while the same key worked from a PC on the same network.
static void probeGarminHost() {
  Serial.print("Garmin probe: DNS server is ");
  Serial.println(WiFi.dnsIP());
  IPAddress garminIP;
  int dnsRes = WiFi.hostByName("personal.connectapi.garmin.com", garminIP);
  Serial.printf("Garmin probe: hostByName = %d, IP = %s\n",
                dnsRes, garminIP.toString().c_str());
  Serial.printf("Garmin probe: free heap %u, max alloc %u\n",
                ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(HTTP_TIMEOUT_MS / 1000);
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  unsigned long t0 = millis();
  http.begin(client, String(GARMIN_API_BASE) + "/");
  int code = http.GET();
  unsigned long elapsed = millis() - t0;
  Serial.printf("Garmin probe: GET / -> HTTP %d in %lu ms, error: %s\n",
                code, elapsed, http.errorToString(code).c_str());
  http.end();
  // TCP vs TLS split: plain TCP (no TLS) to the same Garmin IP.
  // If this connects, TCP is fine and the TLS handshake is the
  // failure. If this is also refused, TCP 443 out of this ESP32
  // is blocked somewhere before Garmin.
  {
    WiFiClient plain;
    plain.setTimeout(HTTP_TIMEOUT_MS / 1000);
    unsigned long t1 = millis();
    bool ok = plain.connect(garminIP, 443);
    Serial.printf("Garmin probe: plain TCP to %s:443 connected=%d in %lu ms\n",
                  garminIP.toString().c_str(), ok ? 1 : 0, millis() - t1);
    if (ok) plain.stop();
  }
  // Garmin vs everything else: HTTPS GET to a known-good host.
  // If this works, outbound HTTPS from the ESP32 works in
  // general and the failure is Garmin / Cloudflare specific.
  // If this also fails, outbound TCP 443 from this ESP32 is
  // blocked generally (router, firewall, or ESP network stack).
  {
    WiFiClientSecure client2;
    client2.setInsecure();
    client2.setTimeout(HTTP_TIMEOUT_MS / 1000);
    HTTPClient http2;
    http2.setTimeout(HTTP_TIMEOUT_MS);
    unsigned long t2 = millis();
    http2.begin(client2, "https://example.com/");
    int code2 = http2.GET();
    Serial.printf("Garmin probe: GET https://example.com/ -> HTTP %d in %lu ms, error: %s\n",
                  code2, millis() - t2, http2.errorToString(code2).c_str());
    http2.end();
  }
  // Cloudflare vs Garmin: HTTPS GET to www.cloudflare.com, also
  // behind Cloudflare. If this fails like Garmin, the ESP32 TLS
  // handshake is being rejected by Cloudflare in general. If
  // this works, the failure is Garmin-specific.
  {
    WiFiClientSecure client3;
    client3.setInsecure();
    client3.setTimeout(HTTP_TIMEOUT_MS / 1000);
    HTTPClient http3;
    http3.setTimeout(HTTP_TIMEOUT_MS);
    unsigned long t3 = millis();
    http3.begin(client3, "https://www.cloudflare.com/");
    int code3 = http3.GET();
    Serial.printf("Garmin probe: GET https://www.cloudflare.com/ -> HTTP %d in %lu ms, error: %s\n",
                  code3, millis() - t3, http3.errorToString(code3).c_str());
    http3.end();
  }
  // Direct TLS connect, bypassing HTTPClient: WiFiClientSecure
  // straight to the Garmin hostname. If this fails, the TLS
  // handshake itself fails, not something HTTPClient does.
  // If this connects, HTTPClient is the problem, not TLS.
  {
    WiFiClientSecure direct;
    direct.setInsecure();
    direct.setTimeout(HTTP_TIMEOUT_MS / 1000);
    unsigned long t4 = millis();
    bool ok = direct.connect("personal.connectapi.garmin.com", 443);
    Serial.printf("Garmin probe: direct TLS connect to personal.connectapi.garmin.com:443 connected=%d in %lu ms\n",
                  ok ? 1 : 0, millis() - t4);
    if (ok) direct.stop();
    char errBuf[128];
    int err = direct.lastError(errBuf, sizeof(errBuf));
    Serial.printf("Garmin probe: direct TLS lastError=%d %s\n", err, errBuf);
  }
  Serial.printf("Garmin probe: free heap after %u\n", ESP.getFreeHeap());
}

// Exchange the personal API key for a 24-hour access token.
// Returns "" on failure. The token endpoint returns the token as
// plain text (not JSON), possibly with trailing whitespace.
static String fetchGarminAccessToken() {
  probeGarminHost();
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(HTTP_TIMEOUT_MS / 1000);
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.begin(client, GARMIN_TOKEN_URL);
  http.addHeader("Authorization", "ApiKey " + g_garminKey);
  http.addHeader("Accept", "text/plain");
  unsigned long t0 = millis();
  int code = http.POST(String());
  unsigned long elapsed = millis() - t0;
  Serial.printf("Garmin token: HTTP %d in %lu ms, error: %s\n",
                code, elapsed, http.errorToString(code).c_str());
  String payload = http.getString();
  http.end();
  if (code != HTTP_CODE_OK) {
    Serial.printf("Garmin token: HTTP %d %s\n", code, payload.c_str());
    if (code == 401 || code == 403) {
      // The key itself is bad or has expired (keys last at most 1
      // year and cannot be auto-renewed). Say so plainly instead of
      // a generic auth failure, and point at Setup — a new key is
      // entered on the setup page, no reflash needed.
      Serial.println("Garmin token: key expired or invalid — enter a new key in Setup");
      lastError = KEY_EXPIRED_MSG;
    } else {
      lastError = "Garmin auth failed";
    }
    return "";
  }
  payload.trim();
  if (payload.length() == 0) {
    Serial.println("Garmin token: empty token in response");
    lastError = "Garmin auth failed";
    return "";
  }
  return payload;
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

// Format a local date as YYYY-MM-DD for Garmin's startDate/endDate.
static String isoDate(const struct tm &d) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
           d.tm_year + 1900, d.tm_mon + 1, d.tm_mday);
  return String(buf);
}

static bool fetchWeek(const String &token) {
  struct tm sun; time_t su = sundayEpoch(); localtime_r(&su, &sun);
  int code = 0;
  // Activity search, from Garmin's Personal API spec (verified in
  // garminconnect-js searchActivities, live-verified on a real
  // account): GET /activitylist-service/activities/search/activities
  // with startDate/endDate as YYYY-MM-DD (local start date,
  // inclusive), start = zero-based offset, limit = page size.
  // Do NOT pass a subtype as activityType — that is a 400; we fetch
  // all types and group them locally via activityType.typeKey.
  String url = String(GARMIN_API_BASE) +
               "/activitylist-service/activities/search/activities" +
               "?startDate=" + isoDate(sun) +
               "&endDate=" + isoDate(nowLocal) +
               "&start=0&limit=" + String(GARMIN_ACTIVITIES_PER_PAGE);
  String payload = httpGet(url, token, code);
  if (code != HTTP_CODE_OK) {
    Serial.printf("Garmin activities: HTTP %d %s\n", code, payload.c_str());
    if (code == 401 || code == 403) {
      // A 401/403 here with a just-minted token still means the key
      // is the problem — same distinct error as the token exchange.
      Serial.println("Garmin activities: key expired or invalid — enter a new key in Setup");
      lastError = KEY_EXPIRED_MSG;
    } else {
      lastError = "Garmin activities failed";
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
  stats.activityCount = acts.size();
  Serial.printf("Garmin: %d activities since Sunday\n", stats.activityCount);

  for (JsonObject a : acts) {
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

// One full data update: Wi-Fi + NTP + Garmin. Stats are reset first so
// a /refresh does not double-count the week.
static bool updateData() {
  stats = WeekStats();
  lastError = "";
  bool ok = connectWiFi() && syncTime();
  String token = "";
  if (ok) {
    token = fetchGarminAccessToken();
    if (token.length() == 0) ok = false;
  }
  if (ok) ok = fetchWeek(token);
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
  gfx.setFont(&FreeSansBold24pt7b);
  gfx.setTextColor(GxEPD_BLACK);
  gfx.setCursor(32, 58);
  gfx.printf("%s, %s %d, %d", DAY_NAMES[nowLocal.tm_wday],
                  MONTH_NAMES[nowLocal.tm_mon], nowLocal.tm_mday,
                  nowLocal.tm_year + 1900);
  // Right-aligned week range + updated time.
  struct tm sat; time_t s = saturdayEpoch(); localtime_r(&s, &sat);
  struct tm sun; time_t su = sundayEpoch(); localtime_r(&su, &sun);
  gfx.setFont(&FreeSansBold12pt7b);
  gfx.setCursor(468, 42);
  char weekBuf[64];
  snprintf(weekBuf, sizeof(weekBuf), "Week: Sun %s %d - Sat %s %d, %d",
           // Short month names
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
  gfx.print(weekBuf);
  gfx.setFont(&FreeSans12pt7b);
  gfx.setCursor(468, 68);
  gfx.printf("Updated %d:%02d AM  |  3x AA", nowLocal.tm_hour == 0 ? 12 : (nowLocal.tm_hour > 12 ? nowLocal.tm_hour - 12 : nowLocal.tm_hour), nowLocal.tm_min);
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
  int cellW = (w - 32) / 7, cellH = 52;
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
    gfx.drawRect(cx, cy, cellW, cellH, GxEPD_BLACK);
    if (d == today) {
      gfx.fillRect(cx, cy, cellW, cellH, GxEPD_BLACK);
      gfx.setTextColor(GxEPD_WHITE);
    } else {
      gfx.setTextColor(GxEPD_BLACK);
    }
    gfx.setCursor(cx + 14, cy + 34);
    gfx.printf("%d", d);
    gfx.setTextColor(GxEPD_BLACK);
  }
  gfx.setFont(&FreeSans9pt7b);
  gfx.setCursor(x + 16, y + h - 12);
  gfx.print("• Today highlighted");
}

// Fill a pie slice from angle a0 to a1 (radians) with a B/W pattern:
// 0 = solid black, 1 = diagonal hatch, 2 = dotted, 3 = white w/ outline.
static void fillSlice(Adafruit_GFX &gfx, int cx, int cy, int r, double a0, double a1, int pattern) {
  const int steps = 40;
  for (int i = 0; i < steps; i++) {
    double aA = a0 + (a1 - a0) * i / steps;
    double aB = a0 + (a1 - a0) * (i + 1) / steps;
    int x1 = cx + (int)(r * cos(aA)), y1 = cy + (int)(r * sin(aA));
    int x2 = cx + (int)(r * cos(aB)), y2 = cy + (int)(r * sin(aB));
    if (pattern == 0) {
      gfx.fillTriangle(cx, cy, x1, y1, x2, y2, GxEPD_BLACK);
    } else if (pattern == 3) {
      gfx.fillTriangle(cx, cy, x1, y1, x2, y2, GxEPD_WHITE);
      gfx.drawTriangle(cx, cy, x1, y1, x2, y2, GxEPD_BLACK);
    } else {
      // Hatch / dots: fill white first, then overlay the pattern by
      // drawing short lines/dots inside the triangle's bounding box is
      // expensive, so draw the triangle outline and a few hatch lines.
      gfx.fillTriangle(cx, cy, x1, y1, x2, y2, GxEPD_WHITE);
      gfx.drawTriangle(cx, cy, x1, y1, x2, y2, GxEPD_BLACK);
      if (pattern == 1) {
        // Diagonal hatch across the slice edge.
        gfx.drawLine((x1 + cx) / 2, (y1 + cy) / 2, (x2 + cx) / 2, (y2 + cy) / 2, GxEPD_BLACK);
      } else {
        gfx.fillCircle((x1 + x2 + cx) / 3, (y1 + y2 + cy) / 3, 2, GxEPD_BLACK);
      }
    }
  }
  // Re-draw the arc edge so slices stay crisp.
  for (int i = 0; i <= steps; i++) {
    double a = a0 + (a1 - a0) * i / steps;
    gfx.drawPixel(cx + (int)(r * cos(a)), cy + (int)(r * sin(a)), GxEPD_BLACK);
  }
}

static void drawStatsAndPie(Adafruit_GFX &gfx, int x, int y, int w, int h) {
  gfx.drawRect(x, y, w, h, GxEPD_BLACK);
  int cx = x + 18;
  int cy = y + 14;

  gfx.setFont(&FreeSansBold18pt7b);
  gfx.setCursor(cx, cy + 22); gfx.print("THIS WEEK");
  gfx.drawLine(cx, cy + 32, x + w - 18, cy + 32, GxEPD_BLACK);
  cy += 44;

  gfx.setFont(&FreeSansBold12pt7b);
  auto row2 = [&](const char* label, const String &value) {
    gfx.setCursor(cx, cy + 18);
    gfx.print(label);
    // Right-align value.
    int16_t bx, by; uint16_t bw, bh;
    gfx.getTextBounds(value, 0, 0, &bx, &by, &bw, &bh);
    gfx.setCursor(x + w - 18 - bw, cy + 18);
    gfx.print(value);
    cy += 30;
  };
  row2("Total Distance", fmtMiles(stats.totalDistanceM));
  row2("Total Time", fmtHours(stats.totalMovingSec));
  char elevBuf[24]; snprintf(elevBuf, sizeof(elevBuf), "%d ft", (int)toFeet(stats.totalElevationM));
  row2("Elevation", String(elevBuf));

  cy += 6;
  gfx.drawLine(cx, cy, x + w - 18, cy, GxEPD_BLACK);
  cy += 10;
  gfx.setFont(&FreeSansBold18pt7b);
  gfx.setCursor(cx, cy + 22); gfx.print("CYCLING");
  gfx.drawLine(cx, cy + 32, x + w - 18, cy + 32, GxEPD_BLACK);
  cy += 44;

  gfx.setFont(&FreeSansBold12pt7b);
  // Two-column cycling rows.
  gfx.setCursor(cx, cy + 18); gfx.print("Max Power");
  gfx.setCursor(cx + 118, cy + 18);
  gfx.print(stats.hasPower || stats.maxWatts > 0 ? String(stats.maxWatts) + " W" : "--");
  gfx.setCursor(cx + 196, cy + 18); gfx.print("Zone 2 Time");
  gfx.setCursor(cx + 308, cy + 18);
  gfx.print(stats.z2Sec > 0 ? fmtHours1dp(stats.z2Sec) : "--");
  cy += 30;
  gfx.setCursor(cx, cy + 18); gfx.print("Avg Power");
  gfx.setCursor(cx + 118, cy + 18);
  if (stats.rideAvgWattsSec > 0) {
    gfx.print(String((int)(stats.rideAvgWattsSum / stats.rideAvgWattsSec)) + " W");
  } else gfx.print("--");
  gfx.setCursor(cx + 196, cy + 18); gfx.print("Longest Ride");
  gfx.setCursor(cx + 308, cy + 18);
  gfx.print(stats.longestRideM > 0 ? fmtMiles(stats.longestRideM) : "--");
  cy += 30;

  cy += 10;
  gfx.drawLine(cx, cy, x + w - 18, cy, GxEPD_BLACK);
  cy += 10;
  gfx.setFont(&FreeSansBold18pt7b);
  gfx.setCursor(cx, cy + 22); gfx.print("TIME BY SPORT");
  gfx.setFont(&FreeSans12pt7b);
  gfx.setCursor(cx + 218, cy + 22); gfx.print("— by moving time");
  gfx.drawLine(cx, cy + 32, x + w - 18, cy + 32, GxEPD_BLACK);
  cy += 44;

  // Pie chart, by moving time. Slices with 0 are skipped, so a
  // ride-only week shows a single solid slice.
  long total = stats.rideSec + stats.runSec + stats.swimSec + stats.otherSec;
  int px = cx + 62, py = cy + 62, pr = 58;
  if (total > 0) {
    double a = -M_PI / 2;  // start at top
    struct Slice { long sec; int pattern; };
    Slice slices[4] = {{stats.rideSec, 0}, {stats.runSec, 1}, {stats.swimSec, 2}, {stats.otherSec, 3}};
    for (auto &s : slices) {
      if (s.sec <= 0) continue;
      double span = 2 * M_PI * (double)s.sec / (double)total;
      fillSlice(gfx, px, py, pr, a, a + span, s.pattern);
      a += span;
    }
    gfx.drawCircle(px, py, pr, GxEPD_BLACK);
  } else {
    gfx.drawCircle(px, py, pr, GxEPD_BLACK);
    gfx.setFont(&FreeSans9pt7b);
    gfx.setCursor(px - 28, py + 4); gfx.print("No rides");
  }

  // Legend, right of the pie.
  int lx = cx + 148, ly = cy + 6;
  gfx.setFont(&FreeSansBold12pt7b);
  auto legendRow = [&](int pattern, const char* name, long sec, double distM) {
    // Swatch
    if (pattern == 0) gfx.fillRect(lx, ly, 18, 14, GxEPD_BLACK);
    else gfx.drawRect(lx, ly, 18, 14, GxEPD_BLACK);
    if (pattern == 1) gfx.drawLine(lx, ly + 14, lx + 18, ly, GxEPD_BLACK);
    if (pattern == 2) gfx.fillCircle(lx + 9, ly + 7, 2, GxEPD_BLACK);
    gfx.setCursor(lx + 26, ly + 13);
    int pct = total > 0 ? (int)(100.0 * sec / total + 0.5) : 0;
    gfx.printf("%s", name);
    gfx.setFont(&FreeSans9pt7b);
    gfx.setCursor(lx + 26, ly + 28);
    gfx.printf("%s — %s — %d%%", fmtHours(sec).c_str(), fmtMiles(distM).c_str(), pct);
    gfx.setFont(&FreeSansBold12pt7b);
    ly += 42;
  };
  if (stats.rideSec > 0) legendRow(0, "Cycling", stats.rideSec, stats.rideDistM);
  if (stats.runSec > 0) legendRow(1, "Running", stats.runSec, stats.runDistM);
  if (stats.swimSec > 0) legendRow(2, "Swimming", stats.swimSec, stats.swimDistM);
  if (stats.otherSec > 0) legendRow(3, "Other", stats.otherSec, 0);
  if (total == 0) {
    gfx.setFont(&FreeSans9pt7b);
    gfx.setCursor(lx, ly + 13);
    gfx.print("No activities yet");
    gfx.setCursor(lx, ly + 28);
    gfx.print("this week.");
  }
  gfx.setFont(&FreeSans9pt7b);
  gfx.setCursor(cx, y + h - 12);
  gfx.print("Data: moving time • All values for week");
}

static void drawError(Adafruit_GFX &gfx, const String &msg) {
  gfx.setFont(&FreeSansBold18pt7b);
  gfx.setCursor(32, 220);
  gfx.print("Update failed");
  gfx.setFont(&FreeSans12pt7b);
  gfx.setCursor(32, 260);
  gfx.print(msg);
  gfx.setCursor(32, 290);
  gfx.print("Will retry in 1 hour. Last image kept");
  gfx.setCursor(32, 320);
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
              "or is invalid — <a href=\"/setup\">enter a new key in "
              "Setup</a>. No reflash needed.";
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
  bool ok = updateData();
  previewOk = ok;
  renderAll(ok);
  webServer.sendHeader("Location", "/");
  webServer.send(303, "text/plain", "");
}

// ---------------------------------------------------------------- setup page
// GET /setup — the settings form. The Wi-Fi password and Garmin key are
// never echoed back: those fields are left blank, and blank means
// "keep the saved value". Only the SSID, timezone and refresh hour
// are prefilled. Nothing secret is printed to Serial, ever.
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
    ". Garmin key saved: " +
    String(g_garminKey.length() > 0 ? "yes" : "no") + ".</p>"
    "<form method=\"POST\" action=\"/save\">"
    "<label>Wi-Fi SSID</label>"
    "<input type=\"text\" name=\"ssid\" value=\"" + htmlEscape(g_wifiSsid) + "\" required>"
    "<label>Wi-Fi password</label>"
    "<input type=\"password\" name=\"pass\" placeholder=\"Leave blank to keep the saved password\">"
    "<label>Garmin Personal API key</label>"
    "<input type=\"password\" name=\"key\" placeholder=\"Leave blank to keep the saved key\">"
    "<p>Create the key on Garmin Connect Web (Settings &gt; Personal API "
    "Key), 1 year expiry. It is shown only once — if you lose it, "
    "delete it there and make a new one. Garmin emails a reminder "
    "about a week before it expires. Replacing it is just this page: "
    "paste the new key here and save — no reflash, no file to edit.</p>"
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
    "onsubmit=\"return confirm('Forget the saved Wi-Fi, Garmin key and settings, and reboot into setup?');\">"
    "<input type=\"submit\" value=\"Forget saved settings\">"
    "</form>"
    "</main></body></html>";
  webServer.send(200, "text/html", html);
}

// POST /save — store the form values in Preferences, then reboot so
// the device comes back up with the new settings and fetches Garmin.
static void handleSave() {
  String ssid = webServer.arg("ssid"); ssid.trim();
  String pass = webServer.arg("pass");  // blank = keep saved password
  String key = webServer.arg("key"); key.trim();  // blank = keep saved key
  String tz = webServer.arg("tz"); tz.trim();
  String hrArg = webServer.arg("refresh2_hour");
  int hour = hrArg.length() > 0 ? hrArg.toInt() : g_secondRefreshHour;

  String newSsid = ssid.length() > 0 ? ssid : g_wifiSsid;
  String newPass = pass.length() > 0 ? pass : g_wifiPass;
  String newKey = key.length() > 0 ? key : g_garminKey;
  String newTz = tz.length() > 0 ? tz : g_tzStr;
  if (hour < 0 || hour > 23) hour = g_secondRefreshHour;

  if (newSsid.length() == 0 || newKey.length() == 0) {
    webServer.send(400, "text/html",
      "<!DOCTYPE html><html><body><p>Wi-Fi SSID and Garmin key are both "
      "required. <a href=\"/setup\">Back to setup</a></p></body></html>");
    return;
  }

  Preferences prefs;
  prefs.begin("garmin-epd", false);
  prefs.putString("wifi_ssid", newSsid);
  prefs.putString("wifi_pass", newPass);
  prefs.putString("garmin_key", newKey);
  prefs.putString("tz", newTz);
  prefs.putUChar("refresh2_hr", (uint8_t)hour);
  prefs.end();
  g_wifiSsid = newSsid; g_wifiPass = newPass; g_garminKey = newKey;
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
    Serial.println("No Wi-Fi/Garmin credentials stored.");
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
