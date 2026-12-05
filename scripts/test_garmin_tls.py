#!/usr/bin/env python3
"""Test which TLS versions personal.connectapi.garmin.com accepts.

The ESP32 (mbedTLS) and Windows curl (schannel) both fail the TLS
handshake to this host with a fatal alert, while Python (OpenSSL)
succeeds. This script forces TLS 1.2 only, then TLS 1.3 only, then
the default, and reports the HTTP status for a plain GET to /.
A 404 is the expected success — the base URL has no page, but a
404 proves the TLS handshake completed. Any exception means the
handshake failed for that version.

Run from the project folder:
    python scripts/test_garmin_tls.py
No Garmin key is needed for this test.
"""
import http.client
import ssl

HOST = "personal.connectapi.garmin.com"


def test(label, minimum, maximum):
    ctx = ssl.create_default_context()
    if minimum is not None:
        ctx.minimum_version = minimum
    if maximum is not None:
        ctx.maximum_version = maximum
    try:
        conn = http.client.HTTPSConnection(HOST, 443, context=ctx, timeout=15)
        conn.request("GET", "/")
        resp = conn.getresponse()
        resp.read()
        print(f"{label}: HTTP {resp.status} (handshake OK)")
        conn.close()
        return True
    except Exception as e:  # noqa: BLE001 - report any handshake failure
        print(f"{label}: FAILED: {type(e).__name__}: {e}")
        return False


def main():
    print(f"Testing TLS to https://{HOST}/")
    test("TLS 1.2 only", ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_2)
    test("TLS 1.3 only", ssl.TLSVersion.TLSv1_3, ssl.TLSVersion.TLSv1_3)
    test("default (no restriction)", None, None)


if __name__ == "__main__":
    main()
