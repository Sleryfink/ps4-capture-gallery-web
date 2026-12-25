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

The payload ELF is distributed via GitHub Releases, not tracked in git.
Resolution order:
  1. --elf PATH                      explicit local file
  2. payload/ps4-gallery.elf         local build (make ps4)
  3. latest GitHub Release asset     downloaded and SHA-256 verified
     (--latest forces a re-download even if a local build exists)

Usage:
    python3 install.py [PS4_IP] [--elf PATH] [--latest]
                       [--repo OWNER/REPO | --release-url URL]
                       [--no-launch]
    PS4_IP=192.168.1.106 python3 install.py

Requires on the PS4: jailbreak + GoldHEN loaded, FTP server enabled (2121),
BinLoader enabled (9090). The PC/Mac only runs this installer once.
Safe to re-run. Upgrading from the WebDAV edition removes its AutoRun entry.
"""
import ftplib
import hashlib
import io
import os
import re
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # project root (tools/ -> ..)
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


def stop_webdav(ip):
    # Raw HTTP: urllib's default handling got 403 from the WebDAV server.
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
            text=True, timeout=10).strip()
    except Exception:
        return None
    m = re.search(r"github\.com[:/]([^/]+)/([^/]+?)(?:\.git)?$", url)
    return f"{m.group(1)}/{m.group(2)}" if m else None


def release_base_url(args):
    """Directory URL holding the release assets (ps4-gallery.elf, SHA256SUMS.txt)."""
    if args.release_url:
        return args.release_url.rstrip("/")
    env = os.environ.get("PS4_GALLERY_RELEASE_URL")
    if env:
        return env.rstrip("/")
    slug = args.repo or github_slug()
    if slug:
        return f"https://github.com/{slug}/releases/latest/download"
    return None


def download_release(base_url, dest):
    elf_url = f"{base_url}/{PAYLOAD}"
    print(f"  downloading {elf_url}")
    try:
        data = fetch(elf_url)
    except Exception as e:
        sys.exit(f"ERROR: cannot download payload from {elf_url}: {e}\n"
                 "Build it locally with `make ps4` or pass --elf PATH.")
    # Verify against the SHA256SUMS.txt published with the release.
    try:
        sums = fetch(f"{base_url}/SHA256SUMS.txt").decode("utf-8", "replace")
        expected = None
        for line in sums.splitlines():
            parts = line.split()
            if len(parts) >= 2 and os.path.basename(parts[-1].lstrip("*")) == PAYLOAD:
                expected = parts[0].lower()
        if expected:
            actual = hashlib.sha256(data).hexdigest()
            if actual != expected:
                sys.exit(f"ERROR: SHA-256 mismatch for {PAYLOAD}\n"
                         f"  expected {expected}\n  got      {actual}\nRefusing to install.")
            print(f"  sha256 verified ({actual[:12]}…)")
        else:
            print(f"  WARNING: no checksum for {PAYLOAD} in the release SHA256SUMS.txt")
    except SystemExit:
        raise
    except Exception as e:
        print(f"  WARNING: could not fetch SHA256SUMS.txt ({e}); continuing unverified")
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    with open(dest, "wb") as f:
        f.write(data)
    print(f"  saved {dest} ({len(data)} bytes)")


def resolve_payload(args):
    if args.elf:
        path = os.path.abspath(args.elf)
        if not os.path.isfile(path):
            sys.exit(f"ERROR: --elf file not found: {args.elf}")
        print(f"Payload: {path} (--elf)")
        return path
    local = os.path.join(HERE, "payload", PAYLOAD)
    if os.path.isfile(local) and not args.latest:
        print(f"Payload: {local} (local build; use --latest to re-download the release)")
        return local
    base = release_base_url(args)
    if not base:
        sys.exit("ERROR: no local payload and no release URL known.\n"
                 "Pass --repo OWNER/REPO or --release-url URL, or build locally: make ps4")
    print("Payload: downloading the latest GitHub Release…")
    download_release(base, local)
    return local


class Args:
    def __init__(self):
        self.ip = os.environ.get("PS4_IP", "192.168.1.106")
        self.elf = None
        self.repo = None
        self.release_url = None
        self.latest = False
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
        elif a == "--latest":
            args.latest = True
        elif a.startswith("--elf="):
            args.elf = a.split("=", 1)[1]
        elif a == "--elf" and i + 1 < len(argv):
            i += 1; args.elf = argv[i]
        elif a.startswith("--repo="):
            args.repo = a.split("=", 1)[1]
        elif a == "--repo" and i + 1 < len(argv):
            i += 1; args.repo = argv[i]
        elif a.startswith("--release-url="):
            args.release_url = a.split("=", 1)[1]
        elif a == "--release-url" and i + 1 < len(argv):
            i += 1; args.release_url = argv[i]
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
    payload_path = resolve_payload(args)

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
    stop_webdav(ip)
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
