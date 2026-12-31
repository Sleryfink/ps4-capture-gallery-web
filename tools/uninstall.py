#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Remove PS4 Capture Gallery Web (the .bin gallery payload) from the console.

Stops a running gallery via its stop sentinel file, removes its AutoRun
entries (current .bin and legacy .elf) and payload files. Other AutoRun
entries are preserved.

Usage:
    python3 uninstall.py [PS4_IP]
"""
import ftplib
import io
import os
import sys

NAMES = ("ps4-gallery.bin", "ps4-gallery.elf")


def main():
    ip = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("PS4_IP", "192.168.1.106")
    ftp = ftplib.FTP()
    ftp.connect(ip, 2121, timeout=30)
    ftp.login("anonymous", "anonymous")

    # Ask a running gallery to stop: its accept loop polls this file.
    try:
        ftp.storbinary("STOR /data/ps4-gallery/stop", io.BytesIO(b"stop\n"), blocksize=4096)
        print("stop sentinel written (running gallery will exit)")
    except Exception as e:
        print(f"stop sentinel: {e}")

    buf = []
    try:
        ftp.retrbinary("RETR /data/GoldHEN/payloads.ini", buf.append)
        lines = [l for l in b"".join(buf).decode("utf-8", "replace").splitlines()
                 if not any(name in l for name in NAMES)]
        out = "\n".join(lines).rstrip("\n") + "\n"
        ftp.storbinary("STOR /data/GoldHEN/payloads.ini", io.BytesIO(out.encode()), blocksize=65536)
        print("AutoRun entries removed")
    except Exception as e:
        print(f"payloads.ini: {e}")

    for name in NAMES:
        try:
            ftp.delete(f"/data/payloads/{name}")
            print(f"deleted /data/payloads/{name}")
        except Exception as e:
            print(f"delete {name}: {e}")
    ftp.quit()
    print("Done. Reboot/reload GoldHEN to fully unload the gallery payload.")


if __name__ == "__main__":
    main()
