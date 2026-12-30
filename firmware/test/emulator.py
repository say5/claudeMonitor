#!/usr/bin/env python3
"""Run the `shots` build in Espressif's QEMU: check tracking, render screens.

  test/emulator.py QEMU_BINARY MERGED_IMAGE OUTPUT_PNG      (needs pillow)
"""
import json
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

from PIL import Image

QEMU, IMAGE, OUTPUT = sys.argv[1:]
NOW = 1798650000  # 2026-12-30 17:00 UTC


class Device:
    def __init__(self, flash):
        self.p = subprocess.Popen(
            [QEMU, "-nographic", "-machine", "esp32", "-drive", f"file={flash},if=mtd,format=raw",
             "-serial", "stdio", "-monitor", "none"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.timer = threading.Timer(80, self.p.kill)
        self.timer.start()
        self.wait(rb"ready, heap")
        self.send({"now": NOW, "tz": "UTC0"})
        time.sleep(0.2)

    def close(self):
        self.timer.cancel()
        self.p.kill()
        self.p.wait()

    def wait(self, pattern):
        for line in self.p.stdout:
            if b"Guru" in line or b"abort()" in line:
                raise AssertionError(f"crash: {line}")
            m = re.search(pattern, line)
            if m:
                return m
        raise AssertionError(f"emulator ended while waiting for {pattern}")

    def raw(self, text):
        data = text.encode() + b"\n"
        for i in range(0, len(data), 64):  # the emulated UART has a small FIFO
            self.p.stdin.write(data[i:i + 64])
            self.p.stdin.flush()
            time.sleep(0.012)

    def send(self, obj):
        self.raw(json.dumps(obj, separators=(",", ":")))

    def session(self, n, name, state, text="", host="", model="", ctx=None, cost=None):
        key = f"{n:08x}"
        self.send(dict(key=key, name=name, state=state, text=text, host=host))
        if model:
            self.send(dict(key=key, model=model, ctx=ctx, cost=cost, limits={}))

    def limits(self, account, five, week):
        self.send(dict(key="ffffffff", model="", ctx=None, cost=None, account=account,
                       limits={"five_hour": five, "seven_day": week}))

    def state(self):
        self.raw("!state")
        return json.loads(self.wait(rb"#state (.*)")[1])

    def shot(self, view=None):
        self.send({"now": NOW, "tz": "UTC0"})  # keeps the display online
        self.raw("!setup" if view is None else f"!view{view}")
        if view is not None:
            self.raw("!shot")
        rows = {}
        while len(rows) < 240:
            m = self.wait(rb"#(\d{3}) ([0-9a-f]{480})")
            rows[int(m[1])] = bytes.fromhex(m[2].decode())
        rgb = b"".join(bytes(((c >> 5) * 255 // 7, (c >> 2 & 7) * 255 // 7, (c & 3) * 85))
                       for y in range(240) for c in rows[y])
        return Image.frombytes("RGB", (240, 240), rgb)


def eq(got, want, what):
    if got != want:
        raise AssertionError(f"{what}: got {got}, want {want}")


def test_tracking(flash, shots):
    d = Device(flash)
    try:
        d.session(1, "a", "d")
        eq(d.state()["today"][0], 0, "an idle session is not counted")
        d.session(1, "renamed", "w", "Thinking")
        d.session(2, "b", "w", "Edit x")
        d.session(2, "b", "n", "Run: ls")
        d.session(2, "b", "n")  # generic notification keeps the text
        s = d.state()
        eq([(x["name"], x["state"], x["text"]) for x in s["s"]],
           [("b", "n", "Run: ls"), ("a", "w", "Thinking")], "order, first name, text")
        eq((s["today"][0], s["today"][2]), (2, 1), "today")
        d.raw("!hold")
        d.session(2, "b", "n")
        eq(d.state()["s"][0]["dismissed"], True, "stays dismissed")
        d.session(2, "b", "n", "Run: rm x")
        eq(d.state()["s"][0]["dismissed"], False, "a new question alerts again")
        d.session(2, "b", "d")
        eq(d.state()["s"][1]["text"], "", "done clears the text")
        d.session(9, "ghost", "end")
        d.send(dict(key="000000aa", model="M", ctx=1, cost=1, limits={}))
        d.session(2, "b", "end")
        eq(len(d.state()["s"]), 1, "ended and unknown sessions")
        for bad in ({}, {"key": "1"}, {"key": "00000001", "state": "zz"}, {"key": 5, "state": "w"},
                    {"key": "00000001", "limits": {"five_hour": "x"}}):
            d.send(bad)
        d.raw("not json")
        d.raw("x" * 3000)
        d.limits("work", [62.4, NOW + 7200], [91, NOW + 250000])
        d.limits("old", [50, NOW - 5], [10, NOW + 9999])
        s = d.state()
        eq(s["a"], {"work": [62, 91], "old": [-1, 10]}, "limits, expired window")
        for i in range(4):
            d.limits(f"acc{i}", [i, 0], [i, 0])
        eq(len(d.state()["a"]), 4, "account slots")
        for i in range(20):
            d.session(100 + i, f"s{i}", "d" if i < 5 else "w")
        s = d.state()
        eq(len(s["s"]), 16, "session slots")
        eq([x for x in s["s"] if x["state"] == "d"], [], "finished sessions make room first")
        work = s["today"][1]
        time.sleep(2.5)
        after = d.state()["today"][1]
        assert 16 <= after - work <= 80, f"work time grew by {after - work}"
        d.send({"forget": "acc0"})
        eq(len(d.state()["a"]), 3, "forget an account")
        eq((d.state()["brightness"], d.state()["next"]), (100, 1), "day, next screen")
        d.send({"settings": {"rotate": 0, "from": 16, "to": 18, "level": 20}})  # it is 17:00
        d.send({"settings": {"level": 0}})  # invalid, ignored
        time.sleep(0.3)
        eq(d.state()["brightness"], 20, "dimmed at night")
        d.session(500, "x", "n", "Run: ls")
        time.sleep(0.3)
        eq(d.state()["brightness"], 100, "an alert lights the screen")
        d.raw("!save")
        saved = d.state()["today"]
    finally:
        d.close()
    d = Device(flash)
    try:
        s = d.state()
        eq((s["today"][0], s["today"][2], len(s["a"]), len(s.get("s") or [])),
           (saved[0], saved[2], 3, 0), "totals and limits survive a restart")
        time.sleep(0.3)
        eq(d.state()["brightness"], 20, "settings survive a restart")
    finally:
        d.close()
    print("tracking: ok")


FORECAST = {
    "current": {"temperature_2m": -3.6, "weather_code": 73, "wind_speed_10m": 14.2},
    "daily": {"time": ["2026-12-30", "2026-12-31", "2027-01-01", "2027-01-02"],
              "weather_code": [73, 2, 61, 95], "temperature_2m_max": [-1.2, 3.4, 12.6, 8],
              "temperature_2m_min": [-11.5, -2, 4.1, 0], "precipitation_probability_max": [90, 5, 100, 60]}}


def test_screens(flash, shots):
    d = Device(flash)
    try:
        shots["empty"] = d.shot(0)
        shots["no usage"] = d.shot(1)
        d.session(1, "webshop-api", "w", "Run the integration test suite", "", "Opus 5.6", 71, 1.84)
        d.session(2, "claudeMonitor", "w", "Edit main.cpp", "", "Opus 5.6", 34, 9.2)
        d.session(3, "docs-site", "d", "", "", "Haiku 5.5", 12, 0.07)
        d.limits("work", [62, NOW + 7200], [91, NOW + 250000])
        shots["list"], shots["usage"], shots["today"] = d.shot(0), d.shot(1), d.shot(2)
        shots["clock"], shots["session"] = d.shot(3), d.shot(6)
        shots["setup"] = d.shot()
        d.session(4, "infra", "n", "Run: git push origin feature/checkout-redesign --force-with-lease")
        shots["alert"] = d.shot(0)
    finally:
        d.close()


def test_more_screens(flash, shots):
    d = Device(flash)
    try:
        shots["no city"] = d.shot(4)
        d.raw("!weather " + json.dumps(FORECAST, separators=(",", ":")))
        shots["weather"] = d.shot(4)
        FORECAST["current"].update(temperature_2m=28, weather_code=0)
        d.raw("!weather " + json.dumps(FORECAST, separators=(",", ":")))
        shots["weather sunny"] = d.shot(4)
        for i, a in enumerate(("work", "personal", "client-acme", "side")):
            d.limits(a, [25 * i + 20, NOW + 3600 * i], [100 - 30 * i, NOW + 90000 * (i + 1)])
        shots["accounts"] = d.shot(1)
        for i in range(8):
            d.session(i + 1, "project-number-00000", "w", "W" * 90, "laptop-12345"[:12 - i % 2],
                      "M" * 20, 100, 999999.99)
        shots["full"], shots["full session"] = d.shot(0), d.shot(6)
    finally:
        d.close()


def main():
    shots, errors = {}, []
    with tempfile.TemporaryDirectory() as tmp:
        def run(test):
            flash = Path(tmp) / test.__name__
            shutil.copy(IMAGE, flash)
            with open(flash, "r+b") as f:
                f.truncate(4 << 20)
            try:
                test(flash, shots)
            except Exception as e:
                errors.append(f"{test.__name__}: {e}")
        threads = [threading.Thread(target=run, args=(t,))
                   for t in (test_tracking, test_screens, test_more_screens)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
    sheet = Image.new("RGB", (5 * 250, (len(shots) + 4) // 5 * 250), (90, 90, 90))
    for i, image in enumerate(shots.values()):
        sheet.paste(image, (5 + i % 5 * 250, 5 + i // 5 * 250))
    if shots:
        sheet.save(OUTPUT)
    print("screens:", ", ".join(shots))
    if errors:
        sys.exit("\n".join(errors))


if __name__ == "__main__":
    main()
