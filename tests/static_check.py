#!/usr/bin/env python3
"""Static checks for the MITS Campus web assets and Android manifest."""
from html.parser import HTMLParser
from pathlib import Path
import ast
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]

class PageParser(HTMLParser):
    def __init__(self):
        super().__init__()
        self.ids = []
        self.scripts = []
        self.body = {}
    def handle_starttag(self, tag, attrs):
        attrs = dict(attrs)
        if "id" in attrs:
            self.ids.append(attrs["id"])
        if tag == "script":
            self.scripts.append(attrs.get("src", ""))
        if tag == "body":
            self.body = attrs


def parse(path):
    parser = PageParser()
    parser.feed(path.read_text(encoding="utf-8"))
    parser.close()
    if len(parser.ids) != len(set(parser.ids)):
        raise AssertionError(f"Duplicate element IDs in {path.relative_to(ROOT)}")
    return parser


def main():
    expected_pages = {
        "car-entry.html", "bike-entry.html", "walk-entry.html",
        "car-plate.html", "bike-plate.html", "car-exit.html",
        "bike-exit.html", "walk-exit.html",
    }
    pages = {p.name for p in (ROOT / "web/cameras").glob("*.html")}
    assert pages == expected_pages, f"Camera station page set mismatch: {pages ^ expected_pages}"
    base_ids = {"video", "startCamera", "stopCamera", "qrToken", "status", "result"}
    for path in (ROOT / "web/cameras").glob("*.html"):
        page = parse(path)
        missing = base_ids - set(page.ids)
        assert not missing, f"{path.name} missing IDs: {sorted(missing)}"
        assert "/assets/camera.js" in page.scripts, f"{path.name} is not using shared camera controller"
        assert page.body.get("data-mode") in {"CAR", "BIKE", "WALK"}, path.name
        assert page.body.get("data-action") in {"prepare", "plate", "entry", "exit"}, path.name
        if page.body["data-action"] == "prepare":
            assert {"submitQr", "handoffPanel", "personLabel", "ticketText", "handoffQr"} <= set(page.ids)
        if page.body["data-action"] == "plate":
            assert {"capturePlate", "ocrAttempts", "recognizedPlate", "confirmEntry", "confirmEntryAction"} <= set(page.ids)
    print("PASS: all eight camera station pages are wired to the shared controller")

    index = parse(ROOT / "web/index.html")
    required = {"loginForm", "personCreateForm", "personQr", "visitorForm", "visitorQr",
                "userCreateForm", "branchCounts", "parkingMap", "cameraLinks"}
    assert required <= set(index.ids), f"Dashboard missing IDs: {sorted(required - set(index.ids))}"
    assert "/assets/app.js" in index.scripts
    print("PASS: dashboard modules and credential QR containers are present")

    ET.parse(ROOT / "android-sms-gateway-patch/app/src/main/AndroidManifest.xml")
    assert "SEND_SMS" in (ROOT / "android-sms-gateway-patch/app/src/main/AndroidManifest.xml").read_text()
    print("PASS: Android manifest is valid XML and requests SMS permission")

    sample_env = (ROOT / ".env.example").read_text()
    assert "MITS_SMS_AUTOSEND_ENABLED=0" in sample_env
    print("PASS: automatic SMS dispatch defaults to disabled")

    for test_file in (ROOT / "tests").glob("*.py"):
        ast.parse(test_file.read_text(encoding="utf-8"), filename=str(test_file))
    print("PASS: Python test scripts parse")

if __name__ == "__main__":
    main()
