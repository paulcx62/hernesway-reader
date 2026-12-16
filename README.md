# Hernesway Reader

**Unofficial. Not affiliated with Xteink or CrossPoint.**

Hernesway Reader is a community fork of [CrossPoint Reader](https://github.com/crosspoint-reader/crosspoint-reader)
that adds a reader for *Hernesway* interactive books (`.hwb`) on the **Xteink X4 Pro**. Everything else is
CrossPoint, and the rest of this README is CrossPoint's own. Please take Hernesway issues here, not to the
CrossPoint project. To install or update Hernesway, see [Install and updates](#install-and-updates) below.
Contact: [hello@hernesway.uk](mailto:hello@hernesway.uk) · [hernesway.uk](https://hernesway.uk)

### What it adds

- `.hwb` books open from **Browse Files** like any other book. The story is played by
  [Hernesway Core](lib/HerneswayCore/), a small C++17 player that reads the book in place from the SD card.
- **Reading:** Next and Prev turn screens. A single option ("Read on") is one press of Next. With two or more
  options, Next highlights and moves the highlight, Prev moves it back, and a long press, Confirm or a second
  tap takes it.
- **Turning back** re-reads only, as far as the first page after your last real choice.
- **End of the day:** each night closes with a quiet "End of Day" screen before the next morning.
- **Readings:** a book can hold several readings. With two or more, opening the book lists them; End of Book
  offers "Begin a new reading". Saves live in `/hernesway/readings/<book-id>/` on the SD card. A damaged save
  is kept as `.old` and never deleted; a save that can't be read for another reason is left in place.
- **Cover:** the cover inside the book shows on Home once the book has been opened. A book without one uses an
  image beside it with the same name (`<name>.jpg`), or `cover.jpg`.
- **The Land:** a map in the menu once the story has shown you one. A map that can be zoomed opens a quarter
  at full size with a tap (Next and Prev move round the quarters; tap or Back shows it whole).
- **Pack and Lexicon:** Pack lists what the explorer carries, with coin in words only. Less familiar words have a
  dotted underline the first time they appear; tapping one shows its definition, and the Lexicon lists the words met.
- **Menu, Journal, sleep screen and "Last time…":** Home or Back opens a Hernesway menu (Continue reading,
  Journal, Pack, The Land and Lexicon when there is something to show, Readings, Settings, Library); the device sleeps on a Hernesway screen with the Day and place; after
  8 hours away a short recap from the journal comes first. In a development build, an empty file
  `/hernesway/always-recap` shows the recap on every opening of a reading past its first page.

### What it needs

- An Xteink X4 Pro with the Hernesway firmware: the release file `hernesway-<version>-x4pro.bin` (see
  [Install and updates](#install-and-updates)), or a build of `x4pro-gh_release` or the `x4pro` development env.
  Other devices are untested.
- A Hernesway book file. **Books are not in this repository and are not covered by its licence.** Books are
  signed: every build opens books signed with the Hernesway production keys. The development build
  (`x4pro`) also opens books signed with the development key.

### Install and updates

- **Install:** download `hernesway-<version>-x4pro.bin` from this repository's
  [Releases](https://github.com/paulcx62/hernesway-reader/releases), connect the X4 Pro over USB-C, go to
  https://crosspointreader.com/#flash-tools, choose the Xteink X4Pro, click "Custom .bin" and upload the file.
  Then copy the book (`.hwb`, from [hernesway.uk](https://hernesway.uk)) onto the SD card.
- **Version:** the main Settings screen shows "Hernesway <version>" at the top, as does the start-up screen.
  Settings → System → About shows it with the CrossPoint base it is built on.
- **Check for Updates** (Settings → System, needs Wi-Fi) looks only at Hernesway's own releases here (asset
  `hernesway-<version>-x4pro.bin`, tag `v<version>`), never at upstream CrossPoint, whose firmware would replace
  Hernesway.
- **Going back to CrossPoint:** flash an official CrossPoint release with the same web installer, or copy
  CrossPoint's X4 Pro `.bin` to the SD card and choose it in Settings → System → SD Card Firmware Update (this is
  also the way back on a USB-locked unit). Readings stay on the SD card.
- **Not supported:** LCP-protected store books, which need an official CrossPoint release build.
- **Releases** are built by GitHub Actions (`.github/workflows/release.yml`) from the release tag, with
  `LICENSE` and `SHA256SUMS` attached. The CI `firmware-x4pro-DEV-ONLY.bin` artifact is a development build.

### Build and flash

```sh
git clone --recursive https://github.com/paulcx62/hernesway-reader
cd hernesway-reader
pio run -e x4pro              # development build
pio run -e x4pro -t upload    # flash over USB
pio run -e x4pro-gh_release   # release build: production-signed books only
pio run -e x4pro-gh_release -t upload
```

Back up your device's flash before writing any firmware (see [Install firmware](#install-firmware) below).

### Licences

- The CrossPoint code and the Hernesway additions are MIT ([LICENSE](LICENSE)); Hernesway Core is MIT,
  copyright Paul A. Chappell ([lib/HerneswayCore/LICENSE](lib/HerneswayCore/LICENSE)).
- As with CrossPoint, the combined firmware binary is GPLv3 because it includes wolfSSL. The source for any
  Hernesway binary is this repository at the matching commit. See [licenses/README.md](licenses/README.md).
- **Hernesway books (`.hwb` files) and their text are copyright Paul A. Chappell, all rights reserved.**

---

# CrossPoint Reader

[![Fund contributors](https://img.shields.io/badge/%F0%9F%91%91_Fund_contributors-royalty.dev-BB953A?style=for-the-badge&labelColor=1a1a1a)](https://app.royalty.dev/crosspoint-reader/crosspoint-reader)

CrossPoint is open-source e-reader firmware - community-built, fully hackable, free forever. It's maintained by a growing community of developers and readers who believe your device should do what you want - not what a manufacturer decided for you.

### Now running on:

- **ESP32C3-based** Xteink X4 and X3.
- **ESP32S3-based** Xteink X4Pro and X4Classic, Seeed reTerminal Sticky, M5PaperMono, Metalio E-Ink 4, EEGOREAD A4, Boox Picco and the Waveshare ESP32-S3-ePaper-3.97 dev board.
- **ESP32C61-based** OnePage Reader

Check [our Devices page](https://crosspointreader.com/devices) for the full list.

![CrossPoint Reader running on Xteink device](./docs/images/cover.jpg)

> If you're planning to buy an Xteink device, consider purchasing an **X3/X4 Developer Edition** through https://crosspointreader.com. CrossPoint receives a small share of each sale, helping fund development costs.

## What can CrossPoint do?

- **Reader engine**: EPUB 2/3 rendering with embedded-style option, image handling, hyphenation, kerning, adaptive table layouts, native CJK ruby annotations, chapter navigation, footnotes, bookmarks, dictionary lookups ([StarDict](docs/dictionary.md)), go-to-percent, auto page turn, orientation control, focus reading, KOReader progress sync and more.

- **Various formats**: native handling for `.epub`, `.xtc/.xtch`, `.txt`, and `.bmp`.

- **Touch reading**: follow EPUB links and look up words in the dictionary on touch-enabled devices.

- **Highlights and clippings**: highlight text in EPUBs and save excerpts as clippings. Use the reader menu on button devices, or hold a word and drag the selection handles on touch devices. Look up selected words or phrases in the dictionary. Enable Sync Clippings to sync saved excerpts through a compatible CrossPoint Sync server. See [Clippings and Highlights](USER_GUIDE.md#53-clippings-and-highlights).

- **Screenshots.**

- **Custom fonts**: install your favorite fonts on the SD card.

- **Tilt page turn (X3 and Sticky)**.

- **Bluetooth page turners**: pair a remote under Settings → Connectivity → Bluetooth Page Turner. Map short and long presses to page turns, chapter navigation, the reader menu, or clipping selection.

- **USB Drive mode (X4Pro)**: access the SD card as USB mass storage.

- **Library workflow**: indexed title/author search, recently-added and alphabetical views, multilingual grouping, folder browser, recent books, and SD-cache management.

- **Wireless workflows**:
  
  - File transfer web UI
  - EPUB Optimizer
  - Web settings UI/API (edit many device settings from browser)
  - WebSocket fast uploads
  - WebDAV handler
  - AP mode (hotspot) and STA mode (join existing Wi-Fi), both with QR helpers
  - Calibre wireless connect flow
  - OPDS browser with saved servers (up to 8), search, pagination, and direct download; hold Back for one second and release in a catalog to return to the main menu
  - OTA update checks and installs from GitHub releases

- **Customization**: night mode, multiple themes (Classic, Lyra, Lyra Extended, RoundedRaff), sleep screen modes including transparent overlays, front/side button remapping, status bar controls, power-button behavior, refresh cadence, and more.

- **Localization**: 34 UI languages and counting, including CJK font fallback and RTL support.

- **SD card plugins**: install plugins for book catalogs, downloads, and tools in the device's web interface. Enable Plugins under Settings → Connectivity to show them on Home. On-device plugins use existing firmware screens and operations. JavaScript runs in a browser on your phone or computer, and its page must stay open while it works. Plugins follow [CrossPoint's reading-focused scope](SCOPE.md#out-of-scope). See the [plugin guide](docs/sd-plugins.md).

### Coming soon:

- More themes.

- Much more! stay tuned.

---

## USB-locked devices (Xteink Unlocker)

Some Xteink units purchased from third-party stores (e.g. AliExpress) ship with USB flashing locked from the factory.
If your device is locked, you will need to use the **Xteink Unlocker** tool available at
https://crosspointreader.com/#unlock-tool before you can flash CrossPoint.

**You do not need this tool if you bought your device directly from xteink.com.** Those units are not locked.

**Not sure if your device is locked?** Power it on, connect the USB-C cable, and try flashing via the web flasher first (see
[Install firmware](#install-firmware) below). If the browser's serial device picker does not show your device, try a different
USB port or browser before assuming the device is locked. Only reach for the unlocker if the device still doesn't appear.

> ### ⚠️ WARNING: READ THIS BEFORE USING THE UNLOCKER ⚠️
> 
> **The only officially supported firmwares in the unlock tool are CrossPoint and CrossInk.**
> 
> Flashing any other firmware on a USB-locked device may **permanently brick the device** or leave it **permanently
> stuck on that firmware with no recovery path**. Once USB flashing is re-locked, your only way back is via OTA, and if
> the firmware you flashed doesn't support OTA, **there is no way out**.

## Install firmware

### Web installer (recommended)

1. Connect your device to your computer via USB-C and wake/unlock the device
2. Go to https://crosspointreader.com/#flash-tools, select your device (X3, X4, Xteink X4Pro, Seeed reTerminal Sticky, or M5PaperMono), and choose an official CrossPoint release.

### Web installer (specific version)

1. Connect your device to your computer via USB-C and wake/unlock the device
2. Download the firmware file for your device from [Releases](https://github.com/crosspoint-reader/crosspoint-reader/releases), or compile yourself.
3. Go to https://crosspointreader.com/#flash-tools, select your device, click "Custom .bin" and upload the firmware file.

### Revert to Official Firmware

To revert to the official firmware, you can also flash the latest official firmware using https://crosspointreader.com/#flash-tools.

### Command line

1. Install [`esptool`](https://github.com/espressif/esptool):

```bash
pip install esptool
```

2. Download the firmware file for your device from the [releases page](https://github.com/crosspoint-reader/crosspoint-reader/releases).
3. Connect your device via USB-C.
4. Find the device port. On Linux, run `dmesg` after connecting. On macOS:

```bash
log stream --predicate 'subsystem == "com.apple.iokit"' --info
```

5. Flash an X3 or X4:

```bash
esptool.py --chip esp32c3 --port /dev/ttyACM0 --baud 921600 write_flash 0x10000 /path/to/firmware.bin
```

   Flash an Xteink X4Pro, Seeed reTerminal Sticky, or M5PaperMono:

```bash
esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 921600 write_flash 0x10000 /path/to/firmware.bin
```

### Manual

See [Development quick start](#development-quick-start) below.

---

## Custom SD-card fonts

On devices with external RAM enabled in CrossPoint, copy `.ttf`, `.otf`, or `.ttc` files to the SD card and select them as reader fonts. Put one file in `/fonts/` or `/.fonts/`, or put one family's files in a subfolder. See the [SD card font guide](./docs/sd-card-fonts.md) for the folder layout and styles.

On other devices, convert the font to `.cpfont` first. `.cpfont` files also work on devices with external RAM enabled and have better performance. No firmware reflash is needed to add fonts.

To make `.cpfont` files:

1. Go to https://crosspointreader.com/fonts and open the "SD-card font builder" form.
2. Upload up to four styles (regular, bold, italic, bold-italic), set the family name, point sizes, and Unicode range.
3. Download the generated `.cpfont` files.
4. Copy them to your SD card under `/fonts/YourFont/` (or `/.fonts/YourFont/` to hide the folder).
5. Select the font on the device from the font settings.

Conversion runs the firmware repo's `lib/EpdFont/scripts/fontconvert_sdcard.py` script unmodified, so output matches a local host build.

---

## Documentation

- [User Guide](./USER_GUIDE.md)
- [Web server usage](./docs/webserver.md)
- [Web server endpoints](./docs/webserver-endpoints.md)
- [Project scope](./SCOPE.md)
- [Contributing docs](./docs/contributing/README.md)
- [Touch and UI development](./docs/contributing/touch-and-ui.md) - how to build new screens on the FreeInkUI activity bases (UiListActivity and friends), plus build envs for the non-Xteink touch devices

---

## Development quick start

### Prerequisites

- [pioarduino PlatformIO Core](https://github.com/pioarduino/platformio-core) or [VS Code + pioarduino IDE](https://github.com/pioarduino/pioarduino-vscode-ide)
- Python 3.8+
- `clang-format` 21
- USB-C cable supporting data transfer

### Setup

```bash
git clone --recursive https://github.com/crosspoint-reader/crosspoint-reader
cd crosspoint-reader

# if cloned without --recursive:
git submodule update --init --recursive
```

### Nix/NixOS

Nix/NixOS users can enter the development shell with either `nix develop` (flakes) or `nix-shell`:

```bash
nix develop -f nix
# or
nix-shell nix
```

To flash a connected ESP32-C3 device, enable PlatformIO's udev rules in your NixOS configuration:

```nix
services.udev.packages = with pkgs; [ platformio-core.udev ];
```

After rebuilding the system configuration, reconnect the device or reload udev rules.

### Build / flash / monitor

```bash
pio run --target upload
```

### Contributor pre-PR checks

```bash
./bin/clang-format-fix
pio check -e default
pio run -e default
```

### Debugging

After flashing the new features, it’s recommended to capture detailed logs from the serial port.

First, make sure all required Python packages are installed:

```python
python3 -m pip install pyserial colorama matplotlib
```

After that run the script:

```sh
# For Linux
# This was tested on Debian and should work on most Linux systems.
python3 scripts/debugging_monitor.py

# For macOS
python3 scripts/debugging_monitor.py /dev/cu.usbmodem2101
```

Minor adjustments may be required for Windows.

---

## Internals

CrossPoint Reader is pretty aggressive about caching data down to the SD card to minimise RAM usage. The ESP32-C3 only has ~380KB of usable RAM, so we have to be careful. A lot of the decisions made in the design of the firmware were based on this constraint.

### Data caching

The first time chapters of a book are loaded, they are cached to the SD card. Subsequent loads are served from the
cache. This cache directory exists at `.crosspoint` on the SD card. The structure is as follows:

```text
.crosspoint/
├── epub_<hash>_<size>_<mtime>/ # one directory per book path and source identity
│   ├── progress.bin     # reading position (chapter, page, etc.)
│   ├── cover.bmp        # generated cover image
│   ├── book.bin         # metadata: title, author, spine, TOC
│   ├── css_rules.cache  # parsed CSS rule cache
│   ├── img_*            # rendered image cache files
│   └── sections/        # per-chapter layout cache
│       ├── 0.bin
│       ├── 1.bin
│       └── ...
├── settings.json        # device settings
├── state.json           # resume/runtime state
└── recent.json          # recent books list
```

CrossPoint 2.0.0 stores bookmarks and clippings outside the book cache, so they stay available after an upgrade. The first time CrossPoint uses a book after upgrading, it moves its older `epub_<hash>` cache to the new size-and-date key and keeps the reading position. Chapter layout is rebuilt once. Replacing a book outside CrossPoint selects a new cache when the file size or modification time changes.

To remove old caches, use **Clear Reading Cache** in reader settings. This clears all saved reading positions, but keeps bookmarks and clippings. Do not delete `/.crosspoint` to clear the cache. That folder also holds bookmarks, clippings, and device settings.

For more details on the internal file structures, see the [file formats document](./docs/file-formats.md).

---

## Contributing

Contributions are welcome. If you're new to the codebase, start with the [contributing docs](./docs/contributing/README.md). For things to work on, check the [ideas discussion board](https://github.com/crosspoint-reader/crosspoint-reader/discussions/categories/ideas) — leave a comment before starting so we don't duplicate effort.

Everyone here is a volunteer, so please be respectful and patient. For governance and community expectations, see [GOVERNANCE.md](./GOVERNANCE.md).

---

## Community forks

One of the best things about open source is that anyone can take the code in a different direction. If you need something outside CrossPoint's [scope](./SCOPE.md), check out the community forks:

- [CrossInk](https://github.com/uxjulia/CrossInk) — UX focused with minimal reading stats and broader customizations for the reading experience.

- [papyrix-reader](https://github.com/bigbag/papyrix-reader) — Adds FB2 and MD format support. Actively maintained with Arabic script support. Custom themes.

- [inx](https://github.com/obijuankenobiii/inx) — Completely reimagines the user interface with tabbed navigation.

- [Witch(hunt) Reader](https://github.com/jpirnay/witchhunt-reader) — More faithful CSS styling and background work for slightly snappier interaction. Weather information panel. Markdown support.

**Note:** Many of these features will make their way into CrossPoint over time. Each project chooses its own priorities and tradeoffs.

Want to build your own device? Be sure to check out the [Silkscreen](https://silkscreenreader.com) project or [OnePage Reader](https://github.com/MoveCall/onepage-reader).

---

CrossPoint Reader is **not affiliated with Xteink or any device manufacturer**.
