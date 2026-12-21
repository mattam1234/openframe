#!/usr/bin/env python3
"""
nextion_usb_update.py — put a .tft on a Nextion shell panel over the ESP's USB cable.

For first-time setup without WiFi (and as a fallback when the web UI's "Update panel"
isn't reachable). The file is streamed to the device's serial console, staged on
LittleFS, and the device then flashes the panel itself — the same path as the web
upload. The display must already be configured (type "nextion_shell") and connected.

    python tools/nextion_usb_update.py path/to/openframe_shell.tft --display nx --port COM3

Needs pyserial (`pip install pyserial`; PlatformIO's Python already has it).
"""

import argparse
import json
import os
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("pyserial is required: pip install pyserial")


def open_port(port, baud):
    s = serial.Serial()
    s.port = port
    s.baudrate = baud
    s.timeout = 0.2
    s.dtr = False  # don't reset the board on open (auto-reset circuits)
    s.rts = False
    s.open()
    return s


def wait_reply(s, timeout, show_log=False):
    """Next '@panel ...' line (without the prefix), or None on timeout."""
    end = time.time() + timeout
    while time.time() < end:
        raw = s.readline()
        if not raw:
            continue
        line = raw.decode("utf-8", "replace").strip()
        if line.startswith("@panel "):
            return line[len("@panel "):]
        if show_log and line:
            print("  device:", line)
    return None


def main():
    ap = argparse.ArgumentParser(description="Update a Nextion shell panel over USB")
    ap.add_argument("tft", help=".tft file (Nextion Editor → TFT file output)")
    ap.add_argument("--display", required=True, help="display id in the device's display config")
    ap.add_argument("--port", required=True, help="serial port, e.g. COM3 or /dev/ttyUSB0")
    ap.add_argument("--baud", type=int, default=115200, help="console baud rate (default 115200)")
    a = ap.parse_args()

    data = open(a.tft, "rb").read()
    if len(data) < 0x40:
        sys.exit("%s is too small to be a .tft" % a.tft)
    print("%s: %d bytes → display '%s' via %s" % (os.path.basename(a.tft), len(data), a.display, a.port))

    s = open_port(a.port, a.baud)
    time.sleep(0.3)
    s.reset_input_buffer()
    s.write(("\npanel-update %s %d\n" % (a.display, len(data))).encode())

    r = wait_reply(s, 5)
    if r is None:
        sys.exit("no answer from the device (is OpenFrame running, and the console enabled?)")
    if not r.startswith("ready "):
        sys.exit("device refused: " + r)
    chunk = int(r.split()[1])

    sent = 0
    t0 = time.time()
    while sent < len(data):
        block = data[sent:sent + chunk]
        s.write(block)
        r = wait_reply(s, 10)
        if r is None or not r.startswith("ack "):
            sys.exit("\ntransfer failed at %d bytes: %s" % (sent, r or "timeout"))
        sent = int(r.split()[1])
        rate = sent / max(time.time() - t0, 0.001) / 1024
        print("  sending %3d%%  (%d KB/s)" % (sent * 100 // len(data), rate), end="\r")
    print()

    r = wait_reply(s, 5)
    if r != "started":
        sys.exit("device could not start the panel update: %s" % (r or "timeout"))
    print("device is updating the panel…")

    last = ""
    deadline = time.time() + 15 * 60
    while time.time() < deadline:
        time.sleep(1.5)
        s.write(("panel-status %s\n" % a.display).encode())
        r = wait_reply(s, 3)
        if not r or not r.startswith("status "):
            continue
        st = json.loads(r[len("status "):])
        msg = "  %-10s %3d%%  %s" % (st.get("state"), st.get("progress", 0), st.get("message", ""))
        if msg != last:
            print(msg.ljust(70), end="\r")
            last = msg
        if st.get("state") == "done":
            print("\npanel updated.")
            return 0
        if st.get("state") == "error":
            print()
            sys.exit("panel update failed: %s" % st.get("message"))
    sys.exit("\ntimed out waiting for the panel update")


if __name__ == "__main__":
    sys.exit(main())
