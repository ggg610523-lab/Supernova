#!/bin/sh
# Installs the Supernova (Windows 11) Wayland session system-wide, so SDDM (and other display
# managers that only read system session directories) list it at the login screen.
#
#   sudo ./install-wayland-session.sh
#
# The user-level copy in ~/.local/share/wayland-sessions is installed separately and is enough for
# display managers that read XDG_DATA_DIRS under $HOME.
set -eu

[ "$(id -u)" -eq 0 ] || { echo "run with sudo: sudo $0" >&2; exit 1; }

SRC=$(cd "$(dirname "$0")" && pwd)
BIN="$SRC/build/win11wm-wl"
[ -x "$BIN" ] || { echo "build it first: cmake --build build --target win11wm-wl" >&2; exit 1; }

install -Dm755 "$BIN" /usr/local/bin/win11wm-wl
mkdir -p /usr/local/share/win11wm
rm -rf /usr/local/share/win11wm/assets
cp -a "$SRC/assets" /usr/local/share/win11wm/assets

cat > /usr/local/bin/win11wm-wl-session <<'EOF'
#!/bin/sh
# Supernova Shell — Windows 11 style Wayland desktop session.
export XDG_CURRENT_DESKTOP=win11wm
export XDG_SESSION_TYPE=wayland
export XDG_SESSION_DESKTOP=win11wm
export WIN11WM_ASSETS=/usr/local/share/win11wm/assets
# wlroots is linked from this machine's build prefix; keep it resolvable at run time.
if [ -d /home/mango/yyy/Supernova/.deps/prefix/lib ]; then
    LD_LIBRARY_PATH="/home/mango/yyy/Supernova/.deps/prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export LD_LIBRARY_PATH
fi
if [ -z "$DBUS_SESSION_BUS_ADDRESS" ] && command -v dbus-launch >/dev/null 2>&1; then
    eval "$(dbus-launch --sh-syntax)" || true
fi
exec /usr/local/bin/win11wm-wl "$@"
EOF
chmod 755 /usr/local/bin/win11wm-wl-session

mkdir -p /usr/local/share/wayland-sessions /usr/share/wayland-sessions
cat > /usr/local/share/wayland-sessions/win11wm.desktop <<'EOF'
[Desktop Entry]
Version=1.0
Name=Supernova (Windows 11)
Comment=A Windows 11 style desktop shell and compositor
Exec=/usr/local/bin/win11wm-wl-session
TryExec=/usr/local/bin/win11wm-wl
Type=Application
DesktopNames=win11wm
Keywords=wayland;windows;supernova;shell;
EOF
cp /usr/local/share/wayland-sessions/win11wm.desktop /usr/share/wayland-sessions/win11wm.desktop

echo "Installed. Log out and pick \"Supernova (Windows 11)\" in the display manager."
