# garmin-epd

A daily Garmin + calendar display for a desk or wall. Built for VS Code + PlatformIO.

> This project used to pull its weekly stats from Strava. Strava made
> its API subscriber-only in June 2026, so the Strava route is dead
> unless the app owner pays for a subscription. It now uses Garmin's
> free Personal API instead (see "Garmin setup" below). The display,
> calendar, and web preview are unchanged — only the data source
> changed.

**Hardware:** DFRobot FireBeetle 2 ESP32-E + 7.5" e-paper (800×480, black/white) + DESPI-C02 adapter, powered by 3× AA batteries.

**What it shows, twice a day — at midnight, and at 4 PM (configurable):**
- Left: a generic month calendar, Sunday start, today highlighted, with the date and day of week in the header
- Right: this week (Sunday–Saturday, miles) — total distance, total time, elevation
- Cycling focus: max power this week, hours in Zone 2, avg power, longest ride
- Pie chart of **time by sport** (moving time, not distance) — Cycling / Running / Swimming / Other. Slices with no time that week are hidden, so a ride-only week shows a single slice.

![Sample layout](docs/sample-layout.webp)

Sample week in the image: Cycling 6h 15m / 118.4 mi (64%), Running 2h 20m / 15.2 mi (24%), Swimming 1h 10m / 2.1 mi (12%). Total 9h 45m / 135.7 mi, max power 864 W, 3.9 h in Zone 2.

## Hardware

| Part | Notes |
|---|---|
| DFRobot FireBeetle 2 ESP32-E (DFR0654) | Low-power board, USB-C. ~14 µA in deep sleep, ~83 mA for ~15 s while awake. Do not substitute a generic DevKit — its USB chip + LED + regulator idle at 5–10 mA and will drain AA batteries in weeks. |
| Waveshare 7.5" e-paper V2, 800×480, black/white | Or Good Display GDEY075T7, same panel. Skip red / 7-color panels: slower refresh, more battery. |
| DESPI-C02 adapter | Set the RESE switch to **0.47**. Waveshare HAT rev 2.2 / 2.3 is not recommended for this build. |
| 3× AA holder + low-quiescent 3.3 V buck | 3× alkaline = 4.5 V. You need a buck (or LDO with very low quiescent current) to 3.3 V. See Power below. |
| Jumper wires | 8 wires for the display. |

### Wiring — DESPI-C02 to FireBeetle 2 ESP32-E

| DESPI-C02 | FireBeetle 2 ESP32-E |
|---|---|
| BUSY | GPIO 14 |
| RES | GPIO 21 |
| D/C | GPIO 22 |
| CS | GPIO 13 |
| SCK | GPIO 18 |
| SDI (MOSI) | GPIO 23 |
| GND | GND |
| 3.3V | 3V3 |

The panel itself connects to the DESPI-C02 with its flat ribbon cable. The pins above are the defaults in `include/config.h` and `src/main.cpp` — if you wire differently, change them there.

Full notes in [docs/wiring.md](docs/wiring.md).

### Low-power setup — do this

1. **Cut the FireBeetle low-power pad.** On the FireBeetle 2 ESP32-E there is a thin trace labelled for low power. Cut it with a knife. This disconnects the RGB LED from battery power and drops sleep current by ~500 µA, to ~13 µA. After the cut the LED only runs on USB power.
2. **No other LEDs.** Do not add a power LED. The e-paper keeps its image with no power at all, so there is nothing to indicate.
3. **Hibernate before sleep.** The firmware calls `display.hibernate()` before `esp_deep_sleep_start()`. Do not remove that.

## Power — 3× AA

3× AA alkaline in series is 4.5 V, about 2500 mAh. **Do not feed 4.5 V straight into the FireBeetle 3V3 pin.** Use a low-quiescent buck converter to 3.3 V (quiescent < 10 µA, e.g. a Pololu 3.3 V step-down), 3× AA holder → buck → FireBeetle 3V3 + GND.

Rough budget, once-daily refresh:
- Sleep: ~20–25 µA total (ESP32 + buck + hibernated panel) ≈ 0.6 mAh/day
- Wake: ~25 s at ~100 mA for Wi-Fi + Garmin + full refresh ≈ 0.7 mAh per refresh, twice a day ≈ 1.4 mAh/day
- Total: ~2.0 mAh/day

In practice, with self-discharge, cold, and Wi-Fi retries, expect 6–12 months on a set of alkalines. For reference, the same board + panel runs 6–12 months on a 5000 mAh LiPo at 30-minute refresh, so twice-daily is much easier on battery.

There is no battery-percentage readout in this build, by design: a buck holds 3.3 V constant until the AAs are nearly dead, so a voltage reading would read “full” until it suddenly is not. If you want a low-battery warning, use a buck with a low-battery / power-good output and wire it to a GPIO.

## Setup — VS Code + PlatformIO

1. Install [VS Code](https://code.visualstudio.com/) and the **PlatformIO IDE** extension.
2. Clone / download this repo and open the folder in VS Code.
3. There is no secrets file to fill in any more — Wi-Fi, the Worker URL + relay token, timezone and refresh hour are entered on the device's web setup page after flashing (see "First-time setup" below). Do not create a `secrets.h`: the firmware does not read one. The Garmin key is a Cloudflare Worker secret (see "Garmin setup").
4. Plug the FireBeetle in over USB-C.
5. In VS Code: **PlatformIO: Upload** (or `pio run -t upload` in the terminal).
6. Open the serial monitor at 115200. On first boot the board has no settings yet, so it comes up in setup mode (see below) instead of fetching. Once set up, on success the display draws, then the board deep sleeps until the next scheduled refresh (midnight or the second refresh hour). On failure it draws an error box and retries in 1 hour.

If the upload fails while the board is asleep, hold **BOOT**, tap **RST**, release BOOT, then upload again.

## First-time setup — web setup page

No Wi-Fi password, Worker URL, relay token, or other setting is
hard-coded into the firmware. Settings are stored in Preferences
(NVS) on the device and entered on a web page served by the ESP32
itself — the same pattern as the Portal e-ink calendar (plug in USB,
the access point comes up, open the page). The Garmin key itself is
not entered here at all — it lives only as a secret on the
Cloudflare Worker (see "Garmin setup" below).

**First boot (no settings stored yet):**
1. Flash the firmware and power the board over USB.
2. The board starts its open Wi-Fi access point **`garmin-epd`** and serves the setup page instead of fetching Garmin data. The e-paper (if attached) shows a "No setup yet" message.
3. On a phone or laptop, join the Wi-Fi network **garmin-epd** (no password).
4. Open **http://192.168.4.1/setup** in a browser (the preview page at `/` redirects there in setup mode).
5. Enter the settings and press **Save settings**. The device reboots and fetches Garmin.

**Fields on the setup page (`/setup`):**

| Field | What it is | Default |
|---|---|---|
| Wi-Fi SSID | Your home Wi-Fi network name | — (required) |
| Wi-Fi password | Your home Wi-Fi password | — (required; stored, never shown back) |
| Cloudflare Worker URL | Full /activities URL from the deployed Worker, e.g. `https://garmin-epd-relay.<your-subdomain>.workers.dev/activities` | — (required) |
| Relay token | The same RELAY_TOKEN secret set on the Worker | — (required; stored, never shown back) |
| Timezone | POSIX TZ string, e.g. `CST6CDT,M3.2.0,M11.1.0` for America/Chicago | America/Chicago |
| Second refresh hour (0–23) | Evening refresh hour; see "Refresh schedule" below | 16 (4 PM) |

The Wi-Fi password and relay token fields are always blank in the
form — blank means "keep the saved value" — and neither is ever
printed to Serial or shown on the preview page. Only the SSID,
Worker URL, timezone and refresh hour are prefilled.

**Changing settings later:** after setup the device is in station
mode only — there is no access point. Stay on your home Wi-Fi and
open the preview at **http://&lt;mdns-name&gt;.local/** (the mDNS
name is `garmin-epd-` plus the low 16 bits of the chip ID in hex,
e.g. `garmin-epd-a1b2`, printed on Serial at boot), or at the DHCP
IP printed on Serial, then use the **Setup** link, or go straight
to `http://<mdns-name>.local/setup`. In normal battery mode the
web server is not up, so use preview mode (USB power) to change
settings. The setup page also has a **Forget saved settings**
button, which clears Preferences and reboots back into setup mode
(access point at 192.168.4.1 again).

**No button-hold trigger:** holding BOOT (GPIO0) at reset puts the
chip into the ROM download bootloader, so the sketch never runs —
a button hold cannot open setup. The triggers are: missing
credentials at boot, the Setup link / `/setup` route while the
preview is up, and "Forget saved settings".

**Refresh schedule:** the display refreshes twice a day — at
**midnight** (fixed, rolls the day over and picks up any new Garmin
activities) and at the **second refresh hour** (default 16:00, set on
the setup page). Most rides finish by about 3 PM, so the 4 PM
refresh means the evening display already reflects that day's ride.
In battery mode the device deep-sleeps between refreshes, waking for
whichever comes next. In preview mode, which stays awake, it checks
the clock every 30 seconds and re-fetches at those times, as well as
on manual Refresh. Setting the second hour to 0 means midnight only
— one refresh a day.

**More than one device on the same home Wi-Fi:** on the home
network each device is a normal DHCP client (no fixed IP), each
keeps its own Preferences, and the Worker relay is stateless per
request (a fresh 24-hour Garmin token per Worker call, no refresh
token to race over), so two devices pulling the same Garmin
account just make duplicate reads. Each device also gets
its own mDNS name (`garmin-epd-` + chip ID, see below), so they
do not collide on the network. The only shared identifier is the
setup-mode access point: every device in setup broadcasts the
same SSID **`garmin-epd`** at 192.168.4.1, so set up one device at a
time — if two are in setup at once, a phone joining `garmin-epd`
may land on either one.

## Web preview — no e-paper needed

With `WEB_PREVIEW_ENABLED` set to 1 in `include/config.h` (the default), the ESP32 serves the display as a web page on your home Wi-Fi, in station mode only (no access point after setup):

1. Flash the firmware, power over USB, and wait for it to join your home Wi-Fi (settings already saved from first-time setup).
2. Stay on your home Wi-Fi — do not join any ESP32 network.
3. Open **http://&lt;mdns-name&gt;.local/** in a browser, e.g. `http://garmin-epd-a1b2.local/`. The exact name is printed on Serial at boot, along with the DHCP IP, which works as a fallback if `.local` does not resolve on your computer.

The page shows the exact 800×480 image the e-paper panel would show, at native size — 1:1 pixels, no scaling — served as a 1-bit BMP (`/display.bmp`). A **Refresh from Garmin** link re-fetches the week and redraws it, and a **Setup** link opens the setup page. In preview mode the display also re-fetches by itself at the scheduled refresh times (midnight and the second refresh hour), not only on manual Refresh.

How it works: all the drawing code in `src/main.cpp` now takes an `Adafruit_GFX &`, so `drawFrame()` draws the same frame once to the e-paper and once to an in-memory `GFXcanvas1` (800×480, 1-bit). The web server streams that canvas as a BMP. The e-paper path is unchanged.

Notes:
- Preview mode stays awake to serve the page, so it does **not** deep sleep. Use USB power, not the 3× AA pack, while previewing.
- With no panel attached, the e-paper is skipped in preview mode (`WEB_PREVIEW_DRAW_EPAPER` is 0 by default) — e-paper init can stall on the BUSY pin with nothing connected. Once the panel is wired, set it to 1 if you want both the panel and the web page, or set `WEB_PREVIEW_ENABLED` to 0 for normal battery-powered daily operation.
- The ESP32 is in station mode only in preview (no access point after setup). The access point at 192.168.4.1, SSID `garmin-epd`, exists only in setup mode, when no credentials are stored yet. AP+STA mode was removed in favour of station-only. It was once suspected of causing the Garmin HTTP -1; that turned out to be TLS 1.3, not AP+STA (see "Garmin setup"). The mDNS name is unique per device (`garmin-epd-` + chip ID), so multiple devices on the same home Wi-Fi do not collide.

## ESP32-S3 Supermini build

The FireBeetle build above is the battery build. The same code also builds for an ESP32-S3 Supermini, as a USB-powered preview / development board — it is **not** a drop-in swap:

```bash
pio run -e esp32s3_supermini
pio run -t upload -e esp32s3_supermini
```

What changes in the `esp32s3_supermini` env (see `platformio.ini` and `include/config.h`):

- **Board:** there is no official Supermini board in PlatformIO, so it uses `esp32-s3-devkitc-1`. Assumes the common ESP32-S3FH4R2 board: 4 MB flash, 2 MB QSPI PSRAM. Check your chip marking if yours differs.
- **Pins:** the FireBeetle pins do not exist on the Supermini headers. Only GPIO 1–13, 43, and 44 are on the headers; 14, 18, and 21 are back solder pads, and 22/23 are not broken out at all. The S3 wiring uses header pins only, on the default SPI bus:

| DESPI-C02 | ESP32-S3 Supermini |
|---|---|
| BUSY | GPIO 5 |
| RES | GPIO 4 |
| D/C | GPIO 2 |
| CS | GPIO 10 |
| SCK | GPIO 12 |
| SDI (MOSI) | GPIO 11 |
| GND | GND |
| 3.3V | 3V3 |

- **USB serial:** `ARDUINO_USB_CDC_ON_BOOT=1` and `ARDUINO_USB_MODE=1` are set, and setup waits 2 s after `Serial.begin()`. The S3 has native USB, so without CDC on boot the serial monitor stays blank. If the board does not appear, hold BOOT, tap RST, release BOOT, then upload again.
- **Power:** treat the Supermini as USB-powered only. It has an RGB LED on GPIO48 and no low-power pad to cut, so it will not match the FireBeetle's AA battery life in daily deep-sleep mode. The web preview mode (staying awake on home Wi-Fi, at http://&lt;mdns-name&gt;.local/) is the natural fit for it.
- **Partitions:** the `esp32-s3-devkitc-1` board defaults to an 8 MB partition table, which does not fit a 4 MB Supermini — the bootloader rejects it with `partition 3 invalid - offset 0x340000 size 0x330000 exceeds flash chip size 0x400000` and reboots in a loop. This env sets `board_build.partitions = max_app_4MB.csv` (single app partition, no OTA / spiffs) to fix that. Do not use `default.csv` either: its app slots are only 0x140000 each and this firmware is already about 1.16 MB.

Check your own board's silkscreen first — "Supermini" is a generic third-party format, and flash, PSRAM, LED, and regulator details vary by seller.

## Garmin setup

This build uses Garmin's **Personal API** — free, for one person's own
data, no application or approval step. It does **not** use the business
Garmin Connect Developer Program, which is enterprise-only and does not
support personal use.

**The ESP32 does not call Garmin directly.** Its Arduino mbedTLS build
only speaks TLS 1.2, and `personal.connectapi.garmin.com` requires
TLS 1.3 — proven Dec 4, 2026: TLS 1.2 fails with a protocol_version
fatal alert, TLS 1.3 succeeds, on the same PC/network, while Python
(OpenSSL) succeeds and Windows curl (schannel) and the ESP32
(mbedTLS) both fail. A Cloudflare Worker in `worker/` does the
TLS 1.3 part: it exchanges the key for a 24-hour token and fetches
the activity search, then hands the ESP32 the same JSON over HTTPS
to Cloudflare's edge, which the ESP32 can reach over TLS 1.2.

1. Sign in to Garmin Connect on the web (connect.garmin.com).
2. Open the Personal API Key page (Garmin Connect Web > Settings >
   Personal API Key, or connect.garmin.com/app/settings/personalApiToken).
3. Select **Create Key**, read and accept the terms, choose an
   expiration period — pick **1 year**, the longest — and select Create.
4. Copy the key immediately: it is shown only once. Treat it like a
   password. If you lose it, delete it on Garmin Connect Web and
   generate a new one. Garmin emails you about a week before it
   expires.
5. Deploy the Worker (see `worker/README.md`): `npx wrangler deploy`,
   then set its two secrets — `GARMIN_API_KEY` (this key) and
   `RELAY_TOKEN` (any random string) — with `wrangler secret put`.
6. Enter the Worker URL and relay token on the device's setup page
   (see "First-time setup" above) — no file to edit, no re-upload
   needed just to change them.
7. Save — the device reboots and fetches through the Worker. On every
   wake after that the Worker exchanges the key for a fresh 24-hour
   access token (the token endpoint returns the token as plain text,
   not JSON; there are no refresh tokens).

### Key expiry — no permanent key exists

A Personal API key lasts at most **1 year** (30 / 90 / 180 days /
1 year, chosen at creation). It is shown only once and cannot be
auto-renewed — creating a new one is a manual, logged-in Garmin
Connect Web flow. Only the annual key rotation is manual: the
24-hour access token **is** auto-renewed by the Worker on each call.

- **Reminder:** Garmin emails you about a week before the key
  expires. Note the creation date when you make the key — the expiry
  is 1 year from then.
- **When it expires:** the next refresh fails and the display and
  preview page show a distinct error — **"Garmin key expired or
  invalid"** — instead of a generic auth failure, and the serial log
  says the key expired or invalid. The display keeps the last good
  image and retries in 1 hour, as with any failed refresh.
- **Replacing it:** create a new key on Garmin Connect Web, then on
  your computer run `npx wrangler secret put GARMIN_API_KEY` from
  the `worker/` folder and `npx wrangler deploy`. No ESP32 change,
  no setup-page change, no reflash.

Optional check first, on your computer:
```bash
pip install requests
python3 scripts/get_garmin_token.py
```
Paste the key when prompted. It prints this week's activities as the
ESP32 will see them — date, type, distance, moving time, elevation,
avg/max power, Zone 2 seconds — so you can confirm the numbers before
flashing. You can also test the deployed Worker directly:
```bash
curl -H "X-Relay-Token: <your-relay-token>" "https://garmin-epd-relay.<your-subdomain>.workers.dev/activities?startDate=2026-11-29&endDate=2026-12-04"
```

### How the numbers are computed

- **Week:** Sunday (local date) through today. Computed on-device from NTP time.
- **Total distance / time / elevation:** summed from `GET /activities?startDate=<Sunday>&endDate=<today>` on the Worker, which fetches `/activitylist-service/activities/search/activities` from `https://personal.connectapi.garmin.com` — one page of `SummarizedActivityDTO` records, with `distance` (metres), `movingDuration` (seconds), `elevationGain` (metres).
- **Max power:** the highest `maxPower` across this week's rides. **Avg power:** `avgPower` weighted by each ride's `movingDuration`.
- **Zone 2 time:** summed from each ride's `powerTimeInZone_2` field in the same search summary — seconds in power zone 2, using Garmin's power zones. No extra per-ride calls and no FIT parsing, unlike the old Strava version (which needed a zones call per ride). Requires a power meter; if a ride has no power data the fields are null and the display shows `--`.
- **Pie chart:** by `movingDuration` per sport, not distance. That is why a 1-hour swim still shows up next to a 6-hour ride. Sport mapping from `activityType.typeKey`: cycling / road_biking / mountain_biking / indoor_cycling / virtual_ride → Cycling, running / trail_running / treadmill_running / track_running / indoor_running → Running, swimming / lap_swimming / open_water_swimming → Swimming, everything else → Other.
- **Calls:** 2 per wake (token + activity search, both done by the Worker). Garmin publishes no rate limit for the Personal API; 2 calls a day is far inside any reasonable limit. The ESP32 makes 1 call per wake, to the Worker.

## Changing things

- **Units:** miles / feet / watts are in `include/config.h` and the labels in `src/main.cpp`. Change both together.
- **Week start:** Sunday is hard-coded in `sundayEpoch()` in `src/main.cpp`. For Monday, subtract `(tm_wday + 6) % 7` days instead of `tm_wday`.
- **Refresh schedule:** midnight (fixed) plus a second refresh hour, default 16 (4 PM), set on the setup page (`/setup`) and stored in Preferences. `DEFAULT_SECOND_REFRESH_HOUR` in `include/config.h` is only the default used before the device has been set up. In battery mode the device sleeps until the next of the two times after each successful refresh.
- **Panel variant:** if your panel is the older GDEW075T7 (EK79655), change the driver in `src/main.cpp` from `GxEPD2_750_GDEY075T7` to `GxEPD2_750_T7` and rebuild.
- **Layout:** `drawHeader()`, `drawCalendar()`, and `drawStatsAndPie()` in `src/main.cpp` own the 800×480 layout. The sample image in `docs/sample-layout.webp` is the target to match.

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| Display stays blank / white | Wiring, or DESPI-C02 RESE switch not on 0.47. Check BUSY is wired — the driver waits on it. |
| “WiFi failed” on serial | SSID / password saved on the setup page (Preferences), or 5 GHz-only network (ESP32 is 2.4 GHz only). |
| “Garmin key expired or invalid” | The Personal API key is bad, deleted, or has expired (max 1 year, see "Key expiry" above). Create a new key on Garmin Connect Web, then `npx wrangler secret put GARMIN_API_KEY` from `worker/` and `npx wrangler deploy`. No ESP32 change. |
| “Relay token rejected - check Setup” | The relay token on the setup page does not match the Worker's RELAY_TOKEN secret. Check it in Setup, or reset it with `npx wrangler secret put RELAY_TOKEN` and deploy. |
| “Garmin relay failed” | The Worker call failed for another reason (not 401). Check the serial log for the HTTP code, and test the Worker directly with curl (see "Garmin setup"). A 502 from the Worker means Garmin's side failed. |
| “Garmin parse failed” | Garmin returned something the ESP32 could not parse (or nothing at all). Check the serial log for the HTTP code first. |
| Totals look low / empty week | The search only returns activities that started between Sunday and today (local dates). Activities recorded on a device that has not synced to Garmin Connect yet are not in the API at all. |
| Z2 shows `--` | No power meter on those rides, or no power zones set in Garmin Connect. Zone 2 here is Garmin's power zones, not Strava's, so the numbers can differ slightly from what Strava used to show. |
| Upload fails | Board is in deep sleep. Hold BOOT, tap RST, release BOOT, upload. |
| Short battery life | Generic DevKit, an added LED, or a buck with high quiescent current. See Power above. |

## Files

```
platformio.ini            PlatformIO + VS Code project (FireBeetle 2 ESP32-E)
src/main.cpp              All firmware: Wi-Fi, NTP, Garmin, calendar, pie chart, sleep, web preview
include/config.h          Pins, timezone, refresh hour, Garmin limits, web preview (no secrets)
include/secrets.h.example Note only: secrets.h is gone — settings live in Preferences, entered on the setup page
scripts/get_garmin_token.py  Garmin Personal API key check + week preview
scripts/test_garmin_tls.py  TLS 1.2 vs 1.3 test against personal.connectapi.garmin.com
worker/                   Cloudflare Worker relay (src/index.js, wrangler.toml, README.md)
docs/sample-layout.webp   Target layout, sample week
docs/wiring.md            Wiring + low-power notes
```

## License

MIT — see [LICENSE](LICENSE).
