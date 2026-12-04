# strava-epd

A daily Strava + calendar display for a desk or wall. Built for VS Code + PlatformIO.

**Hardware:** DFRobot FireBeetle 2 ESP32-E + 7.5" e-paper (800×480, black/white) + DESPI-C02 adapter, powered by 3× AA batteries.

**What it shows, once a day at 6 AM:**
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
- Wake: ~25 s at ~100 mA for Wi-Fi + Strava + full refresh ≈ 0.7 mAh/day
- Total: ~1.3 mAh/day

In practice, with self-discharge, cold, and Wi-Fi retries, expect 9–18 months on a set of alkalines. For reference, the same board + panel runs 6–12 months on a 5000 mAh LiPo at 30-minute refresh, so daily is much easier on battery.

There is no battery-percentage readout in this build, by design: a buck holds 3.3 V constant until the AAs are nearly dead, so a voltage reading would read “full” until it suddenly is not. If you want a low-battery warning, use a buck with a low-battery / power-good output and wire it to a GPIO.

## Setup — VS Code + PlatformIO

1. Install [VS Code](https://code.visualstudio.com/) and the **PlatformIO IDE** extension.
2. Clone / download this repo and open the folder in VS Code.
3. Copy the secrets template:
   ```bash
   cp include/secrets.h.example include/secrets.h
   ```
   Fill in `include/secrets.h` (see Strava setup below). `secrets.h` is git-ignored — never commit it.
4. Plug the FireBeetle in over USB-C.
5. In VS Code: **PlatformIO: Upload** (or `pio run -t upload` in the terminal).
6. Open the serial monitor at 115200 to watch the first fetch. On success the display draws, then the board deep sleeps until 6 AM tomorrow. On failure it draws an error box and retries in 1 hour.

If the upload fails while the board is asleep, hold **BOOT**, tap **RST**, release BOOT, then upload again.

## Web preview — no e-paper needed

With `WEB_PREVIEW_ENABLED` set to 1 in `include/config.h` (the default), the ESP32 starts an open Wi-Fi access point called `strava-epd` and serves the display as a web page:

1. Flash the firmware (with `include/secrets.h` filled in, as above — the preview still fetches real Strava data over your home Wi-Fi).
2. On a phone or laptop, join the Wi-Fi network **strava-epd** (no password).
3. Open **http://192.168.4.1/** in a browser.

The page shows the exact 800×480 image the e-paper panel would show, at native size — 1:1 pixels, no scaling — served as a 1-bit BMP (`/display.bmp`). A **Refresh from Strava** link re-fetches the week and redraws it.

How it works: all the drawing code in `src/main.cpp` now takes an `Adafruit_GFX &`, so `drawFrame()` draws the same frame once to the e-paper and once to an in-memory `GFXcanvas1` (800×480, 1-bit). The web server streams that canvas as a BMP. The e-paper path is unchanged.

Notes:
- Preview mode stays awake to serve the page, so it does **not** deep sleep. Use USB power, not the 3× AA pack, while previewing.
- With no panel attached, the e-paper is skipped in preview mode (`WEB_PREVIEW_DRAW_EPAPER` is 0 by default) — e-paper init can stall on the BUSY pin with nothing connected. Once the panel is wired, set it to 1 if you want both the panel and the web page, or set `WEB_PREVIEW_ENABLED` to 0 for normal battery-powered daily operation.
- The ESP32 is in AP+STA mode in preview: the access point is at 192.168.4.1, while the station still connects to your home Wi-Fi for NTP and Strava.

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
- **Power:** treat the Supermini as USB-powered only. It has an RGB LED on GPIO48 and no low-power pad to cut, so it will not match the FireBeetle's AA battery life in daily deep-sleep mode. The web preview mode (staying awake at http://192.168.4.1/) is the natural fit for it.
- **Partitions:** the `esp32-s3-devkitc-1` board defaults to an 8 MB partition table, which does not fit a 4 MB Supermini — the bootloader rejects it with `partition 3 invalid - offset 0x340000 size 0x330000 exceeds flash chip size 0x400000` and reboots in a loop. This env sets `board_build.partitions = max_app_4MB.csv` (single app partition, no OTA / spiffs) to fix that. Do not use `default.csv` either: its app slots are only 0x140000 each and this firmware is already about 1.16 MB.

Check your own board's silkscreen first — "Supermini" is a generic third-party format, and flash, PSRAM, LED, and regulator details vary by seller.

## Strava setup

The ESP32 cannot do the browser OAuth flow, so you do it once on your computer and give the device a long-lived refresh token.

1. Create an API app at https://www.strava.com/settings/api
   - Application Name: `strava-epd`
   - Category: Visualisation
   - Website: `http://localhost`
   - Authorization Callback Domain: `localhost`
   - Note the Client ID and Client Secret.
2. Run the helper:
   ```bash
   pip install requests
   python3 scripts/get_strava_token.py
   ```
   Paste your Client ID / Secret, open the printed URL, click Authorize, then paste the redirected `http://localhost/?code=...` URL back in.
3. Copy the printed `refresh_token` into `include/secrets.h` as `STRAVA_REFRESH_TOKEN`, with the Client ID / Secret alongside it.
4. Re-upload. On every wake the device trades the refresh token for a fresh access token.

Scopes requested: `read,activity:read_all`. The `activity:read_all` scope is needed if any of your activities are private; without it, private activities are invisible to the API and your totals will be low.

### How the numbers are computed

- **Week:** Sunday 00:00 America/Chicago through now. Computed on-device from NTP time.
- **Total distance / time / elevation:** summed from `GET /athlete/activities?after=<Sunday epoch>`.
- **Max power:** the highest `max_watts` across this week's rides. The summary list usually carries it; if not, the device fetches the detailed activity.
- **Zone 2 time:** for each ride, `GET /activities/{id}/zones` and sums `distribution_buckets[1].time` for `type == "power"` (bucket 1 is Zone 2 in your Strava power zones). Requires a power meter. If there is no power data, the display shows `--`.
- **Pie chart:** by `moving_time` per sport, not distance. That is why a 1-hour swim still shows up next to a 6-hour ride. Sport mapping: Ride / VirtualRide / EBikeRide → Cycling, Run / VirtualRun / TrailRun → Running, Swim → Swimming, everything else → Other.
- **Rate limits:** Strava allows 100 requests / 15 min and 1000 / day. This build uses about 1 + number-of-activities + number-of-rides calls per day, well under.

## Changing things

- **Units:** miles / feet / watts are in `include/config.h` and the labels in `src/main.cpp`. Change both together.
- **Week start:** Sunday is hard-coded in `sundayEpoch()` in `src/main.cpp`. For Monday, subtract `(tm_wday + 6) % 7` days instead of `tm_wday`.
- **Refresh time:** `REFRESH_HOUR_LOCAL` in `include/config.h` (default 6 AM). The device sleeps until the next 6 AM after each successful refresh.
- **Panel variant:** if your panel is the older GDEW075T7 (EK79655), change the driver in `src/main.cpp` from `GxEPD2_750_GDEY075T7` to `GxEPD2_750_T7` and rebuild.
- **Layout:** `drawHeader()`, `drawCalendar()`, and `drawStatsAndPie()` in `src/main.cpp` own the 800×480 layout. The sample image in `docs/sample-layout.webp` is the target to match.

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| Display stays blank / white | Wiring, or DESPI-C02 RESE switch not on 0.47. Check BUSY is wired — the driver waits on it. |
| “WiFi failed” on serial | SSID / password in `secrets.h`, or 5 GHz-only network (ESP32 is 2.4 GHz only). |
| “Strava auth failed” | Client ID / Secret / refresh token wrong, or the token was revoked at strava.com/settings/apps. Re-run `get_strava_token.py`. |
| “Strava activities failed” with `HTTP 403` on serial | Strava returns 403 for every `/api/v3/*` call when the API app is Inactive. Since 2026 Strava gates API access behind an active subscription on the account that owns the app: no subscription, the app is switched to Inactive, and the token refresh still returns 200 — only the API calls fail. Check the app status at https://www.strava.com/settings/api, subscribe / reactivate there, then re-upload. The serial log now prints Strava's error JSON, e.g. `{"resource":"Application","field":"Status","code":"Inactive"}` confirms this. If the JSON instead complains about a scope, re-authorize with `activity:read_all`. A quick test with a fresh access token: `GET https://www.strava.com/api/v3/athlete` — 403 there too means the app is Inactive, not a scope or endpoint problem. |
| Totals look low | Private activities need `activity:read_all`. Re-authorize with that scope. |
| Z2 shows `--` | No power meter on those rides, or no power zones set in Strava. |
| Upload fails | Board is in deep sleep. Hold BOOT, tap RST, release BOOT, upload. |
| Short battery life | Generic DevKit, an added LED, or a buck with high quiescent current. See Power above. |

## Files

```
platformio.ini            PlatformIO + VS Code project (FireBeetle 2 ESP32-E)
src/main.cpp              All firmware: Wi-Fi, NTP, Strava, calendar, pie chart, sleep, web preview
include/config.h          Pins, timezone, refresh hour, Strava limits, web preview (no secrets)
include/secrets.h.example Copy to secrets.h and fill in (git-ignored)
scripts/get_strava_token.py  One-time OAuth helper
docs/sample-layout.webp   Target layout, sample week
docs/wiring.md            Wiring + low-power notes
```

## License

MIT — see [LICENSE](LICENSE).
