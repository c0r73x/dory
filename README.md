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

## License

MIT, see `LICENSE`.
