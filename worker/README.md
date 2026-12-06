# garmin-epd-relay — Cloudflare Worker

Relay between the ESP32 and Garmin's Personal API. The ESP32's
Arduino mbedTLS build only speaks TLS 1.2, and
`personal.connectapi.garmin.com` requires TLS 1.3 (proven Dec 4,
2026: TLS 1.2 fails with a protocol_version fatal alert, TLS 1.3
succeeds). The ESP32 therefore cannot call Garmin directly. This
Worker does the TLS 1.3 part and hands the ESP32 the activities
over HTTPS to Cloudflare's edge, which the ESP32 can reach over
TLS 1.2.

## Deploy (once)

1. Free Cloudflare account, if you do not have one:
   https://dash.cloudflare.com/sign-up
2. From this `worker/` folder, with Node installed:
   ```
   npx wrangler login
   npx wrangler deploy
   ```
   Note the URL it prints, e.g.
   `https://garmin-epd-relay.<your-subdomain>.workers.dev`
3. Set the two secrets (values are typed at the prompt, never
   written in a file):
   ```
   npx wrangler secret put GARMIN_API_KEY
   npx wrangler secret put RELAY_TOKEN
   ```
   - `GARMIN_API_KEY`: your Garmin Personal API key from Garmin
     Connect Web > Settings > Personal API Key. Same key the PC
     test script uses. It lives only here — never on the ESP32.
   - `RELAY_TOKEN`: any random string, e.g. 32 characters from a
     password generator. This is what the ESP32 sends in the
     `X-Relay-Token` header. Rotate it by changing it in both
     places if it ever leaks.
4. Test it (replace the URL and token):
   ```
   curl https://garmin-epd-relay.<your-subdomain>.workers.dev/health
   curl -H "X-Relay-Token: <your-relay-token>" "https://garmin-epd-relay.<your-subdomain>.workers.dev/activities?startDate=2026-11-29&endDate=2026-12-04"
   curl -H "X-Relay-Token: <your-relay-token>" "https://garmin-epd-relay.<your-subdomain>.workers.dev/ytd"
   ```
   `/health` should return `{"ok":true}`. The activities call
   should return a JSON array (empty `[]` if no activities in
   that week — that is a valid answer). `/ytd` returns
   `{"year":2026,"ytdDistanceM":...,"ytdCount":...}` — the summed
   distance of every activity from Jan 1 to today, all sports.

## Redeploying after a code change

Only `worker/src/index.js` changes. Redeploy the same way you
deployed the first time — dashboard "Edit code", paste the new
file, Deploy — or `npx wrangler deploy` from this folder. A
redeploy does **not** clear the secrets; `GARMIN_API_KEY` and
`RELAY_TOKEN` stay set, and the ESP32 setup page needs no change.
5. On the ESP32 setup page, enter:
   - **Worker URL:** the full `/activities` URL, e.g.
     `https://garmin-epd-relay.<your-subdomain>.workers.dev/activities`
   - **Relay token:** the same `RELAY_TOKEN` value.
   Save, and the device reboots and fetches through the Worker.

## Rotating the Garmin key

The key lasts at most 1 year. When Garmin emails that it is
about to expire, create a new key on Garmin Connect Web, then:
```
npx wrangler secret put GARMIN_API_KEY
npx wrangler deploy
```
No ESP32 change is needed — the key is not on the device.

## What the Worker sees

Only the two secrets above, plus the date range the ESP32 asks
for. It returns Garmin's activity summary array unchanged. It
does not log, store, or share anything.
