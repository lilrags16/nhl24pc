# NHL24 PC on Linux

NHL24 PC runs as a native Linux application. Wine, PowerShell and the Windows launcher are not
required. The Linux package contains the emulator, a Tk launcher, a command-line installer, a clean
portable configuration and the current NHL 24 memory patch. You must supply your own legally dumped
NHL 24 PKG.

Supported game packages:

- CUSA37933 (US) and CUSA37934 (EU)
- base game 01.00
- update 01.60

## Requirements

- x86-64 Linux on an x86-64-v3 CPU (Intel Haswell or AMD Excavator and newer)
- a Vulkan 1.3-capable GPU with current drivers
- 8 GB RAM minimum; 16 GB recommended
- about 40 GB free for the extracted game
- Python 3.8 or newer
- Tk 8.6 for the graphical launcher (`python3-tk` on Debian/Ubuntu, `tk` on Arch)
- CMake 3.26 or newer for source builds with the bundled OpenAL Soft

The emulator build dependencies are the same as upstream shadPS4. Common packages are shown below.

Debian/Ubuntu:

```bash
sudo apt install build-essential clang clang-tools git cmake ninja-build libasound2-dev libpulse-dev \
  libopenal-dev libssl-dev zlib1g-dev libedit-dev libudev-dev libevdev-dev libsdl2-dev libxtst-dev \
  libjack-dev libsndio-dev libvulkan-dev vulkan-validationlayers libpng-dev uuid-dev python3-tk
```

Check `cmake --version` before building. Debian 12 ships CMake 3.25 and Ubuntu 22.04 ships 3.22.
On those systems, install a newer CMake release or build in a newer container.

Fedora:

```bash
sudo dnf install clang git cmake ninja-build alsa-lib-devel pipewire-jack-audio-connection-kit-devel \
  openal-soft-devel openssl-devel libevdev-devel systemd-devel libXext-devel libXcursor-devel \
  libXi-devel libXrandr-devel libXtst-devel vulkan-devel vulkan-validation-layers libpng-devel libuuid-devel \
  python3-tkinter
```

Arch Linux:

```bash
sudo pacman -S base-devel clang git cmake ninja sdl2 libxtst vulkan-validation-layers libpng util-linux python tk
```

## Build

Clone all submodules, configure and build:

```bash
git clone --recursive https://github.com/HajDEO/nhl24pc.git
cd nhl24pc
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build --parallel "$(nproc)"
```

The native executable is `build/nhl24`. No additional patch is required: build the current branch
directly.

## Create a portable Linux package

From the repository root, after building:

```bash
./docs/linux/make-linux-repack.sh
```

The script creates `NHL24-PC-Linux-v<version>.tar.gz` in the current directory using only files from
this repository. To use another binary or output path:

```bash
./docs/linux/make-linux-repack.sh /path/to/nhl24 /path/to/NHL24-PC-Linux.tar.gz
```

Extract the archive somewhere writable. Keep its `nhl24`, Python scripts and `user/` directory
together.

The `shad-core` workflow builds `nhl24-pc-debian-12-x64-...` on Debian 12 with Clang 19 and
CMake 3.31.10. It checks the emulator and bundled libraries against the Debian 12 runtime limits
of `GLIBC_2.36` and `GLIBCXX_3.4.30`. Check `BUILD-INFO.txt` inside the archive for the source
commit and required symbol versions. Older distributions may need a local build.

## AppImage

The workflow also produces `NHL24-PC-v<version>-x86_64.AppImage`. It contains the emulator, Python,
Tk, launchers, configuration template and game patch in one executable file. GPU drivers remain
provided by the host system.

```bash
chmod +x NHL24-PC-v0.9.5-x86_64.AppImage
./NHL24-PC-v0.9.5-x86_64.AppImage
```

The AppImage is read-only, so installed games, saves, settings and logs are kept in
`${XDG_DATA_HOME:-$HOME/.local/share}/nhl24pc`. Put that data on another drive by supplying an
absolute path:

```bash
NHL24_DATA_ROOT=/mnt/games/NHL24-PC ./NHL24-PC-v0.9.5-x86_64.AppImage
```

The same file exposes the command-line installer:

```bash
./NHL24-PC-v0.9.5-x86_64.AppImage install /path/to/base.pkg /path/to/update.pkg
./NHL24-PC-v0.9.5-x86_64.AppImage play
```

To build an AppImage after compiling `build/nhl24`, install `python3-tk`, `curl` and
`desktop-file-utils`, then run:

```bash
./docs/linux/make-linux-appimage.sh build/nhl24
```

The packager downloads pinned linuxdeploy, appimagetool and AppImage runtime releases and verifies
their published SHA-256 hashes. The workflow AppImage uses the same Debian 12 baseline as the
portable archive. The host still needs a compatible Vulkan driver.

## Install and play

Graphical launcher:

```bash
./nhl24-launcher.py
```

Click **Install PKG** and select the base-game PKG. After it finishes, use the same button to install
the 01.60 update. The installer checks the package type and region and extracts updates into the
`game-UPDATE/` overlay. Click **PLAY** to start.

For versions 01.00 and 01.60 the replay fix runs in memory. The emulator checks the title ID
and looks for one matching instruction sequence in executable segments. It skips the change
if the sequence is missing, appears more than once or was already patched. The emulator
recognizes the old stock entries in `user/patches/nhl24.xml` and leaves the file intact.
Other launcher options such as render resolution may still modify the installed executable.

The base and update must have the same title ID, either `CUSA37933` or `CUSA37934`.
Keep the PKGs outside the installation folders. The launcher needs free space for the combined
PKG sizes plus 5 GiB and may need more for compressed files. It stages the new files while
keeping the previous installation. Reinstalling replaces the selected folders, including any
local mods inside them. Keep a separate copy of any changes you want to keep.

During extraction, the Play button shows progress and the Install button becomes **Cancel**.
After an interruption, the next install or launch rolls back an unfinished replacement.
Leave `.nhl24.lock` and any `.nhl24-install-*` folder in place for recovery.

Command-line equivalent:

```bash
./nhl24-linux.py install /path/to/base.pkg
./nhl24-linux.py update /path/to/update.pkg
./nhl24-linux.py play
```

The command-line installer can also install both packages in one operation:

```bash
./nhl24-linux.py install /path/to/base.pkg /path/to/update.pkg
```

Other commands:

- `status` shows the installed version and patch state.
- `settings` opens the text settings menu.
- `remove-update` returns to the base game.
- `desktop` recreates application-menu and desktop shortcuts.
- `desktop --remove-wine` also removes obsolete Wine shortcuts created by older packages.
- `gamepad` lists paired Bluetooth gamepads. Use `gamepad MAC` to connect one or `gamepad --status` to check driver settings without Bluetooth.

The graphical launcher exposes settings implemented by the current source: render resolution,
fullscreen/windowed mode, HDR, VSync, frame limit, FSR, safe readbacks, diagnostics,
controller driver, Russian game text and keyboard bindings.

**PS4 Pro (experimental)** is off by default. It changes how the emulator handles graphics and
memory. If you see rendering problems or crashes, turn it off in the launcher or in `settings`.
The Weak PC preset also switches it off. The first launch after a shader cache change can take longer.

On a display up to 1280×800, first install and the Weak PC preset select 720p and 60 FPS.
This is a frame limit. Actual performance depends on the hardware and the game.
Reinstalling preserves saved launcher preferences. The installer checks the executable and game
metadata before replacing a nonempty `game/` or `game-UPDATE/` directory. If it reports an
incomplete or unknown installation, move that directory aside and keep it until you have verified
the new install.

The portable archive places the game under `game/`, the update under `game-UPDATE/`, and
saves/configuration under `user/`. Those same folders live under the AppImage data directory described
above. The first launch can stutter or remain black for several minutes while shaders compile.

By default, saves are in `user/home/<user ID>/savedata/<title ID>/<slot>/`. When a game
requests a backup, the emulator verifies a staged copy before replacing `sce_backup/` inside
the slot. If `sce_sdmemory/memory.dat` is missing or empty, the emulator can recover it from a
complete backup. It restores a short file only if its contents match the start of that backup.
Restoration can temporarily require space for two copies of the backup. Close the game before
copying the entire title folder to a separate drive.

With pipeline caching enabled, supported drivers can save `user/cache/<title ID>.vkcache`
after warmup and again on normal exit if new pipelines were compiled. The emulator skips
incompatible snapshots and can recompile missing or truncated shaders as needed. Warmup uses
up to four workers. Set `NHLPORT_PIPELINE_THREADS=1` before launch to troubleshoot with one worker.
Close the game normally to finish writing the cache. Updating a ZIP cache may temporarily
require space for a second copy.

Logs are stored in `user/log/`:

- `shad_log.txt` is the emulator log.
- `linux_run.log` captures launcher output.
- `extract.log` and `install-gui.log` cover package installation.

## Diagnosing a crash or stutter

Enable **Diagnostics (detailed log)** before starting a session, reproduce the problem, then
choose **Crash log**. The launcher creates a local ZIP on your desktop or in your home folder.
It includes recent log output, selected settings, and up to 1 MiB each of the frame timing
and thread activity CSVs. The launcher masks common paths, usernames and Bluetooth addresses.
Review the contents before sharing. Nothing is uploaded automatically.

In `user/log/nhl24_diag.log`, look for `memory` events around a slowdown and `gpu failure` for a
failed Vulkan operation. On supported drivers, diagnostic mode also requests a short device
fault description after device loss. The reported heap usage is an allocator estimate on
systems without driver budget reporting. A failure during a wait may originate from earlier
GPU work. Include the game mode, game version and actions just before the failure in your report.
Switch diagnostics off after collecting the logs to reduce overhead.

## Gamepads

USB controllers work without Bluetooth tools. For Bluetooth, pair the pad once in your desktop's
Bluetooth settings. On a DualShock 4, hold **Share + PS** until the light bar flashes rapidly.
The optional **Gamepad** dialog uses the host's BlueZ `bluetoothctl`, including in the AppImage.
Turn on your pad, choose **Refresh**, select it and press **Connect**. Repeat for another pad.

```bash
./nhl24-linux.py gamepad --status          # show driver settings offline
./nhl24-linux.py gamepad                   # list paired gamepads and addresses
./nhl24-linux.py gamepad AA:BB:CC:DD:EE:FF # replace with one listed address
```

For the AppImage, replace `./nhl24-linux.py` with the AppImage filename and path. The connection
command exits with an error if the selected pad is unpaired, unavailable or fails to connect.

Choose **PlayStation controller driver** in the launcher or change it in `settings`:

- **Auto** (default) uses the system driver for a PS4 or PS5 controller family when a matching
  Sony device is bound to `hid-generic`. Connect controllers before starting the game.
- **Native (SDL)** leaves SDL's own driver selection alone.
- **Compatibility (DS4)** uses the system driver for DualShock 4 controllers. Try this if a
  third-party pad connects but ignores input. Motion sensors and light bar control may be unavailable.

These settings affect all pads of the same family in the emulator process. Explicit
`SDL_JOYSTICK_HIDAPI_PS4` and `SDL_JOYSTICK_HIDAPI_PS5` values take precedence.
The launcher restores missing controller bindings in older keyboard-only files when starting a game
or saving keyboard settings. Existing controller mappings are preserved.

## Running from a source checkout

The scripts can be run directly from `docs/linux/`. They discover `build/nhl24` automatically and
seed a clean configuration from `release/user/config.json`:

```bash
./docs/linux/nhl24-launcher.py
```

In this development layout, game data and portable settings are kept beside the executable as
`build/game/`, `build/game-UPDATE/` and `build/user/`. This matches the emulator's executable-relative
lookup. For normal play, the portable archive is recommended.

## Notes

- On Wayland, install XWayland/`xrandr` if automatic display-size detection falls back to 1920x1080.
- A binary built on a newer distribution may require newer glibc/libstdc++ versions. The packaging
  script records both detected symbol-version requirements in `BUILD-INFO.txt` and prints its dynamic
  libraries.
- Do not upload or redistribute game files, PKGs, saves or shader caches.
