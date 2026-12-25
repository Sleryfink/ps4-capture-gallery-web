#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the PS4 Capture Gallery Web payload from this checkout.

This script only builds; it does not talk to the console. Run it from a
downloaded/cloned copy of the repository, then install the result with:

    python3 tools/install.py <PS4_IP> --local

The payload SDK is downloaded into .sdk/ on first run (via `make sdk`)
when it is missing. Requires: make, LLVM/LLD and xxd (see docs/build.md).
"""

import hashlib
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # project root (tools/ -> ..)
PAYLOAD = os.path.join(HERE, "payload", "ps4-gallery.elf")
SDK_CLANG = os.path.join(HERE, ".sdk", "ps4-payload-sdk", "bin", "orbis-clang")


def run(command):
    print("+ " + " ".join(command))
    try:
        subprocess.run(command, cwd=HERE, check=True)
    except FileNotFoundError:
        sys.exit(f"ERROR: required command not found: {command[0]}")
    except subprocess.CalledProcessError as e:
        sys.exit(f"ERROR: {' '.join(command)} failed with exit code {e.returncode}")


def main():
    if len(sys.argv) > 1:
        if sys.argv[1] in ("-h", "--help"):
            print(__doc__)
        else:
            sys.exit(f"ERROR: unknown argument {sys.argv[1]} (see --help)")
        return

    if not os.path.isfile(SDK_CLANG):
        print("Payload SDK not found — downloading it (make sdk)…")
        run(["make", "sdk"])

    run(["make", "ps4"])

    if not os.path.isfile(PAYLOAD):
        sys.exit(f"ERROR: build finished but {PAYLOAD} was not created.")
    data = open(PAYLOAD, "rb").read()
    print(f"Built {PAYLOAD}")
    print(f"  {len(data)} bytes, sha256 {hashlib.sha256(data).hexdigest()}")
    print("Install it with: python3 tools/install.py <PS4_IP> --local")


if __name__ == "__main__":
    main()
