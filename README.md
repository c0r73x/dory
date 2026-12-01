# Dory

*Fish are friends, not food.*

Dory, like Nemo but dumb.

> **Vibecoded with Claude, use at your own risk.**

A small GTK4 file manager that is also an `xdg-desktop-portal` file chooser.
Plain C, GTK4 and GIO; no libadwaita.  It uses your GTK theme.

## Build

```sh
meson setup build
ninja -C build
./build/src/dory            # file manager
./build/src/dory --portal   # FileChooser portal backend
```

One process serves both.  `dory --portal` (started by D-Bus) hands the
portal to a running file manager, or starts one that stays in the
background; later `dory` calls open their windows in that process.

`dory --new-instance` runs a separate process instead.  To make that the
default, set `single-instance=false` under `[dory]` in
`~/.config/dory/dory.ini`.  A separate process never serves the portal.

## Use as file picker

Install with prefix `/usr`: `xdg-desktop-portal` only looks for backends in
`/usr/share/xdg-desktop-portal/portals`.

```sh
meson setup build --prefix=/usr
sudo ninja -C build install
```

Then in
`~/.config/xdg-desktop-portal/<desktop>-portals.conf` set

```ini
[preferred]
org.freedesktop.impl.portal.FileChooser=dory;gtk
```

and restart `xdg-desktop-portal`.  Every other portal stays as it was.

## Runtime dependencies

GTK ≥ 4.14, GLib ≥ 2.80, rsync, udisks2 (`udisksctl`), util-linux (`lsblk`),
coreutils, `fd` or `plocate`.  Optional: tumbler (thumbnails), exiv2 (EXIF),
ffmpeg (`ffprobe`, video details), a terminal (`$TERMINAL`).  On startup
Dory prints to stderr which of these are missing and what stops working.

## Packages

Each release on the
[releases page](https://github.com/c0r73x/dory/releases) has an AppImage
(`Dory-<version>-x86_64.AppImage`) and a Flatpak bundle
(`dory-<version>.flatpak`).  Both are the file manager only; they do not
set up the file picker portal.

The AppImage uses the programs installed on your system (rsync, `lsblk`,
`udisksctl` and the rest under Runtime dependencies).

```sh
chmod +x Dory-*-x86_64.AppImage
./Dory-*-x86_64.AppImage
```

The Flatpak needs the GNOME runtime from Flathub and brings its own rsync
and `fd`.  Inside the sandbox there is no `udisksctl`, `locate`, `exiv2`
or terminal, so mounting drives, `locate` search, EXIF details and "open
terminal here" do not work there.

```sh
flatpak install --user dory-*.flatpak
flatpak run io.github.c0r73x.Dory
```

For the file picker, install from source as under "Use as file picker".
Or do it by hand with a `dory` you already have outside a sandbox (a
source build or the AppImage): copy `data/dory.portal` to
`/usr/share/xdg-desktop-portal/portals/`, and write
`/usr/share/dbus-1/services/org.freedesktop.impl.portal.desktop.dory.service`:

```ini
[D-BUS Service]
Name=org.freedesktop.impl.portal.desktop.dory
Exec=/full/path/to/dory --portal
```

Then set `portals.conf` as above.  The Flatpak can't serve the portal: a
sandboxed app can't take that D-Bus name.

## License

MIT, see `LICENSE`.
