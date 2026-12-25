# PS4 Capture Gallery Web

A lightweight web gallery for screenshots and video clips from a jailbroken PS4. A single custom PIE ELF payload runs in the background while you play and serves the gallery directly from the console.

Open it from a phone or computer on the same local network:

```text
http://<IP_OF_YOUR_PS4>:8880/
```

![Gallery home page: day-by-day timeline and grid of captures](docs/screenshots/gallery-timeline.jpg)

## Contents

- [Features](#features)
- [Screenshots](#screenshots)
- [Requirements](#requirements)
- [Installation](#installation)
  - [Option 1. Automatic installation](#option-1-automatic-installation)
  - [Option 2. Manual installation](#option-2-manual-installation)
  - [Uninstall](#uninstall)
- [How it works](#how-it-works)
- [Building from source](#building-from-source)
- [Repository structure](#repository-structure)
- [Troubleshooting](#troubleshooting)
- [Known limitations](#known-limitations)
- [License and trademarks](#license-and-trademarks)

## Features

- All screenshots and clips from Capture Gallery are available in a phone or computer browser.
- A convenient day-by-day timeline with a dense grid of captures.
- Game titles are shown next to every capture, including games that have already been deleted from the console.
- Search by file name and date, with filters by capture type and game.
- Full-screen photo and video viewing with navigation arrows and a download button for the current capture.
- Videos play and seek directly in the browser.
- Multiple captures can be selected with the check button or a long press and downloaded one after another with their original files preserved.
- The interface language follows your browser settings: Russian for Russian browsers, English for other language settings.
- A notification with the gallery address appears on the console screen at startup.
- Launching the payload again from the GoldHEN menu updates the already running gallery.

## Screenshots

| Day-by-day gallery | Screenshot viewer |
|---|---|
| ![Gallery home page](docs/screenshots/gallery-timeline.jpg) | ![Screenshot viewer](docs/screenshots/photo-view.jpg) |
| **Clip viewer** | **Multiple file selection** |
| ![Video clip viewer](docs/screenshots/video-view.jpg) | ![Multiple capture selection mode](docs/screenshots/multi-select.jpg) |

All screenshots were taken from a real console and its captures.

## Requirements

- A jailbroken PS4 with GoldHEN loaded;
- FTP server (port `2121`) and BinLoader (port `9090`) enabled in GoldHEN;
- A phone or computer on the same local network as the console.

## Installation

Choose one of the two options. Both lead to the same result: the payload on the console, auto-loading through GoldHEN, and a working gallery on port `8880`.

### Option 1. Automatic installation

The installer uploads the payload, sets up auto-loading, and starts the gallery right away. You need a computer with Python 3 and a clone of this repository. The current `ps4-gallery.elf` is published as GitHub Release assets: the installer downloads it from there and verifies its SHA-256 against `SHA256SUMS.txt` from the same release. A locally built payload (`make ps4`) takes priority when present; `--latest` forces a fresh release download, and `--elf PATH` selects a specific file:

```bash
git clone <REPOSITORY_URL> ps4-capture-gallery-web
cd ps4-capture-gallery-web
python3 tools/install.py 192.168.1.106
```

Replace `192.168.1.106` with your console's IP address (Settings → Network → View Connection Status). The installer:

1. Finds a local payload or downloads the current one from the GitHub Release, then uploads it over FTP to `/data/payloads/`;
2. Adds it to AutoRun in `/data/GoldHEN/payloads.ini`, preserving existing entries;
3. Stops the previous gallery on port `8880`, if it is running;
4. Sends the payload through BinLoader on port `9090`;
5. Checks that port `8880` is open.

After installation, open:

```text
http://192.168.1.106:8880/
```

From this point on, a computer is no longer needed: the gallery runs on the PS4 itself and starts automatically every time GoldHEN loads.

### Option 2. Manual installation

Every step is done by hand over FTP and the GoldHEN interface. You need an FTP client and the `ps4-gallery.elf` file downloaded from the latest release (`<REPOSITORY_URL>/releases/latest/download/ps4-gallery.elf`). Adding a payload to AutoRun with the Square button is available in GoldHEN 2.4b18.10 and later:

1. Load GoldHEN on the console and find its IP address on your network.
2. Connect to the console FTP server (port `2121`) with any FTP client.
3. Upload `ps4-gallery.elf` to `/data/payloads/`.
4. On the console, open **GoldHEN → Utilities → PayLoader LaunchPad**.
5. Highlight `ps4-gallery.elf` in the list and press **Square (□)** — the payload is added to the AutoRun queue. GoldHEN writes the line `/user/data/payloads/ps4-gallery.elf = 1` into the `[AutoRun]` section of `/data/GoldHEN/payloads.ini` itself. Pressing Square again removes the selected payload from the queue.
6. Open **AutoRun queue** in the same PayLoader and make sure `ps4-gallery.elf` is listed there and enabled.
7. Start the gallery right now by pressing **Cross (×)** on `ps4-gallery.elf` in the LaunchPad, or simply reload GoldHEN — once it is in AutoRun, the payload starts on its own at every load. It can also be launched from a computer through BinLoader:

   ```bash
   nc <PS4_IP> 9090 < ps4-gallery.elf
   ```

8. Wait for the console notification `Gallery started: http://<PS4_IP>:8880/` and open that address in a phone or computer browser.

The gallery page is already embedded in the ELF; a separate HTML file on the console is not required.

### Uninstall

```bash
python3 tools/uninstall.py 192.168.1.106
```

The script removes the gallery from AutoRun and deletes the ELF from the console. Other AutoRun entries are left untouched.

## How it works

A single PIE ELF payload runs in the background while you play and serves the gallery directly from the console. The gallery page is embedded in the binary and served from memory; photo and video captures are read from the native Capture Gallery folders together with thumbnails generated by the console itself. Access is limited to a whitelist inside `/user/av_contents/`; the server supports only `GET` and `HEAD` and performs no writes.

For details — server architecture, API, security model, and engineering notes from development: [docs/architecture.md](docs/architecture.md).

## Building from source

The current binary is published as GitHub Release assets in [GitHub Releases](<REPOSITORY_URL>/releases) together with `SHA256SUMS.txt`; the installer downloads and verifies it automatically. This repository contains sources only. To rebuild from source: `make sdk`, `make page`, then `make ps4` (packages and commands differ between macOS and Linux).

The full build guide for macOS and Linux, Makefile targets, release publishing, and the host test: [docs/build.md](docs/build.md).

## Repository structure

```text
.
├── src/
│   ├── main.c              # payload server, API, whitelist, Range
│   └── gallery_page.h      # generated page (make page)
├── webroot/
│   └── index.html          # gallery page source
├── tools/
│   ├── install.py          # installation over FTP + BinLoader
│   ├── uninstall.py        # removal from the console
│   └── demo_fixtures.py    # local demo data for tests
├── mockups/                # early interface mockups
├── docs/
│   ├── architecture.md     # architecture, API, security
│   ├── build.md            # building from source
│   └── screenshots/        # screenshots for the README
├── Makefile
├── LICENSE                 # GNU GPL v3
└── README.md
```

## Troubleshooting

- If the page does not open, first make sure GoldHEN is loaded and FTP `2121` and BinLoader `9090` are enabled.
- If port `8880` is held by an old build with no `/stop` endpoint, reload GoldHEN or the console and run the installer again.
- If you changed the page after installing, remember to run `make page` and rebuild the ELF: the console serves the version embedded in the binary.
- To diagnose crashes, watch the GoldHEN klog on port `3232` during a test load.

## Known limitations

- The interface runs over plain HTTP on the local network; HTTPS is not supported.
- There is no authentication — any device on the local network can open the gallery.
- Game titles come from `.dat` sidecars; when a sidecar carries no title, the game code is shown.
- Batch downloads arrive as separate files, not as an archive. The browser may ask for permission to perform multiple downloads.
- Original videos can be large (tens and hundreds of megabytes), so batch downloads depend on local network speed and on the browser.

## License and trademarks

This project is distributed under the GNU General Public License version 3 (GPL-3.0). The full license text is in the [LICENSE](LICENSE) file.

PlayStation and PS4 are trademarks of Sony Interactive Entertainment. This project is not affiliated with Sony and is not officially supported by it.
