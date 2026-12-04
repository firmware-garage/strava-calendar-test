#!/usr/bin/env python3
"""
Garmin Personal API token helper for garmin-epd.

Run once on your computer (not on the ESP32) to check that a Garmin
personal API key works, and to see what the activity search returns
for this week. This replaces the old Strava OAuth helper — Strava's
API is subscriber-only since June 2026, so this project now uses
Garmin's free Personal API instead.

Usage:
  1. Sign in to Garmin Connect on the web, open the Personal API Key
     page, select Create Key, accept the terms, choose 1 year, and
     copy the key (it is shown only once).
  2. python3 scripts/get_garmin_token.py
  3. Paste the personal API key when prompted (or set
     GARMIN_PERSONAL_API_KEY in the environment).

The script exchanges the key for a 24-hour access token, then runs
the same activity search the ESP32 runs: this week's activities
(Sunday through today), and prints a one-line summary of each —
date, type, distance, moving time, elevation, avg/max power and
Zone 2 seconds. That is the data the display is built from.

The key is never written to disk by this script. Put it in
include/secrets.h as GARMIN_PERSONAL_API_KEY when you flash.

Requires: requests  (pip install requests)
"""
import os
import sys
from datetime import date, timedelta

try:
    import requests
except ImportError:
    print("Install requests first: pip install requests")
    sys.exit(1)

TOKEN_URL = (
    "https://personal.connectapi.garmin.com"
    "/personalapitoken-service/personal-api/personal-api-key/token"
)
API_BASE = "https://personal.connectapi.garmin.com"
SEARCH_URL = API_BASE + "/activitylist-service/activities/search/activities"

print("Garmin Personal API token helper for garmin-epd\n")
api_key = os.environ.get("GARMIN_PERSONAL_API_KEY", "").strip()
if not api_key:
    import getpass
    api_key = getpass.getpass("Garmin personal API key: ").strip()
if not api_key:
    print("No key given.")
    sys.exit(1)

# 1. Exchange the key for a 24-hour access token. The response is the
# token as plain text, NOT JSON.
resp = requests.post(
    TOKEN_URL, headers={"Authorization": f"ApiKey {api_key}"}, timeout=30
)
if resp.status_code != 200:
    print(f"Token exchange failed: HTTP {resp.status_code} {resp.text[:500]}")
    print("Check the key (it is shown only once when created — if you "
          "lost it, delete it on Garmin Connect Web and make a new one).")
    sys.exit(1)
token = resp.text.strip()
print("Token OK (24 hours, plain-text response as expected).")

# 2. This week's activities, Sunday through today — same query as the ESP32.
today = date.today()
sunday = today - timedelta(days=(today.weekday() + 1) % 7)
params = {
    "startDate": sunday.isoformat(),
    "endDate": today.isoformat(),
    "start": 0,
    "limit": 50,
}
resp = requests.get(
    SEARCH_URL, headers={"Authorization": f"Bearer {token}"},
    params=params, timeout=30,
)
if resp.status_code != 200:
    print(f"Activity search failed: HTTP {resp.status_code} {resp.text[:500]}")
    sys.exit(1)
acts = resp.json()
print(f"\n{len(acts)} activities {sunday} to {today}:\n")
for a in acts:
    type_key = (a.get("activityType") or {}).get("typeKey", "?")
    dist_km = (a.get("distance") or 0) / 1000.0
    moving_min = (a.get("movingDuration") or 0) / 60.0
    elev = a.get("elevationGain")
    avg_p = a.get("avgPower")
    max_p = a.get("maxPower")
    z2 = a.get("powerTimeInZone_2")
    print(
        f"{a.get('startTimeLocal', '')[:10]}  {type_key:22s} "
        f"{dist_km:6.1f} km  {moving_min:6.1f} min  "
        f"elev {elev if elev is not None else '-'} m  "
        f"avg {avg_p if avg_p is not None else '-'} W  "
        f"max {max_p if max_p is not None else '-'} W  "
        f"Z2 {z2 if z2 is not None else '-'} s"
    )
print("\nEnter the key on the device's setup page at "
      "http://192.168.4.1/setup (join the garmin-epd network first).")
