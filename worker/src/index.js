// garmin-epd-relay — Cloudflare Worker
//
// Why this exists: the ESP32's Arduino mbedTLS build only speaks
// TLS 1.2, and personal.connectapi.garmin.com requires TLS 1.3
// (proven Dec 4, 2026: TLS 1.2 fails with a protocol_version fatal
// alert, TLS 1.3 succeeds, on the same PC/network). The ESP32
// therefore cannot call Garmin directly at all. This Worker does
// the TLS 1.3 part: it exchanges the Garmin Personal API key for a
// 24-hour token and fetches the week's activities, then hands the
// ESP32 the same JSON over HTTPS — Cloudflare's edge, which the
// ESP32 can already reach over TLS 1.2 (proven: HTTPS GET to
// cloudflare.com returned 200 from the ESP32).
//
// The Garmin key never lives on the ESP32. It is a Worker secret
// (GARMIN_API_KEY). The ESP32 authenticates to this Worker with a
// second secret (RELAY_TOKEN, header X-Relay-Token), which is
// stored in the ESP32's Preferences via its setup page. If the
// relay token ever leaks, rotate it in both places; the Garmin
// key itself stays untouched.
//
// Endpoints:
//   GET /health — public, {"ok":true}, for a quick deployment check.
//   GET /activities?startDate=YYYY-MM-DD&endDate=YYYY-MM-DD
//     — requires X-Relay-Token. Returns Garmin's
//     SummarizedActivityDTO array as-is, so the ESP32 parses it
//     exactly as it used to parse Garmin's own response.
//
// Secrets (set with `wrangler secret put <NAME>`):
//   GARMIN_API_KEY — Personal API key from Garmin Connect Web.
//   RELAY_TOKEN    — any random string; must match the ESP32 setup.

const GARMIN_BASE = "https://personal.connectapi.garmin.com";
const TOKEN_URL =
  GARMIN_BASE +
  "/personalapitoken-service/personal-api/personal-api-key/token";
const ACTIVITIES_URL =
  GARMIN_BASE +
  "/activitylist-service/activities/search/activities";

function json(data, status = 200) {
  return new Response(JSON.stringify(data), {
    status,
    headers: { "content-type": "application/json" },
  });
}

function isDate(s) {
  return typeof s === "string" && /^\d{4}-\d{2}-\d{2}$/.test(s);
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);

    if (request.method === "GET" && url.pathname === "/health") {
      return json({ ok: true });
    }

    if (request.method !== "GET" || url.pathname !== "/activities") {
      return json({ error: "not found" }, 404);
    }

    if (!env.RELAY_TOKEN || request.headers.get("X-Relay-Token") !== env.RELAY_TOKEN) {
      return json({ error: "unauthorized" }, 401);
    }
    if (!env.GARMIN_API_KEY) {
      return json({ error: "garmin key not configured" }, 500);
    }

    const startDate = url.searchParams.get("startDate");
    const endDate = url.searchParams.get("endDate");
    if (!isDate(startDate) || !isDate(endDate)) {
      return json({ error: "startDate and endDate (YYYY-MM-DD) are required" }, 400);
    }

    // 1. Exchange the key for a 24-hour token (plain text, not JSON).
    const tokenRes = await fetch(TOKEN_URL, {
      method: "POST",
      headers: {
        Authorization: `ApiKey ${env.GARMIN_API_KEY}`,
        Accept: "text/plain",
      },
    });
    if (!tokenRes.ok) {
      // 401/403 here means the Garmin key is bad or expired.
      return json(
        { error: "garmin token failed", status: tokenRes.status },
        tokenRes.status === 401 || tokenRes.status === 403 ? 401 : 502,
      );
    }
    const token = (await tokenRes.text()).trim();
    if (!token) {
      return json({ error: "garmin token empty" }, 502);
    }

    // 2. Activity search, Sunday through today, one page.
    const activitiesRes = await fetch(
      `${ACTIVITIES_URL}?startDate=${startDate}&endDate=${endDate}&start=0&limit=50`,
      {
        headers: {
          Authorization: `Bearer ${token}`,
          Accept: "application/json",
        },
      },
    );
    if (!activitiesRes.ok) {
      return json(
        { error: "garmin activities failed", status: activitiesRes.status },
        activitiesRes.status === 401 || activitiesRes.status === 403 ? 401 : 502,
      );
    }

    // Pass Garmin's array through unchanged.
    return new Response(await activitiesRes.text(), {
      status: 200,
      headers: { "content-type": "application/json" },
    });
  },
};
