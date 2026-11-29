#!/usr/bin/env bash
#
# run-ch.sh - run the already-built shell in Simplified Chinese, without building.
#
#   ./run-ch.sh                 native Wayland when WAYLAND_DISPLAY is set,
#                               otherwise X11
#   ./run-ch.sh --wayland       force the native compositor build
#   ./run-ch.sh --x11           force the X11 window manager
#   ./run-ch.sh -- <args>       everything after -- goes to the shell
#
# Unlike ./run.sh this never configures, builds or fetches assets: it is the
# quick "just start it" path. If the binary is missing, build once with
# ./run.sh, then use this. WIN11WM_LANG only overrides the language for this
# launch, so the choice saved in Settings is left untouched.
#
# Roboto has no Han glyphs, so Chinese uses the Roboto companion face resolved
# through fontconfig (an installed Roboto CJK build, Noto Sans CJK SC, Source
# Han Sans, WenQuanYi, ...). Without one the shell falls back to .notdef.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD="${WIN11WM_BUILD:-$ROOT/build}"

say() { printf '\033[36m[run-ch]\033[0m %s\n' "$*" >&2; }
die() { printf '\033[31m[run-ch]\033[0m %s\n' "$*" >&2; exit 1; }

if [[ "${1:-}" == -h || "${1:-}" == --help ]]; then
  awk 'NR > 1 { if (/^#/) { sub(/^# ?/, ""); print; next } exit }' "${BASH_SOURCE[0]}"
  exit 0
fi

MODE=auto
case "${1:-}" in
  --wayland) MODE=wayland; shift ;;
  --x11)     MODE=x11; shift ;;
esac
[[ "${1:-}" == -- ]] && shift

# Native Wayland wins when the session offers it: DISPLAY is usually Xwayland
# in that case, and running win11wm there would manage the host's Xwayland
# instead of starting the shell's own compositor.
if [[ "$MODE" == auto ]]; then
  if [[ -n "${WAYLAND_DISPLAY:-}" ]]; then
    MODE=wayland
  elif [[ -n "${DISPLAY:-}" ]]; then
    MODE=x11
  else
    die "no WAYLAND_DISPLAY or DISPLAY; start this from a graphical session"
  fi
fi

if [[ "$MODE" == wayland ]]; then
  [[ -n "${WAYLAND_DISPLAY:-}" ]] ||
    die "--wayland needs WAYLAND_DISPLAY; run this inside a Wayland session"
  BIN="$BUILD/win11wm-wl"
  WAYLAND=1
else
  [[ -n "${DISPLAY:-}" ]] || die "--x11 needs DISPLAY"
  BIN="$BUILD/win11wm"
  WAYLAND=0
fi

[[ -x "$BIN" ]] || die "$BIN is not built; run ./run.sh once (this launcher never builds)"

export WIN11WM_LANG=zh_CN.UTF-8
export WIN11WM_ASSETS="$ROOT/assets"
if [[ ! -d "$WIN11WM_ASSETS" ]]; then
  say "warning: no assets at $WIN11WM_ASSETS; using fallback icons, font and backdrop"
fi

if ((WAYLAND)); then
  DEPS="$ROOT/.deps/prefix"
  if [[ -d "$DEPS/lib" ]]; then
    export LD_LIBRARY_PATH="$DEPS/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  fi
  cd "$ROOT"
fi

say "starting ${BIN##*/} in Chinese on ${MODE} (WIN11WM_LANG=$WIN11WM_LANG, no build)"
exec "$BIN" "$@"
