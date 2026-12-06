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
//   GET /ytd?year=YYYY — requires X-Relay-Token. Returns
//     {"year", "ytdDistanceM", "ytdCount"}: the summed distance
//     (metres) of every activity from Jan 1 to today. Garmin only
//     returns 50 activities per call, so a full year is paged
//     through here and summed on the Worker — the ESP32 only ever
//     receives one small number, never a year of activities.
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

    if (request.method !== "GET" || (url.pathname !== "/activities" && url.pathname !== "/ytd")) {
      return json({ error: "not found" }, 404);
    }

    if (!env.RELAY_TOKEN || request.headers.get("X-Relay-Token") !== env.RELAY_TOKEN) {
      return json({ error: "unauthorized" }, 401);
    }
    if (!env.GARMIN_API_KEY) {
      return json({ error: "garmin key not configured" }, 500);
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

    // 2a. /ytd: page through Jan 1 to today and sum the distance.
    // All sports, all activities — the caller asked for the total
    // mileage sum, not one sport. Pages are 50 at a time; the loop
    // stops on a short page (or an empty one).
    if (url.pathname === "/ytd") {
      const now = new Date();
      const year = parseInt(url.searchParams.get("year") || now.getUTCFullYear(), 10);
      if (!year || year < 2000 || year > 2100) {
        return json({ error: "year (YYYY) is required" }, 400);
      }
      const today = now.toISOString().slice(0, 10);
      const startDate = `${year}-01-01`;
      let ytdDistanceM = 0;
      let ytdCount = 0;
      let start = 0;
      for (;;) {
        const pageRes = await fetch(
          `${ACTIVITIES_URL}?startDate=${startDate}&endDate=${today}&start=${start}&limit=50`,
          {
            headers: {
              Authorization: `Bearer ${token}`,
              Accept: "application/json",
            },
          },
        );
        if (!pageRes.ok) {
          return json(
            { error: "garmin activities failed", status: pageRes.status },
            pageRes.status === 401 || pageRes.status === 403 ? 401 : 502,
          );
        }
        const page = await pageRes.json();
        for (const a of page) {
          if (typeof a.distance === "number") ytdDistanceM += a.distance;
          ytdCount++;
        }
        if (page.length < 50) break;
        start += 50;
      }
      return json({ year, ytdDistanceM, ytdCount });
    }

    // 2b. /activities: one page, Sunday through today, passed
    // through unchanged.
    const startDate = url.searchParams.get("startDate");
    const endDate = url.searchParams.get("endDate");
    if (!isDate(startDate) || !isDate(endDate)) {
      return json({ error: "startDate and endDate (YYYY-MM-DD) are required" }, 400);
    }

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
