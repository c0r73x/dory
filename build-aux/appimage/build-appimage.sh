#!/usr/bin/env bash
# Build Dory-<version>-x86_64.AppImage.
#
# Meant to run as root in an ubuntu:24.04 container (GTK 4.14, the oldest
# GTK Dory supports; the old glibc lets the AppImage run on more distros),
# from the top of the source tree:
#
#   docker run --rm -v "$PWD:/src" -w /src ubuntu:24.04 \
#       build-aux/appimage/build-appimage.sh
#
# The AppImage holds the file manager only (-Dportal=false).  It uses the
# host's rsync, lsblk, udisksctl, fd, locate, exiv2, ffprobe and terminal.
#
# Environment:
#   VERSION      version in the file name (default: meson project version)
#   OUTDIR       where the AppImage goes (default: current directory)
#   WORK         scratch directory (default: build-appimage)
#   SKIP_DEPS=1  do not apt-get install the build dependencies

set -euo pipefail

# Pinned tools, checked by sha256.
LINUXDEPLOY_URL=https://github.com/linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-x86_64.AppImage
LINUXDEPLOY_SHA256=c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d
# linuxdeploy-plugin-gtk has no releases; pin a commit.
PLUGIN_GTK_URL=https://raw.githubusercontent.com/linuxdeploy/linuxdeploy-plugin-gtk/7a3fbc31a9e5075073ff8790f26effbac5f84453/linuxdeploy-plugin-gtk.sh
PLUGIN_GTK_SHA256=b0f4cbc684a0103a9651f0955b635eaea0096b3a66c0f5a2c2aa337960375171
APPIMAGETOOL_URL=https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage
APPIMAGETOOL_SHA256=ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0
# appimagetool fetches the "continuous" runtime unless given one.
RUNTIME_URL=https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64
RUNTIME_SHA256=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d

APP_ID=io.github.c0r73x.Dory
SRCDIR=$(pwd)
OUTDIR=${OUTDIR:-$SRCDIR}
WORK=${WORK:-$SRCDIR/build-appimage}
APPDIR=$WORK/AppDir
TOOLS=$WORK/tools

if [ "${SKIP_DEPS:-0}" != 1 ]; then
  export DEBIAN_FRONTEND=noninteractive
  apt-get update
  apt-get install -y --no-install-recommends \
    build-essential meson ninja-build pkg-config \
    libgtk-4-dev libglib2.0-dev libgdk-pixbuf-2.0-dev \
    libgdk-pixbuf2.0-bin librsvg2-common \
    ca-certificates curl file desktop-file-utils rsync
fi

fetch() { # url sha256 dest
  curl -fsSL --retry 3 -o "$3" "$1"
  echo "$2  $3" | sha256sum -c -
}

rm -rf "$WORK"
mkdir -p "$TOOLS"
fetch "$LINUXDEPLOY_URL" "$LINUXDEPLOY_SHA256" "$TOOLS/linuxdeploy-x86_64.AppImage"
fetch "$PLUGIN_GTK_URL" "$PLUGIN_GTK_SHA256" "$TOOLS/linuxdeploy-plugin-gtk.sh"
fetch "$APPIMAGETOOL_URL" "$APPIMAGETOOL_SHA256" "$TOOLS/appimagetool-x86_64.AppImage"
fetch "$RUNTIME_URL" "$RUNTIME_SHA256" "$TOOLS/runtime-x86_64"
chmod +x "$TOOLS"/*.AppImage "$TOOLS/linuxdeploy-plugin-gtk.sh"

# No FUSE in containers.
export APPIMAGE_EXTRACT_AND_RUN=1
export PATH="$TOOLS:$PATH"

meson setup "$WORK/build" --prefix=/usr \
  --buildtype=release -Db_lto=true -Dportal=false
meson compile -C "$WORK/build"
meson test -C "$WORK/build" --print-errorlogs
DESTDIR=$APPDIR meson install -C "$WORK/build" --no-rebuild

if [ -z "${VERSION:-}" ]; then
  VERSION=$(meson introspect --projectinfo "$WORK/build" |
    python3 -c 'import json, sys; print(json.load(sys.stdin)["version"])')
fi

DEPLOY_GTK_VERSION=4 linuxdeploy-x86_64.AppImage \
  --appdir "$APPDIR" \
  --executable "$APPDIR/usr/bin/dory" \
  --desktop-file "$APPDIR/usr/share/applications/$APP_ID.desktop" \
  --icon-file "$APPDIR/usr/share/icons/hicolor/scalable/apps/$APP_ID.svg" \
  --plugin gtk

# The GTK plugin's AppRun hook forces X11 and Adwaita.  Dory is Wayland
# only and uses the user's GTK theme, so drop those lines (and the
# colour-scheme probe that only feeds GTK_THEME).
hook=$APPDIR/apprun-hooks/linuxdeploy-plugin-gtk.sh
sed -i -e '/^COLOR_SCHEME=/,/^APPIMAGE_GTK_THEME=/d' \
  -e '/^export GTK_THEME=/d' -e '/^export GDK_BACKEND=/d' "$hook"
if grep -Eq 'GDK_BACKEND|GTK_THEME' "$hook"; then
  echo "error: $hook still sets GDK_BACKEND or GTK_THEME" >&2
  exit 1
fi

out=$OUTDIR/Dory-$VERSION-x86_64.AppImage
ARCH=x86_64 appimagetool-x86_64.AppImage --no-appstream \
  --runtime-file "$TOOLS/runtime-x86_64" "$APPDIR" "$out"
echo "Built $out"
