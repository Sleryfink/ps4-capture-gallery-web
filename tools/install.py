#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""PS4 Capture Gallery Web — single gallery payload installer.

ONE freestanding .bin payload does everything on port 8880:
  GET /            gallery page (embedded)
  GET /api/list    JSON list of captures (photo + video + thumbnails)
  GET /media?p=    file bytes with HTTP Range (playback + downloads)

Access is restricted to a whitelist:
  /user/av_contents/{photo,video,thumbnails}/NPXS20001/
GET/HEAD only, no writes, no traversal. No WebDAV, no OrbisShell.

This installer only installs a payload; it never builds one. By default
it downloads the newest bin-v* release from GitHub Releases (the .bin is
not tracked in git) and verifies its SHA-256. With --local it installs the
already-built payload/ps4-gallery.bin from this checkout instead — build
that file first with `make bin`.

Usage:
    python3 install.py [PS4_IP] [--local] [--no-launch]
    PS4_IP=192.168.1.106 python3 install.py

Requires on the PS4: jailbreak + GoldHEN loaded, FTP server enabled (2121),
BinLoader enabled (9090). The PC/Mac only runs this installer once.
Safe to re-run.
"""
import ftplib
import hashlib
import io
import json
import os
import re
import socket
import subprocess
import sys
import time
import urllib.request

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # project root (tools/ -> ..)
DEFAULT_REPO = "Sleryfink/ps4-capture-gallery-web"
PAYLOAD = "ps4-gallery.bin"
STOP_PATH = "/data/ps4-gallery/stop"
FTP_PORT = 2121
BINLOADER_PORT = 9090


def ftp_connect(ip):
    f = ftplib.FTP()
    f.connect(ip, FTP_PORT, timeout=30)
    f.login("anonymous", "anonymous")
    return f


def upload(ftp, local, remote):
    data = open(local, "rb").read()
    ftp.storbinary("STOR " + remote, io.BytesIO(data), blocksize=131072)
    size = ftp.size(remote)
    assert size == len(data), f"size mismatch for {remote}: {size} != {len(data)}"
    print(f"  uploaded {remote} ({len(data)} bytes, sha256 {hashlib.sha256(data).hexdigest()[:12]}…)")


def touch_stop_sentinel(ftp):
    """Create the stop sentinel the running payload polls for.
    (Its own /stop handler runs in a forked child whose /data writes
    this host may never see; the file from here is the reliable stop.)"""
    try:
        ftp.storbinary("STOR " + STOP_PATH, io.BytesIO(b"stop\n"), blocksize=4096)
        print(f"  stop sentinel written ({STOP_PATH})")
    except Exception as e:
        print(f"  stop sentinel skipped ({e})")


def stop_gallery(ip):
    # Raw HTTP: urllib's default handling got 403 from the gallery server.
    try:
        s = socket.create_connection((ip, 8880), timeout=5)
        s.sendall(b"GET /stop HTTP/1.1\r\nHost: " + ip.encode() +
                  b"\r\nConnection: close\r\n\r\n")
        s.settimeout(2)
        try:
            s.recv(4096)
        except Exception:
            pass
        s.close()
        time.sleep(1.5)
        print("  previous gallery asked to stop (if it was running)")
    except Exception:
        pass


def send_payload(ip, local):
    data = open(local, "rb").read()
    s = socket.create_connection((ip, BINLOADER_PORT), timeout=30)
    s.sendall(data)
    s.close()
    print(f"  sent {os.path.basename(local)} ({len(data)} bytes) via BinLoader")


def port_open(ip, port):
    s = socket.socket()
    s.settimeout(1.5)
    try:
        s.connect((ip, port))
        return True
    except Exception:
        return False
    finally:
        s.close()


def fetch(url):
    req = urllib.request.Request(url, headers={"User-Agent": "ps4-gallery-installer"})
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read()


def github_slug():
    """owner/repo parsed from the origin remote, or None."""
    try:
        url = subprocess.check_output(
            ["git", "-C", HERE, "remote", "get-url", "origin"],
            text=True, timeout=10, stderr=subprocess.DEVNULL).strip()
    except Exception:
        return None
    m = re.search(r"github\.com[:/]([^/]+)/([^/]+?)(?:\.git)?$", url)
    return f"{m.group(1)}/{m.group(2)}" if m else None


def release_url():
    """Directory URL of the newest bin-v* release assets on GitHub.

    The highest bin-vX.Y.Z tag wins (the API lists by creation date,
    not by version); fail loudly instead of downloading from a dead URL.
    """
    slug = github_slug() or DEFAULT_REPO
    try:
        req = urllib.request.Request(
            f"https://api.github.com/repos/{slug}/releases?per_page=100",
            headers={"User-Agent": "ps4-gallery-installer",
                     "Accept": "application/vnd.github+json"})
        with urllib.request.urlopen(req, timeout=30) as r:
            best = None
            for rel in json.load(r):
                tag = rel.get("tag_name") or ""
                m = re.fullmatch(r"bin-v(\d+)\.(\d+)\.(\d+)", tag)
                if m and (best is None or tuple(map(int, m.groups())) > best[0]):
                    best = (tuple(map(int, m.groups())), tag)
            if best:
                return f"https://github.com/{slug}/releases/download/{best[1]}"
    except Exception as e:
        sys.exit(f"ERROR: cannot list GitHub releases: {e}\n"
                 "Check the internet connection, or build locally with "
                 "`make bin` and re-run with --local.")
    sys.exit("ERROR: no bin-v* release found on GitHub.\n"
             "Publish one first (see docs/build.md), or build locally "
             "with `make bin` and re-run with --local.")


def download_release(base_url, dest):
    elf_url = f"{base_url}/{PAYLOAD}"
    print(f"  downloading {elf_url}")
    try:
        data = fetch(elf_url)
    except Exception as e:
        sys.exit(f"ERROR: cannot download payload from {elf_url}: {e}\n"
                 "Check the internet connection, or build locally with `make bin` "
                 "and re-run with --local.")
    # Verify against the SHA256SUMS.txt published with the release.
    try:
        sums = fetch(f"{base_url}/SHA256SUMS.txt").decode("utf-8", "replace")
    except Exception as e:
        sys.exit(f"ERROR: cannot download SHA256SUMS.txt: {e}\n"
                 "Refusing to install an unverified payload.")
    expected = None
    for line in sums.splitlines():
        parts = line.split()
        if len(parts) >= 2 and os.path.basename(parts[-1].lstrip("*")) == PAYLOAD:
            expected = parts[0].lower()
            break
    if not expected:
        sys.exit(f"ERROR: SHA256SUMS.txt has no entry for {PAYLOAD}. Refusing to install.")
    actual = hashlib.sha256(data).hexdigest()
    if actual != expected:
        sys.exit(f"ERROR: SHA-256 mismatch for {PAYLOAD}\n"
                 f"  expected {expected}\n  got      {actual}\nRefusing to install.")
    print(f"  sha256 verified ({actual[:12]}…)")
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    with open(dest, "wb") as f:
        f.write(data)
    print(f"  saved {dest} ({len(data)} bytes)")


def get_payload(args):
    dest = os.path.join(HERE, "payload", PAYLOAD)
    if args.local:
        if not os.path.isfile(dest):
            sys.exit(f"ERROR: local payload not found: {dest}\n"
                     "Build it first with `make bin`, then re-run with --local.")
        print(f"Payload: {dest} (local build)")
        return dest
    print("Payload: downloading the newest bin-v* GitHub Release…")
    download_release(release_url(), dest)
    return dest


class Args:
    def __init__(self):
        self.ip = os.environ.get("PS4_IP", "192.168.1.106")
        self.local = False
        self.no_launch = False


def parse_args(argv):
    args = Args()
    i = 0
    while i < len(argv):
        a = argv[i]
        if a in ("-h", "--help"):
            print(__doc__)
            sys.exit(0)
        elif a == "--no-launch":
            args.no_launch = True
        elif a == "--local":
            args.local = True
        elif a.startswith("--"):
            sys.exit(f"ERROR: unknown option {a} (see --help)")
        else:
            args.ip = a
        i += 1
    return args


def main():
    args = parse_args(sys.argv[1:])
    ip = args.ip
    print(f"PS4 Capture Gallery Web (single gallery payload) installer → {ip}")
    payload_path = get_payload(args)

    print("[1/3] FTP upload…")
    ftp = ftp_connect(ip)
    upload(ftp, payload_path, f"/data/payloads/{PAYLOAD}")
    # Page is embedded in the payload; also drop a copy for reference/debugging.
    upload(ftp, os.path.join(HERE, "webroot", "index.html"), "/data/websrv/index.html")
    print("[2/3] Stop sentinel…")
    touch_stop_sentinel(ftp)
    ftp.quit()

    if args.no_launch:
        print("Skipping launch (--no-launch). Send payload/ps4-gallery.bin to "
              "BinLoader (port 9090) any time, or use the installer app.")
        return

    print("[3/3] Launching…")
    stop_gallery(ip)
    send_payload(ip, payload_path)
    time.sleep(2)

    for label, port in (("gallery (page + list + video)", 8880), ("FTP", 2121)):
        print(f"  port {port} ({label}): {'OPEN' if port_open(ip, port) else 'CLOSED'}")
    print()
    print(f"Done. Open: http://{ip}:8880/")
    print("Tap a tile to view or download; use the check icon to select several files.")
    if not port_open(ip, 8880):
        print("Port 8880 closed: check GoldHEN BinLoader is on, then re-run.")
        sys.exit(1)


if __name__ == "__main__":
    main()
