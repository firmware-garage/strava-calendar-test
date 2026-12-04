/*
 * strava-epd
 *
 * FireBeetle 2 ESP32-E + 7.5" e-paper (800x480, B/W) + DESPI-C02
 * Shows this week's Strava stats (Sunday start, miles) alongside a
 * generic month calendar. Refreshes once a day at 6 AM, then deep sleeps.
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
 * Strava flow (per wake):
 *   1. POST oauth/token with the stored refresh token -> access token
 *   2. GET /athlete/activities?after=<Sunday 00:00 local, as UTC epoch>
 *   3. For each Ride: GET /activities/{id}/zones -> power Z2 seconds
 *      (distribution_buckets[1] for type=="power") and max_watts.
 *      If the summary activity already carries max_watts, that is used
 *      and the extra detail call is skipped.
 *
 * Web preview (no e-paper needed):
 *   With WEB_PREVIEW_ENABLED in include/config.h (default on), the ESP32
 *   also starts an open Wi-Fi access point "strava-epd" at 192.168.4.1
 *   and serves the exact same 800x480 image as a 1-bit BMP at
 *   http://192.168.4.1/ — the page shows it at native size, 1:1 pixels.
 *   The drawing code below is shared: drawFrame() draws once to the
 *   e-paper and once to an in-memory GFXcanvas1, so the web image is
 *   pixel-for-pixel what the panel would show. Preview mode stays awake
 *   (no deep sleep) so the page keeps serving — use USB power, not the
 *   3x AA pack, while previewing. Set WEB_PREVIEW_ENABLED to 0 for the
 *   normal battery-powered daily mode.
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
#include <Adafruit_GFX.h>
#include <GxEPD2_BW.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSans12pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold18pt7b.h>
#include <Fonts/FreeSansBold24pt7b.h>

#include "config.h"
#include "secrets.h"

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
static struct tm nowLocal;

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
  Serial.println(WIFI_SSID);
  // In preview mode keep the access point up alongside the station.
  if (previewEnabled) WiFi.mode(WIFI_AP_STA);
  else WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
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
  return true;
}

static bool syncTime() {
  configTime(0, 0, NTP_SERVER_1, NTP_SERVER_2);
  setenv("TZ", TIMEZONE_STR, 1);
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

// ---------------------------------------------------------------- Strava
static String httpGet(const String &url, const String &bearer, int &outCode) {
  WiFiClientSecure client;
  client.setInsecure();  // Simplicity for a personal display. See README
                         // if you want to pin Strava's cert instead.
  client.setTimeout(HTTP_TIMEOUT_MS / 1000);
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.begin(client, url);
  http.addHeader("Authorization", "Bearer " + bearer);
  http.addHeader("Accept", "application/json");
  outCode = http.GET();
  // Always read the body, not only on 200: Strava's error JSON is
  // what tells a 403 apart — e.g. {"resource":"Application",
  // "field":"Status","code":"Inactive"} means the API app is
  // deactivated, while a scope problem says something else.
  // (Previously the body was discarded on non-200, so a 403 gave
  // no reason at all.)
  String payload = http.getString();
  http.end();
  return payload;
}

// Trade the long-lived refresh token for a short-lived access token.
// Returns "" on failure. If Strava rotates the refresh token, the new
// one is printed on Serial — update secrets.h and re-upload.
static String refreshAccessToken() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.begin(client, STRAVA_TOKEN_URL);
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  String body = String("client_id=") + STRAVA_CLIENT_ID +
                "&client_secret=" + STRAVA_CLIENT_SECRET +
                "&refresh_token=" + STRAVA_REFRESH_TOKEN +
                "&grant_type=refresh_token";
  int code = http.POST(body);
  String payload = http.getString();
  http.end();
  if (code != HTTP_CODE_OK) {
    Serial.printf("Strava token: HTTP %d %s\n", code, payload.c_str());
    lastError = "Strava auth failed";
    return "";
  }
  JsonDocument doc;
  if (deserializeJson(doc, payload)) {
    lastError = "Strava auth parse failed";
    return "";
  }
  if (doc["refresh_token"].is<const char*>()) {
    const char* newRefresh = doc["refresh_token"];
    if (String(newRefresh) != String(STRAVA_REFRESH_TOKEN)) {
      Serial.println("NOTE: Strava rotated your refresh token. Update secrets.h:");
      Serial.println(newRefresh);
    }
  }
  const char* token = doc["access_token"];
  if (!token) { lastError = "Strava auth failed"; return ""; }
  return String(token);
}

static String sportGroup(const String &type) {
  if (type == "Ride" || type == "VirtualRide" || type == "EBikeRide" ||
      type == "Handcycle" || type == "Velomobile")
    return "Ride";
  if (type == "Run" || type == "VirtualRun" || type == "TrailRun")
    return "Run";
  if (type == "Swim") return "Swim";
  return "Other";
}

// Power Zone 2 seconds for one activity, via GET /activities/{id}/zones.
// Returns -1 if there is no power data (no power meter / no zones).
static long fetchPowerZ2Sec(const String &token, long activityId) {
  int code = 0;
  String url = String(STRAVA_API_BASE) + "/activities/" + String(activityId) + "/zones";
  String payload = httpGet(url, token, code);
  if (code != HTTP_CODE_OK) return -1;
  JsonDocument doc;
  if (deserializeJson(doc, payload)) return -1;
  for (JsonObject zone : doc.as<JsonArray>()) {
    if (String((const char*)zone["type"]) != "power") continue;
    JsonArray buckets = zone["distribution_buckets"];
    // Buckets are ordered by zone: [0]=Z1, [1]=Z2, [2]=Z3, ...
    if (buckets.size() > 1 && !buckets[1]["time"].isNull()) {
      return buckets[1]["time"].as<long>();
    }
    return -1;
  }
  return -1;
}

// Detailed activity, only used when the summary has no max_watts.
// Returns max_watts, or -1.
static long fetchMaxWatts(const String &token, long activityId) {
  int code = 0;
  String url = String(STRAVA_API_BASE) + "/activities/" + String(activityId);
  String payload = httpGet(url, token, code);
  if (code != HTTP_CODE_OK) return -1;
  JsonDocument doc;
  if (deserializeJson(doc, payload)) return -1;
  if (!doc["max_watts"].isNull()) return doc["max_watts"].as<long>();
  return -1;
}

static bool fetchWeek(const String &token) {
  time_t after = sundayEpoch();
  int code = 0;
  String url = String(STRAVA_API_BASE) + "/athlete/activities?after=" +
               String((long)after) + "&per_page=" + String(STRAVA_ACTIVITIES_PER_PAGE);
  String payload = httpGet(url, token, code);
  if (code != HTTP_CODE_OK) {
    Serial.printf("Strava activities: HTTP %d %s\n", code, payload.c_str());
    lastError = "Strava activities failed";
    return false;
  }
  JsonDocument doc;
  if (deserializeJson(doc, payload)) {
    lastError = "Strava parse failed";
    return false;
  }
  JsonArray acts = doc.as<JsonArray>();
  stats.activityCount = acts.size();
  Serial.printf("Strava: %d activities since Sunday\n", stats.activityCount);

  for (JsonObject a : acts) {
    // Newer API uses sport_type; older uses type. Prefer sport_type.
    String type = "";
    if (a["sport_type"].is<const char*>()) type = (const char*)a["sport_type"];
    else if (a["type"].is<const char*>()) type = (const char*)a["type"];
    String group = sportGroup(type);
    long moving = a["moving_time"].as<long>();
    double dist = a["distance"].as<double>();
    double elev = a["total_elevation_gain"].as<double>();
    long id = a["id"].as<long>();

    stats.totalMovingSec += moving;
    stats.totalDistanceM += dist;
    stats.totalElevationM += elev;

    if (group == "Ride") {
      stats.rideSec += moving; stats.rideDistM += dist; stats.rideCount++;
      if (dist > stats.longestRideM) stats.longestRideM = dist;
      long mw = -1;
      if (!a["max_watts"].isNull()) mw = a["max_watts"].as<long>();
      if (mw < 0 && id > 0) mw = fetchMaxWatts(token, id);
      if (mw > stats.maxWatts) stats.maxWatts = mw;
      if (!a["average_watts"].isNull()) {
        double aw = a["average_watts"].as<double>();
        stats.rideAvgWattsSum += aw * moving;
        stats.rideAvgWattsSec += moving;
        stats.hasPower = true;
      }
      // Z2: one extra call per ride. Rides per week are few, so this
      // stays well inside Strava's rate limit.
      if (id > 0) {
        long z2 = fetchPowerZ2Sec(token, id);
        if (z2 >= 0) { stats.z2Sec += z2; stats.hasPower = true; }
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

// One full data update: Wi-Fi + NTP + Strava. Stats are reset first so
// a /refresh does not double-count the week.
static bool updateData() {
  stats = WeekStats();
  lastError = "";
  bool ok = connectWiFi() && syncTime();
  String token = "";
  if (ok) {
    token = refreshAccessToken();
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
  String html =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
    "<title>Strava EPD — 800x480 preview</title>"
    "<style>body{margin:0;background:#555;font-family:sans-serif;color:#eee}"
    "main{width:800px;margin:24px auto}"
    "img{display:block;width:800px;height:480px;background:#fff;"
    "image-rendering:pixelated;border:1px solid #000}"
    "p{margin:12px 0;font-size:14px}"
    "a{color:#fff}</style></head><body><main>"
    "<img src=\"/display.bmp?t=" + String(millis()) + "\" "
    "width=\"800\" height=\"480\" "
    "alt=\"Strava e-paper display, 800 by 480\">"
    "<p>This is the exact 800x480 image the e-paper panel would show, "
    "at native size — no scaling. "
    "<a href=\"/refresh\">Refresh from Strava</a> &nbsp;|&nbsp; "
    "<a href=\"/display.bmp\">Direct BMP</a></p>"
    "<p>Preview mode: the ESP32 stays awake to serve this page. "
    "Use USB power, not the 3x AA pack. "
    "Set WEB_PREVIEW_ENABLED to 0 in include/config.h for normal "
    "battery-powered daily operation.</p>"
    "</main></body></html>";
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

static void startWebPreview() {
  // ESP32 SoftAP default address is 192.168.4.1; set it explicitly.
  IPAddress apIP(192, 168, 4, 1);
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
  WiFi.softAP(WEB_PREVIEW_AP_SSID);
  Serial.print("Web preview AP: ");
  Serial.print(WEB_PREVIEW_AP_SSID);
  Serial.print(" at http://192.168.4.1/ (AP IP ");
  Serial.print(WiFi.softAPIP());
  Serial.println(")");
  webServer.on("/", HTTP_GET, handleRoot);
  webServer.on("/display.bmp", HTTP_GET, handleBmp);
  webServer.on("/refresh", HTTP_GET, handleRefresh);
  webServer.onNotFound([]() { webServer.send(404, "text/plain", "Not found"); });
  webServer.begin();
}

// ---------------------------------------------------------------- sleep
static void goToSleep() {
  // Sleep until next 6 AM local. Compute from nowLocal.
  time_t now = mktime(&nowLocal);
  struct tm next = nowLocal;
  next.tm_hour = REFRESH_HOUR_LOCAL; next.tm_min = 0; next.tm_sec = 0;
  next.tm_isdst = -1;
  time_t nextT = mktime(&next);
  if (nextT <= now) nextT += 86400;  // already past 6 AM today -> tomorrow
  uint64_t sleepUs = (uint64_t)(nextT - now) * 1000000ULL;
  Serial.printf("Sleeping %.1f hours until next 6 AM\n", (nextT - now) / 3600.0);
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
  Serial.println("\nstrava-epd starting");

  previewEnabled = WEB_PREVIEW_ENABLED != 0;
  // Without a panel attached, e-paper init can stall on the BUSY pin,
  // so in preview mode the panel is skipped unless explicitly wanted.
  epaperEnabled = !previewEnabled || WEB_PREVIEW_DRAW_EPAPER != 0;

  if (previewEnabled) startWebPreview();

  if (epaperEnabled) {
    SPI.begin(EPD_SCK_PIN, -1, EPD_MOSI_PIN, EPD_CS_PIN);
    display.init(115200, true, 2, false);
    display.setRotation(0);
    display.setTextColor(GxEPD_BLACK);
    display.setFullWindow();
  }

  bool ok = updateData();
  previewOk = ok;
  renderAll(ok);

  Serial.println("Display updated");
  if (previewEnabled) {
    Serial.println("Web preview running at http://192.168.4.1/ — staying awake, no deep sleep.");
    return;  // loop() serves the web server
  }
  if (ok) goToSleep();
  else sleepOnError();
}

void loop() {
  if (previewEnabled) {
    webServer.handleClient();
    delay(2);
  }
  // Never reached in normal mode — setup() ends in deep sleep.
}
