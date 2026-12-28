# Supernova Shell (win11wm)

A desktop shell for Linux. It comes in two builds that share
the same C++/OpenGL shell code:

- **`win11wm`** — an X11 compositing window manager. It runs on top of any X11
  display and manages all X11 clients.
- **`win11wm-wl`** — a native Wayland compositor built on wlroots 0.18. It can
  run nested, headless, or directly on DRM/KMS + libinput.

Both builds include the shell: wallpaper, desktop icons, taskbar, Start menu,
Control Centre, notifications, widgets, lock screen and login screen. Companion
apps are built from the vendored [Mayonnaise](mayonnaise/) toolkit: Supernova
Settings, File Explorer, Widget Gallery, Lockscreen Studio, Lockscreen Sidebar
and Notify Test.

![Supernova Shell desktop](docs/screenshot.png)

## Features

- Taskbar, Start menu, pinned apps and tray clock.
- Desktop icons from the Desktop folder, marquee selection, drag and drop, and
  multi-delete with confirmation.
- Floating desktop widgets (clock, calendar, battery, weather, music) and the
  Widget Gallery app.
- Control Centre for network, volume, brightness, power and other quick
  toggles.
- Lock screen and login screen with PAM authentication, keyboard navigation,
  multi-user selection and power controls.
- Lockscreen Studio / Sidebar for lock screen wallpaper, clock and widgets.
- Freedesktop notification service with iOS-style banners.
- Native Wayland clients (xdg-shell) and X11 clients through the X11 build.

## Build

### Dependencies

The build uses CMake, a C++17 compiler (C++20 for companion apps), pkg-config,
and these pkg-config modules:

| Purpose | pkg-config modules |
| --- | --- |
| X11 shell | `x11`, `xcomposite`, `xdamage`, `xfixes`, `xrender`, `epoxy`, `freetype2`, `fontconfig`, `zlib` |
| Wayland shell | `wlroots-0.18`, `wayland-server`, `wayland-client`, `xkbcommon`, `egl`, `glesv2` |
| Companion apps | `gio-2.0`, `gio-unix-2.0` |
| Optional | `pam` (lock/login authentication), `dbus-1` (notifications, sleep watcher), `cairo` + `librsvg-2.0` (vector icons) |

On Arch Linux the packages are:

```bash
sudo pacman -S --needed base-devel cmake pkg-config libx11 libxcomposite \
  libxdamage libxfixes libxrender libepoxy freetype2 fontconfig zlib pam dbus \
  cairo librsvg glib2 wayland wayland-protocols libxkbcommon mesa
```

The Wayland target also needs wlroots 0.18. The repository ships a local build
in `.deps/prefix`; if you build or install it elsewhere, point `PKG_CONFIG_PATH`
and `LD_LIBRARY_PATH` at that prefix. If wlroots 0.18 is not available, pass
`-DWIN11WM_BUILD_WAYLAND=OFF` to build only the X11 shell.

The companion apps need the `mayonnaise` directory in this repository. To skip
them, pass `-DSUPERNOVA_BUILD_SETTINGS=OFF -DSUPERNOVA_BUILD_FILES=OFF
-DSUPERNOVA_BUILD_WIDGET_GALLERY=OFF -DSUPERNOVA_BUILD_LOCKSCREEN_STUDIO=OFF
-DSUPERNOVA_BUILD_NOTIFY_TEST=OFF`.

### Assets

Icons, the Inter font and the default wallpaper live in `assets/`. They are
downloaded once with:

```bash
./scripts/fetch-assets.sh
```

The script needs `git`, `curl` or `wget`, a renderer such as `rsvg-convert` (or
Inkscape/ImageMagick), and ImageMagick or `ffmpeg` for the wallpaper. If an
asset is missing, the shell falls back to letter tiles, a system font and a
procedural wallpaper.

### Configure and build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

To build with the local wlroots in `.deps/prefix`, add the include and
pkg-config paths:

```bash
CPLUS_INCLUDE_PATH="$PWD/.deps/prefix/include/wlroots-0.18:$PWD/.deps/prefix/include" \
PKG_CONFIG_PATH="$PWD/.deps/prefix/lib/pkgconfig:$PWD/.deps/prefix/share/pkgconfig" \
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

Or build one target at a time:

```bash
cmake --build build --target win11wm -j"$(nproc)"      # X11 window manager
cmake --build build --target win11wm-wl -j"$(nproc)"   # Wayland compositor
```

Build output is in `build/` (binaries `win11wm`, `win11wm-wl` and the
companion apps).

## Run

### X11 window manager

`./run.sh` builds if needed and runs `win11wm` on the current `$DISPLAY`. It
requires an X server. Options: `--force-assets`, `--no-assets`, `--debug`,
`--clean`, and `-- <args>` for `win11wm` arguments.

To run in a private nested X server (Xwayland) without touching the host
session:

```bash
./start.sh                       # 1280x800 window on the host display
./start.sh --fullscreen
./start.sh --size 1600x900 --settings
./start.sh --client kitty
```

### Wayland compositor

`./run-wl.sh` runs `win11wm-wl`:

```bash
./run-wl.sh                    # nested inside the current Wayland session
./run-wl-fullscreen.sh         # nested and fullscreen on the host
./run-wl.sh --drm              # take over a TTY with DRM + libinput
./run-wl.sh --headless         # render offscreen, no session needed
./run-wl.sh --help             # all options
```

Options passed through to the compositor include:

- `--headless`, `--drm`, `--fullscreen`, `--nested`
- `--socket NAME` — Wayland socket name (printed at start)
- `-s, --size WxH` — nested output size
- `--lock` / `--login` — start on the lock or login screen
- `--stats`, `--perf`, `--preload-assets`
- `-n, --frames N --dump out.ppm` — render N frames and save the last frame
- `-e, --exec CMD` — launch an app once the compositor is up

Wayland clients connect to the printed socket:

```bash
WAYLAND_DISPLAY=wayland-1 kitty
```

To install the session for a display manager (SDDM and others):

```bash
sudo ./install-wayland-session.sh
```

Then pick the **Supernova** session at the login screen.

### ISO image

An Arch ISO profile lives in `iso/`. Build it with `./build-iso.sh` and test it
in QEMU with `./run-iso-qemu.sh` (pass `--gl` for GPU acceleration, or
`--uefi`/`--bios` to choose the firmware).

## Shortcuts

- `Win` — open the Start menu
- `Win+Left/Right/Up/Down` — snap or maximize the window
- `Win+Tab` — Task View
- `Win+D` — show the desktop
- `Alt+Tab` — switch windows
- `Alt+F4` — close the focused window
- `Alt+drag` — move a window

## Screenshot

The screenshot above was rendered from the Wayland compositor in headless mode:

```bash
./build/win11wm-wl --headless --frames 90 --size 1280x800 \
  --socket shot-wm --dump shot.ppm
```

Convert the PPM to PNG and save it as `docs/screenshot.png`.

## License

See the repository for license information and for the licenses of the bundled
Mayonnaise toolkit, icon themes and fonts.
