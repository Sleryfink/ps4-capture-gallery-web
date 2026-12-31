#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the PS4 Capture Gallery Web payload (.bin) from this checkout.

This script only builds; it does not talk to the console. Run it from a
downloaded/cloned copy of the repository, then install the result with:

    python3 tools/install.py <PS4_IP> --local

The supported payload is the freestanding .bin (make bin): no payload
SDK download is needed, only a working clang/lld/objcopy toolchain
(see docs/build.md). The legacy SDK PIE ELF build remains available
with --elf (needs `make sdk` first) for older firmware / host tests.

Usage:
    python3 build.py            # payload/ps4-gallery.bin  (supported)
    python3 build.py --elf      # payload/ps4-gallery.elf  (legacy)
"""

import hashlib
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # project root (tools/ -> ..)
BIN_PAYLOAD = os.path.join(HERE, "payload", "ps4-gallery.bin")
ELF_PAYLOAD = os.path.join(HERE, "payload", "ps4-gallery.elf")
SDK_CLANG = os.path.join(HERE, ".sdk", "ps4-payload-sdk", "bin", "orbis-clang")


def run(command):
    print("+ " + " ".join(command))
    try:
        subprocess.run(command, cwd=HERE, check=True)
    except FileNotFoundError:
        sys.exit(f"ERROR: required command not found: {command[0]}")
    except subprocess.CalledProcessError as e:
        sys.exit(f"ERROR: {' '.join(command)} failed with exit code {e.returncode}")


def report(path):
    if not os.path.isfile(path):
        sys.exit(f"ERROR: build finished but {path} was not created.")
    data = open(path, "rb").read()
    print(f"Built {path}")
    print(f"  {len(data)} bytes, sha256 {hashlib.sha256(data).hexdigest()}")
    print("Install it with: python3 tools/install.py <PS4_IP> --local")


def main():
    args = sys.argv[1:]
    legacy_elf = False
    for a in args:
        if a in ("-h", "--help"):
            print(__doc__)
            return
        elif a == "--elf":
            legacy_elf = True
        else:
            sys.exit(f"ERROR: unknown argument {a} (see --help)")

    if legacy_elf:
        if not os.path.isfile(SDK_CLANG):
            print("Payload SDK not found — downloading it (make sdk)…")
            run(["make", "sdk"])
        run(["make", "ps4"])
        report(ELF_PAYLOAD)
    else:
        run(["make", "bin"])
        report(BIN_PAYLOAD)


if __name__ == "__main__":
    main()
