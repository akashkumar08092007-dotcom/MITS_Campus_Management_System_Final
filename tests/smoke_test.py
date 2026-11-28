#!/usr/bin/env python3
"""Read-only MITS Campus API smoke test. Does not create people or send SMS."""
import json
import os
import sys
import urllib.error
import urllib.request

BASE = os.environ.get("MITS_BASE_URL", "http://127.0.0.1:18080").rstrip("/")

def request(path, method="GET", payload=None, token=None):
    headers = {"Accept": "application/json"}
    data = None
    if payload is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(payload).encode()
    if token:
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(BASE + path, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=10) as response:
            raw = response.read().decode()
            return response.status, json.loads(raw) if raw else {}
    except urllib.error.HTTPError as error:
        raw = error.read().decode()
        try:
            body = json.loads(raw) if raw else {}
        except json.JSONDecodeError:
            body = {"raw": raw}
        return error.code, body

def check(condition, message):
    if not condition:
        raise AssertionError(message)
    print("PASS:", message)

def main():
    code, health = request("/api/health")
    check(code == 200 and health.get("status") == "ok", "health endpoint")
    code, _ = request("/api/people")
    check(code in (401, 403), "people directory rejects anonymous access")
    code, _ = request("/api/sms/status")
    check(code == 401, "SMS gateway status requires its separate bearer token")

    username = os.environ.get("MITS_TEST_USERNAME", "")
    password = os.environ.get("MITS_TEST_PASSWORD", "")
    if not username or not password:
        print("INFO: Set MITS_TEST_USERNAME and MITS_TEST_PASSWORD to run authenticated read-only checks.")
        return

    code, login = request("/api/login", "POST", {"username": username, "password": password})
    check(code == 200 and bool(login.get("token")), "login returns a session token")
    token = login["token"]
    code, me = request("/api/me", token=token)
    check(code == 200 and bool(me.get("role")), "authenticated identity endpoint")
    code, dashboard = request("/api/dashboard", token=token)
    check(code == 200 and int(dashboard.get("slots_total", -1)) == 55, "dashboard reports configured 55 parking slots")
    check("branch_counts" in dashboard, "dashboard includes branch-wise presence field")
    code, slots = request("/api/slots", token=token)
    check(code == 200 and len(slots) == 55, "parking API returns 55 configured slots")
    check(sum(1 for row in slots if row.get("category") == "CAR") == 10, "10 car slots configured")
    check(sum(1 for row in slots if row.get("category") == "BIKE") == 45, "45 two-wheeler slots configured")
    code, _ = request("/api/logout", "POST", {}, token)
    check(code == 200, "logout revokes the current session")
    code, _ = request("/api/me", token=token)
    check(code == 401, "revoked session is rejected")

if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print("FAIL:", exc, file=sys.stderr)
        sys.exit(1)
