#!/usr/bin/env python3
"""
webui_update.py — replace a running device's web UI (data/www) over HTTP, without
reflashing the filesystem image (which would also wipe config, pages and images).

Uploads every file under data/www (index.html.gz last, so the old UI keeps working
until the new assets are in place), then deletes files the new build no longer has.

    python tools/webui_update.py 192.168.1.50 [--token TOKEN] [--www data/www]
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import time
import urllib.parse
import urllib.request


def req(base, method, path, data=None, token=None, timeout=60, tries=8):
    """One HTTP request; retried, since a busy device occasionally drops one."""
    for attempt in range(tries):
        try:
            return _req(base, method, path, data, token, timeout)
        except Exception:
            if attempt == tries - 1:
                raise
            # e.g. a browser still has the file open (it can't be replaced then)
            time.sleep(min(2.0 * (attempt + 1), 8.0))


def _req(base, method, path, data=None, token=None, timeout=60):
    if data is not None and shutil.which("curl"):
        # The device's upload handler drops some urllib uploads of larger files
        # (connection closed without a reply) that curl gets through reliably.
        cmd = ["curl", "-sS", "-f", "-m", str(timeout), "-X", method,
               "-H", "Content-Type: application/octet-stream", "--data-binary", "@-"]
        if token:
            cmd += ["-H", "Authorization: Bearer " + token]
        r = subprocess.run(cmd + [base + path], input=data, capture_output=True)
        if r.returncode:
            raise RuntimeError("upload failed: " + r.stderr.decode(errors="replace").strip())
        return r.stdout
    r = urllib.request.Request(base + path, data=data, method=method)
    if token:
        r.add_header("Authorization", "Bearer " + token)
    if data is not None:
        r.add_header("Content-Type", "application/octet-stream")
    with urllib.request.urlopen(r, timeout=timeout) as resp:
        return resp.read()


def remote_files(base, token, d="/www"):
    """All files below d on the device (via /api/fs/list)."""
    out = []
    listing = None
    for _ in range(5):   # a busy device occasionally sends a garbled reply
        try:
            listing = json.loads(req(base, "GET", "/api/fs/list?path=" + urllib.parse.quote(d), token=token))
            break
        except ValueError:
            time.sleep(1.0)
    if listing is None:
        raise RuntimeError("could not list " + d)
    for e in listing.get("entries", []):
        name = e.get("name", "")
        p = name if name.startswith("/") else d.rstrip("/") + "/" + name
        if e.get("isDir") or e.get("dir") or e.get("type") == "dir":
            out += remote_files(base, token, p)
        else:
            out.append(p)
    return out


def main():
    ap = argparse.ArgumentParser(description="Update a device's web UI over HTTP")
    ap.add_argument("host", help="device IP or hostname")
    ap.add_argument("--token", help="API token, if one is set")
    ap.add_argument("--www", default=os.path.join(os.path.dirname(__file__), "..", "data", "www"))
    a = ap.parse_args()
    base = "http://" + a.host

    local = {}
    for root, _, files in os.walk(a.www):
        for f in files:
            full = os.path.join(root, f)
            rel = os.path.relpath(full, a.www).replace(os.sep, "/")
            local["/www/" + rel] = full
    if "/www/index.html.gz" not in local and "/www/index.html" not in local:
        sys.exit("no index.html(.gz) in %s — build the frontend first" % a.www)

    order = sorted(local, key=lambda p: (p.startswith("/www/index.html"), p))
    for i, p in enumerate(order, 1):
        data = open(local[p], "rb").read()
        req(base, "POST", "/api/www?path=" + urllib.parse.quote(p), data=data, token=a.token)
        print("  [%d/%d] %s (%d bytes)" % (i, len(order), p, len(data)))

    try:
        remote = remote_files(base, a.token)
    except Exception as e:   # low-memory device: listing can fail; stale files only cost flash
        print("web UI updated: %d files (stale files not removed: %s)" % (len(order), e))
        return 0
    stale = [p for p in remote if p not in local and not p.endswith(".tmp")]
    for p in stale:
        req(base, "DELETE", "/api/www?path=" + urllib.parse.quote(p), token=a.token)
        print("  removed", p)
    print("web UI updated: %d files, %d stale removed" % (len(order), len(stale)))


if __name__ == "__main__":
    sys.exit(main())
