#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Remove PS4 Capture Gallery Web (single gallery payload) from the console.

Removes its AutoRun entry and payload file. Other AutoRun entries are
preserved. The server stops on reboot / next GoldHEN load.

Usage:
    python3 uninstall.py [PS4_IP]
"""
import ftplib
import io
import os
import sys

NAME = "ps4-gallery.elf"


def main():
    ip = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("PS4_IP", "192.168.1.106")
    ftp = ftplib.FTP()
    ftp.connect(ip, 2121, timeout=30)
    ftp.login("anonymous", "anonymous")
    buf = []
    try:
        ftp.retrbinary("RETR /data/GoldHEN/payloads.ini", buf.append)
        lines = [l for l in b"".join(buf).decode("utf-8", "replace").splitlines()
                 if NAME not in l]
        out = "\n".join(lines).rstrip("\n") + "\n"
        ftp.storbinary("STOR /data/GoldHEN/payloads.ini", io.BytesIO(out.encode()), blocksize=65536)
        print("AutoRun entry removed")
    except Exception as e:
        print(f"payloads.ini: {e}")
    try:
        ftp.delete(f"/data/payloads/{NAME}")
        print(f"deleted /data/payloads/{NAME}")
    except Exception as e:
        print(f"delete: {e}")
    ftp.quit()
    print("Done. Reboot/reload GoldHEN to fully unload the gallery payload.")


if __name__ == "__main__":
    main()
