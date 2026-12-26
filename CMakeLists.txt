cmake_minimum_required(VERSION 3.16)
project(win11wm LANGUAGES CXX)

# C++17 across the board; the X11/GLX helpers use POSIX (clock_gettime, fork,
# sigaction) so we keep the GNU extensions available.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# ---------------------------------------------------------------------------
# win11wm -- a GPU accelerated, vsynced X11 compositing window manager with a
# Windows 11 ("Fluent") shell. See README.md for the design notes.
#
# The window manager never reparents a client: every managed top level keeps
# being a direct child of the root window and is composited out of the X server
# with XComposite + GLX_EXT_texture_from_pixmap. That is what makes *any* X11
# program work, and it is what keeps dragging smooth.
# ---------------------------------------------------------------------------
find_package(PkgConfig REQUIRED)
pkg_check_modules(X11       REQUIRED IMPORTED_TARGET x11)
pkg_check_modules(XCOMPOSITE REQUIRED IMPORTED_TARGET xcomposite)
pkg_check_modules(XDAMAGE   REQUIRED IMPORTED_TARGET xdamage)
pkg_check_modules(XFIXES    REQUIRED IMPORTED_TARGET xfixes)
pkg_check_modules(XRENDER   REQUIRED IMPORTED_TARGET xrender)
# epoxy provides the whole GL/GLX entry point surface, including the extension
# calls we need (glXBindTexImageEXT, glXSwapIntervalEXT, ...). Link *only*
# epoxy: it deliberately loads libGLX/libGL at runtime.
pkg_check_modules(EPOXY     REQUIRED IMPORTED_TARGET epoxy)
pkg_check_modules(FT2       REQUIRED IMPORTED_TARGET freetype2)
pkg_check_modules(FC        REQUIRED IMPORTED_TARGET fontconfig)
# zlib only inflates the icon PNGs the asset script produced (src/wm/png.cpp).
pkg_check_modules(ZLIB      REQUIRED IMPORTED_TARGET zlib)
# PAM authenticates the lock/login screen. Without it the UI still builds and
# renders, but unlocking reports that PAM support is unavailable instead of
# silently accepting a password.
pkg_check_modules(PAM       IMPORTED_TARGET pam)
# libdbus backs the shell's own freedesktop notification service (the iOS
# banners) and the logind sleep watcher. Without it both fall back to no-ops.
pkg_check_modules(DBUS      IMPORTED_TARGET dbus-1)

add_executable(win11wm
  src/main.cpp
  src/wm/manager.cpp
  src/wm/windows.cpp
  src/wm/input.cpp
  src/wm/draw.cpp
  src/wm/controlcenter.cpp
  src/wm/notifications.cpp
  src/wm/session.cpp
  src/wm/sysctl.cpp
  src/wm/compositor.cpp
  src/wm/text.cpp
  src/wm/apps.cpp
  src/wm/icons.cpp
  src/wm/png.cpp
  src/wm/widgets.cpp
  src/wm/smartapps.cpp
  src/wm/tablet.cpp
  src/wm/settings.cpp
  src/wm/lockscreen.cpp
  src/wm/lockconfig.cpp
  src/wm/i18n.cpp
  src/wm/imageload.cpp
  src/wm/wallpaper_switcher.cpp
)
target_include_directories(win11wm PRIVATE src src/wm)
target_compile_options(win11wm PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
target_link_libraries(win11wm PRIVATE
  PkgConfig::X11
  PkgConfig::XCOMPOSITE
  PkgConfig::XDAMAGE
  PkgConfig::XFIXES
  PkgConfig::XRENDER
  PkgConfig::EPOXY
  PkgConfig::FT2
  PkgConfig::FC
  PkgConfig::ZLIB
)
if(PAM_FOUND)
  target_compile_definitions(win11wm PRIVATE WIN11WM_HAVE_PAM)
  target_link_libraries(win11wm PRIVATE PkgConfig::PAM)
endif()
if(DBUS_FOUND)
  target_compile_definitions(win11wm PRIVATE WIN11WM_HAVE_DBUS)
  target_link_libraries(win11wm PRIVATE PkgConfig::DBUS)
endif()

# ---------------------------------------------------------------------------
# Optional: render an icon's SVG source at load time, so icons stay crisp at any
# size instead of being sampled from a fixed raster. Only src/wm/icons.cpp uses
# this; without librsvg/cairo the WM falls back to the raster PNG path and still
# builds, so neither is a hard dependency.
pkg_check_modules(CAIRO IMPORTED_TARGET cairo)
pkg_check_modules(RSVG  IMPORTED_TARGET librsvg-2.0)
if(CAIRO_FOUND AND RSVG_FOUND)
  target_compile_definitions(win11wm PRIVATE WIN11WM_HAVE_RSVG)
  target_link_libraries(win11wm PRIVATE PkgConfig::CAIRO PkgConfig::RSVG)
endif()

# ---------------------------------------------------------------------------
# win11wm-wl -- the same Windows 11 shell as a native Wayland compositor.
#
# wlroots supplies the backend (nested Wayland, headless, DRM/libinput), the
# xdg-shell/seat/cursor protocols and the EGL/GLES2 renderer. The shell's own
# drawing code is shared with the X11 build; only the platform layer differs.
#
# The dependency lives in .deps/prefix when it was built locally. wlroots is
# found through pkg-config, so set PKG_CONFIG_PATH to
#   .deps/prefix/lib/pkgconfig:.deps/prefix/share/pkgconfig
# (see the README section on building the backend) when it is not installed
# system wide. Pass -DWIN11WM_BUILD_WAYLAND=OFF to skip the target.
option(WIN11WM_BUILD_WAYLAND "Build the win11wm-wl Wayland compositor" ON)

if(WIN11WM_BUILD_WAYLAND)
  pkg_check_modules(WLROOTS REQUIRED IMPORTED_TARGET wlroots-0.18)
  pkg_check_modules(WLSERVER REQUIRED IMPORTED_TARGET wayland-server)
  pkg_check_modules(WLCLIENT REQUIRED IMPORTED_TARGET wayland-client)
  pkg_check_modules(XKB      REQUIRED IMPORTED_TARGET xkbcommon)
  pkg_check_modules(GL      REQUIRED IMPORTED_TARGET egl glesv2)

  add_executable(win11wm-wl
    src/wl/main.cpp
    src/wl/manager.cpp
    src/wl/input.cpp
    src/wl/compositor.cpp
    src/wl/host_output.cpp
    src/wm/draw.cpp
    src/wm/tablet.cpp
    src/wm/widgets.cpp
    src/wm/smartapps.cpp
    src/wm/controlcenter.cpp
    src/wm/notifications.cpp
    src/wm/session.cpp
    src/wm/settings.cpp
    src/wm/apps.cpp
    src/wm/text.cpp
    src/wm/icons.cpp
    src/wm/png.cpp
    src/wm/sysctl.cpp
    src/wm/lockscreen.cpp
    src/wm/lockconfig.cpp
    src/wm/i18n.cpp
    src/wm/imageload.cpp
    src/wm/wallpaper_switcher.cpp
  )
  # src/wl first: the shared shell units include "manager.h", and this is the
  # Wayland Manager they must see.
  target_include_directories(win11wm-wl PRIVATE src/wl/include src/wl src/wm src)
  # The nested Wayland backend exposes no public fullscreen call. When the
  # matching wlroots source tree is available, use its private output struct to
  # reach the host xdg_toplevel; otherwise --fullscreen is a no-op.
  if(EXISTS "${CMAKE_SOURCE_DIR}/.deps/src/wlroots/include/backend/wayland.h")
    target_include_directories(win11wm-wl PRIVATE
      "${CMAKE_SOURCE_DIR}/.deps/src/wlroots/include")
  endif()
  target_compile_definitions(win11wm-wl PRIVATE WLR_USE_UNSTABLE WIN11WM_WAYLAND)
  target_compile_options(win11wm-wl PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
  target_link_libraries(win11wm-wl PRIVATE
    PkgConfig::WLROOTS
    PkgConfig::WLSERVER
    PkgConfig::WLCLIENT
    PkgConfig::XKB
    PkgConfig::GL
    PkgConfig::FT2
    PkgConfig::FC
    PkgConfig::ZLIB
    PkgConfig::EPOXY
  )
  if(PAM_FOUND)
    target_compile_definitions(win11wm-wl PRIVATE WIN11WM_HAVE_PAM)
    target_link_libraries(win11wm-wl PRIVATE PkgConfig::PAM)
  endif()
  if(DBUS_FOUND)
    target_compile_definitions(win11wm-wl PRIVATE WIN11WM_HAVE_DBUS)
    target_link_libraries(win11wm-wl PRIVATE PkgConfig::DBUS)
  endif()
  if(CAIRO_FOUND AND RSVG_FOUND)
    target_compile_definitions(win11wm-wl PRIVATE WIN11WM_HAVE_RSVG)
    target_link_libraries(win11wm-wl PRIVATE PkgConfig::CAIRO PkgConfig::RSVG)
  endif()
endif()


# ---------------------------------------------------------------------------
# Supernova Settings -- the Mayonnaise-based Settings app. The original
# internal Settings surface stays compiled as the legacy fallback.
#
# Mayonnaise is vendored in ./mayonnaise. Only its library is built here; the
# GNOME/KDE system-settings application sources are reused for the new app, with
# the Supernova/Liquid Glass panels added alongside them.
option(SUPERNOVA_BUILD_SETTINGS "Build the Mayonnaise-based Supernova Settings app" ON)
if(SUPERNOVA_BUILD_SETTINGS)
  set(MAYONNAISE_BUILD_APPS OFF CACHE BOOL "" FORCE)
  set(MAYONNAISE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(MAYONNAISE_USE_SYSTEM_DEPS ON CACHE BOOL "" FORCE)
  set(MAYONNAISE_VULKAN OFF CACHE BOOL "" FORCE)
  add_subdirectory(mayonnaise)

  pkg_check_modules(MAYO_GIO REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0)
  add_executable(supernova-settings
    mayonnaise/applications/system_settings/main.cpp
    mayonnaise/applications/system_settings/glib_support.cpp
    mayonnaise/applications/system_settings/ui.cpp
    mayonnaise/applications/system_settings/panels.cpp
    mayonnaise/applications/system_settings/panels_supernova.cpp
    mayonnaise/applications/system_settings/panels_desktop.cpp
    mayonnaise/applications/system_settings/panels_network.cpp
    mayonnaise/applications/system_settings/panels_devices.cpp
    mayonnaise/applications/system_settings/panels_input.cpp
    mayonnaise/applications/system_settings/panels_system.cpp
    mayonnaise/applications/system_settings/panels_kde.cpp
    mayonnaise/applications/system_settings/kconfig.cpp
    mayonnaise/applications/system_settings/json.cpp
    src/wm/i18n.cpp
  )
  target_include_directories(supernova-settings PRIVATE
    mayonnaise/applications/system_settings
    src/wm)
  target_compile_features(supernova-settings PRIVATE cxx_std_20)
  target_compile_definitions(supernova-settings PRIVATE
    MAYO_DESKTOP_ID="org.supernova.Settings")
  target_link_libraries(supernova-settings PRIVATE
    mayonnaise::mayonnaise
    PkgConfig::MAYO_GIO)
endif()

# ---------------------------------------------------------------------------
# File Explorer -- the Mayonnaise-based file manager. It starts from the Finder
# example in ./mayonnaise/applications/finder (copied into apps/explorer) and
# restyles it as a Windows 11 Explorer: command bar, navigation pane with
# Reversal icon-theme artwork, breadcrumb address bar and a details list.
option(SUPERNOVA_BUILD_FILES "Build the Mayonnaise-based File Explorer" ON)
if(SUPERNOVA_BUILD_FILES AND TARGET mayonnaise::mayonnaise)
  add_subdirectory(apps/explorer)
endif()

# ---------------------------------------------------------------------------
# Widget Gallery -- the Mayonnaise sheet the desktop's Widgets submenu opens.
# It lists every card kind with a live preview and hands a dragged widget back
# to the shell through ~/.config/win11wm/widget-drop.
option(SUPERNOVA_BUILD_WIDGET_GALLERY "Build the Mayonnaise-based widget gallery" ON)
if(SUPERNOVA_BUILD_WIDGET_GALLERY AND TARGET mayonnaise::mayonnaise)
  add_subdirectory(apps/widget_gallery)
endif()

# ---------------------------------------------------------------------------
# Lockscreen Studio -- the Mayonnaise app for the lock screen's wallpaper,
# clock and widgets. It writes ~/.config/win11wm/lockscreen directly and the
# shell reloads it whenever the file changes.
option(SUPERNOVA_BUILD_LOCKSCREEN_STUDIO "Build the Mayonnaise-based lockscreen studio" ON)
if(SUPERNOVA_BUILD_LOCKSCREEN_STUDIO AND TARGET mayonnaise::mayonnaise)
  add_subdirectory(apps/lockscreen_studio)
  add_subdirectory(apps/lockscreen_sidebar)
endif()

# The shell launches these companion apps beside itself; building the Wayland
# shell target also builds them so a clean target build has them available.
if(TARGET win11wm-wl)
  foreach(companion widget-gallery lockscreen-studio lockscreen-sidebar explorer supernova-settings notify-test)
    if(TARGET ${companion})
      add_dependencies(win11wm-wl ${companion})
    endif()
  endforeach()
endif()

# The X11 shell opens the same companion apps, so a target build of it must
# build Lockscreen Studio and the gallery too.
if(TARGET win11wm)
  foreach(companion widget-gallery lockscreen-studio lockscreen-sidebar explorer supernova-settings)
    if(TARGET ${companion})
      add_dependencies(win11wm ${companion})
    endif()
  endforeach()
endif()

# ---------------------------------------------------------------------------
# Notification Tester -- the small app that posts a real freedesktop
# notification, so the shell's iOS banner can be exercised on demand.
option(SUPERNOVA_BUILD_NOTIFY_TEST "Build the notification tester app" ON)
if(SUPERNOVA_BUILD_NOTIFY_TEST AND TARGET mayonnaise::mayonnaise AND DBUS_FOUND)
  add_subdirectory(apps/notify_test)
endif()
