#!/bin/sh
# Installs the dependencies, builds thunar-peek and installs it to /usr.
# Run it as a normal user, it asks for the password itself.
set -e
cd "$(dirname "$0")"

if [ "$(id -u)" = 0 ]; then root=""
elif command -v sudo >/dev/null 2>&1; then root=sudo
elif command -v doas >/dev/null 2>&1; then root=doas
else echo "Neither sudo nor doas found." >&2; exit 1; fi

has() { command -v "$1" >/dev/null 2>&1; }

if has xbps-install; then
  $root xbps-install -S gcc make pkg-config Thunar-devel gtk+3-devel libepoxy-devel \
    gtk-layer-shell-devel gtksourceview4-devel poppler-glib-devel libarchive-devel \
    mpv webp-pixbuf-loader libheif-pixbuf-loader || {
      echo "Failed. If xbps reports version conflicts, update first: $root xbps-install -Su" >&2
      exit 1
    }
elif has apt-get; then
  # Debian, Devuan, Ubuntu, Mint and relatives
  $root apt-get update || echo "Could not refresh the package lists, trying with the old ones." >&2
  $root apt-get install build-essential pkg-config thunar libthunarx-3-dev libgtk-3-dev libepoxy-dev \
    libgtk-layer-shell-dev libgtksourceview-4-dev libpoppler-glib-dev libarchive-dev libmpv2 || {
      echo "Failed to install the dependencies. thunar-peek needs Debian 12, Devuan 5, Ubuntu 24.04 or newer." >&2
      exit 1
    }
  # more image formats, not available everywhere
  for p in librsvg2-common webp-pixbuf-loader heif-gdk-pixbuf; do
    $root apt-get install -y "$p" >/dev/null 2>&1 || echo "Skipped optional package $p." >&2
  done
elif has pacman; then
  $root pacman -S --needed base-devel thunar gtk3 libepoxy gtk-layer-shell gtksourceview4 \
    poppler-glib libarchive mpv
elif has dnf; then
  $root dnf install gcc make pkgconf-pkg-config Thunar-devel gtk3-devel libepoxy-devel \
    gtk-layer-shell-devel gtksourceview4-devel poppler-glib-devel libarchive-devel mpv-libs
else
  echo "Unknown package manager: please install the dependencies yourself (see README.md)." >&2
fi

make clean
make
$root make install

thunar -q >/dev/null 2>&1 || true
echo
echo "Done. Open Thunar: Space = preview, Ctrl+G = favorite folders, F3 = split view, Tab = other pane, F5 = copy, F6 = move, F7 = new folder."
