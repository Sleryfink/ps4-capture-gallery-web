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
  - [Recommended: install the PKG app](#recommended-install-the-pkg-app)
  - [Alternative: install from a computer or manually](#alternative-install-from-a-computer-or-manually)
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
- an internet connection on the console (used by the PKG installer app to download the payload);
- FTP server (port `2121`) — only if you copy the PKG to the console over FTP instead of USB;
- A phone or computer on the same local network as the console.

## Installation

### Recommended: install the PKG app

Everything after installing the PKG happens on the console itself — no computer or PS4 IP address needed.

1. On a computer, download [`SLER00001-ps4-gallery-web-installer.pkg`](https://github.com/Sleryfink/ps4-capture-gallery-web/releases/latest/download/SLER00001-ps4-gallery-web-installer.pkg) from the latest GitHub Release.
2. Copy it to the PS4 (`/data/pkg/` over FTP, port `2121`, or USB) and install it with the Package Installer.
3. Open **PS4 Capture Gallery Web Installer** from the home screen and press **Install**. The app checks the latest release on GitHub, downloads `ps4-gallery.elf`, verifies its SHA-256, installs it to `/data/payloads/`, adds it to GoldHEN AutoRun and starts the gallery. The console needs an internet connection for this step.
4. Open `http://<YOUR_PS4_IP>:8880/` in a phone or computer browser (the app also shows the gallery address with your console's LAN IP).

To update later, just open the app again — it detects a newer release and offers **Update**. To remove the gallery, choose **Delete** in the app and confirm: it stops the gallery, removes the AutoRun entry and deletes the ELF. The app itself stays installed, so you can reinstall any time.

<details>
<summary>Alternative: install from a computer (Python) or manually</summary>

**From a computer (Python 3):**

```bash
git clone https://github.com/Sleryfink/ps4-capture-gallery-web ps4-capture-gallery-web
cd ps4-capture-gallery-web
python3 tools/install.py 192.168.1.106
```

Use your PS4's IP address instead of the example above. The installer downloads the latest release, verifies its SHA-256, uploads it to the console, adds it to AutoRun, and starts the gallery. `--local` installs `payload/ps4-gallery.elf` built from this checkout (build it first with `python3 tools/build.py`); `--no-launch` installs without starting it immediately.

**Manually (FTP client):** upload [`ps4-gallery.elf` from the latest release](https://github.com/Sleryfink/ps4-capture-gallery-web/releases/latest/download/ps4-gallery.elf) to `/data/payloads/` over FTP (port `2121`), then on the PS4 open **GoldHEN → Utilities → PayLoader LaunchPad**, highlight `ps4-gallery.elf`, press **Square (□)** to add it to AutoRun and **Cross (×)** to start it now (or reload GoldHEN). The Square-button AutoRun flow requires GoldHEN 2.4b18.10 or later. GoldHEN adds `/user/data/payloads/ps4-gallery.elf = 1` to the `[AutoRun]` section of `/data/GoldHEN/payloads.ini`; pressing Square again removes it. You can also launch it from a computer with `nc <PS4_IP> 9090 < ps4-gallery.elf`.

**Uninstall from a computer:**

```bash
python3 tools/uninstall.py 192.168.1.106
```

This removes the AutoRun entry and the ELF. Other AutoRun entries stay untouched.

</details>

## How it works

A single PIE ELF payload runs in the background while you play and serves the gallery directly from the console. The gallery page is embedded in the binary and served from memory; photo and video captures are read from the native Capture Gallery folders together with thumbnails generated by the console itself. Access is limited to a whitelist inside `/user/av_contents/`; the server supports only `GET` and `HEAD` and performs no writes.

For details — server architecture, API, security model, and engineering notes from development: [docs/architecture.md](docs/architecture.md).

## Building from source

The current binary is published as GitHub Release assets in [GitHub Releases](https://github.com/Sleryfink/ps4-capture-gallery-web/releases) together with `SHA256SUMS.txt`; the installer downloads and verifies it automatically. This repository contains sources only. To build from this checkout, run `python3 tools/build.py` (it downloads the SDK when needed, then installs with `install.py --local`); the underlying `make sdk` / `make page` / `make ps4` targets are documented in the build guide below.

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
│   ├── build.py            # build the payload from this checkout
│   ├── install.py          # installation over FTP + BinLoader
│   ├── uninstall.py        # removal from the console
│   └── demo_fixtures.py    # local demo data for tests
├── pkg/                    # PKG installer app (OpenOrbis, SLER00001)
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

Created and maintained by **[Sleryfink](https://github.com/Sleryfink)**.

This project is distributed under the GNU General Public License version 3 (GPL-3.0). The full license text is in the [LICENSE](LICENSE) file.

PlayStation and PS4 are trademarks of Sony Interactive Entertainment. This project is not affiliated with Sony and is not officially supported by it.
