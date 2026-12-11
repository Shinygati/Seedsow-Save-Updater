# Seedsow Save Injector

A Switch 2 homebrew (NRO) that installs and updates the **Seedsow Lullaby** exploit save for the Artemis launcher. It writes the launcher files directly into an existing game save and pulls the latest Lua modules over the internet, so there's no copying files by hand.

The app has two tools on its main menu.

### Update Save

Scans your consoles for a Seedsow Lullaby save (Demo `010042d022aea000` or Full `0100ee5021c9e000`), lets you pick a profile, then:

1. Loads the Lua modules from the latest `rushinz/seedsow-semi-untethered` GitLab release's standalone ZIP, or from the on-SD cache when it matches that release's commit.
2. Downloads `seedsow_save.zip` from the latest `alula/switch-artemis-launcher` release and extracts all nine launcher files.
3. Writes everything into the selected save and commits it.

Downloaded modules are cached under `sdmc:/switch/seedsow-save-updater/cache/<commit>`, with the current commit recorded in `last_commit.txt`. The next run skips the download entirely when the save is already on the latest commit.

All files are written flat to the save root (`save:/`) — no subfolders. `inject.lua` loads `core.lua` / `exploita.lua` and prefers the updated `*2.lua` variants (`core2.lua`, `exploita2.lua`, `inject2.lua`) when they're present.

### Update kaiHEN

Fetches the latest `ouncebrew/kaihen` release, verifies its published SHA-256, and extracts it to the SD card — optionally keeping your existing `hbmenu.nro`.

## Interface

Full-screen framebuffer UI: a progress screen that ticks through each step (cache/download, fetch, write and commit), a profile picker with a Demo / Full Game badge per profile, an overwrite confirmation (A installs, B goes back), and a success or failure screen that reports whether anything was written. Text is drawn from an embedded DejaVu Sans font (`source/gui_font.h`), so no extra libraries are needed. If the framebuffer can't be created, it falls back to the text console.

## Usage

Place `seedsow-save-injector.nro` in `sdmc:/switch/` and launch it from a Switch 2 homebrew environment with permission to open the game save. Internet access is required, and the game should be closed while its save is changed.

The app overwrites files in the selected profile's existing save — **make a backup first.** A failed write is reported and no commit is requested, though interruption mid-write has not been tested on hardware.

After a successful installation, the app records its version and SHA-256 hash in a readable JSON file under `sdmc:/switch/seedsow-save-updater/installed/`. kaiHEN has one record; each Seedsow profile has a separate record for its Demo or Full Game save. When a newly downloaded installation has the same version and hash as the recorded installation, the app asks for confirmation before overwriting it. Installations made before this tracking was introduced have no record and are not prompted on their next update.

### HTTP proxy

To route all downloads through an HTTP proxy, create `sdmc:/switch/seedsow-save-updater/config.ini`:

```ini
proxy=http://192.168.1.20:3128
```

## Building

With devkitPro and libounce installed, set `DEVKITPRO` and `DEVKITA64`, add `devkitA64/bin` and `msys2/usr/bin` to `PATH`, then run `make clean && make` in this directory (`clean` regenerates the NACP with the new version).

## Credits

- **[alula/switch-artemis-launcher](https://github.com/alula/switch-artemis-launcher)** — the Artemis launcher and the `common/` + `seedsow_save/` exploit files this installer deploys.
- **[rushinz/seedsow-semi-untethered](https://gitlab.com/rushinz/seedsow-semi-untethered)** — the Seedsow semi-untethered Lua modules fetched and kept up to date.
- **[Malev0/seedsow-fs-kaihen](https://github.com/Malev0/seedsow-fs-kaihen)** — the console-only update flow this installer's logic is based on.
- **[ouncebrew/kaihen](https://github.com/ouncebrew/kaihen)** — kaiHEN, updated by the second menu tool.
- **[devkitPro](https://devkitpro.org/)**, libnx and libounce — toolchain and Switch libraries.
- UI font: **DejaVu Sans** (Bitstream Vera derivative), embedded in `source/gui_font.h`.
