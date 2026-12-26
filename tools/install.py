#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""PS4 Capture Gallery Web — single gallery payload installer.

ONE custom PIE ELF payload does everything on port 8880:
  GET /            gallery page (embedded)
  GET /api/list    JSON list of captures (photo + video + thumbnails)
  GET /media?p=    file bytes with HTTP Range (playback + downloads)

Access is restricted to a whitelist:
  /user/av_contents/{photo,video,thumbnails}/NPXS20001/
GET/HEAD only, no writes, no traversal. No WebDAV, no OrbisShell.

This installer only installs a payload; it never builds one. By default
it downloads the newest elf-v* release from GitHub Releases (the ELF is
not tracked in git) and verifies its SHA-256. With --local it installs the
already-built payload/ps4-gallery.elf from this checkout instead — build
that file first with tools/build.py (or make ps4).

Usage:
    python3 install.py [PS4_IP] [--local] [--no-launch]
    PS4_IP=192.168.1.106 python3 install.py

Requires on the PS4: jailbreak + GoldHEN loaded, FTP server enabled (2121),
BinLoader enabled (9090). The PC/Mac only runs this installer once.
Safe to re-run. Upgrading from the WebDAV edition removes its AutoRun entry.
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
PAYLOAD = "ps4-gallery.elf"
AUTORUN_LINE = f"/user/data/payloads/{PAYLOAD} = 1"
# Legacy three-payload / WebDAV AutoRun entries removed on install.
LEGACY = ("ps4-orbisshell.elf", "ps4-gallery.bin", "webdav-server-ps4.elf")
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


def ensure_autorun(ftp):
    buf = []
    try:
        ftp.retrbinary("RETR /data/GoldHEN/payloads.ini", buf.append)
        text = b"".join(buf).decode("utf-8", "replace")
    except Exception:
        text = "[AutoRun]\n"
    lines = text.splitlines()
    lines = [l for l in lines if not any(n in l for n in LEGACY)]
    if not any(l.strip() == "[AutoRun]" for l in lines):
        lines.insert(0, "[AutoRun]")
    if not any(l.strip() == AUTORUN_LINE for l in lines):
        lines.append(AUTORUN_LINE)
        print(f"  + AutoRun {AUTORUN_LINE}")
    out = "\n".join(lines).rstrip("\n") + "\n"
    ftp.storbinary("STOR /data/GoldHEN/payloads.ini", io.BytesIO(out.encode()), blocksize=65536)
    print("  payloads.ini updated")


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
        print("  previous WebDAV stopped (if it was running)")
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
    """Directory URL of the newest elf-v* release assets on GitHub.

    The highest elf-vX.Y.Z tag wins (the API lists by creation date,
    not by version). There is no bare "elf" release to fall back to;
    fail loudly instead of downloading from a dead URL.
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
                m = re.fullmatch(r"elf-v(\d+)\.(\d+)\.(\d+)", tag)
                if m and (best is None or tuple(map(int, m.groups())) > best[0]):
                    best = (tuple(map(int, m.groups())), tag)
            if best:
                return f"https://github.com/{slug}/releases/download/{best[1]}"
    except Exception as e:
        sys.exit(f"ERROR: cannot list GitHub releases: {e}\n"
                 "Check the internet connection, or build locally with "
                 "tools/build.py and re-run with --local.")
    sys.exit("ERROR: no elf-v* release found on GitHub.\n"
             "Publish one first (see docs/build.md), or build locally "
             "with tools/build.py and re-run with --local.")


def download_release(base_url, dest):
    elf_url = f"{base_url}/{PAYLOAD}"
    print(f"  downloading {elf_url}")
    try:
        data = fetch(elf_url)
    except Exception as e:
        sys.exit(f"ERROR: cannot download payload from {elf_url}: {e}\n"
                 "Check the internet connection, or build locally with tools/build.py "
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
                     "Build it first with `python3 tools/build.py`, then re-run with --local.")
        print(f"Payload: {dest} (local build)")
        return dest
    print("Payload: downloading the newest elf-v* GitHub Release…")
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
    print("[2/3] AutoRun…")
    ensure_autorun(ftp)
    ftp.quit()

    if args.no_launch:
        print("Skipping launch (--no-launch). Payload will start on next GoldHEN load.")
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
