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

## Keys

| Key | Action |
| --- | --- |
| F9 | Show or hide the sidebar |
| F3 | Show or hide the preview pane |
| F4 | Open a terminal here |
| Ctrl+L | Type a location |
| Ctrl+F | Search below this folder |
| Ctrl+1 / Ctrl+2 | List / grid view |
| Ctrl+plus / minus / 0 | Zoom |
| Alt+Left / Right, BackSpace, mouse back/forward | History |
| Alt+Up | Parent folder |

Dory remembers the sidebar, preview pane, view, zoom and pane widths in
`~/.config/dory/dory.ini`.

## Badges

Small labels after a name in the list view, on the icon in the grid
view.  Each kind can be turned off under Badges in the main menu.  When
the icon theme has emblems for them (RabbitVCS's `emblem-rabbitvcs-*`,
`emblem-mounted`, `folder-git`, `folder-temp`, as in Papirus and its
derivatives) Dory shows those instead of text.

- **Git status**: `M` modified, `A` added, `R` renamed, `U` untracked,
  `!` conflict (as emblems, renamed looks like modified; committed and
  unchanged files get a check mark and ignored ones a grey minus, which
  have no text form).  A folder shows
  the strongest state of what is inside it.  The status bar shows the
  branch, the number of changed files and how far ahead (↑) or behind (↓)
  the upstream it is.  Needs `git`.  Dotfiles kept with yadm count too
  (tracked files only, as `yadm status` shows them), and a repository
  cloned inside another one is not shown as untracked.
- **Git repositories**: `git` on folders that hold a repository, or the
  `folder-git` icon; the tooltip names the branch.
- **Mount points**: the file system type on folders something is mounted
  on (`ext4`, `nfs4`, `sshfs`), or a plug emblem with the type in its
  tooltip.  `tmpfs` and `ramfs`, whose contents are gone after a restart,
  have their own colour, or the `folder-temp` icon.

## Preview scripts

Executables in `~/.config/dory/preview.d/` run for every local file shown
in the preview pane.  The file's absolute path is the only argument, its
MIME type is in `$DORY_CONTENT_TYPE`, and each `Key<TAB>Value` line on
stdout adds a row.  Scripts run in name order and their rows are listed
in that order; when two give the same key, the first one's row is kept.

A script's rows are shown only if it exits with status 0.  It is stopped
after 15 seconds, its output is cut at 64 KiB, and its stderr goes to
Dory's stderr.

Dory installs one script, `sd-metadata` (needs Python 3): the prompts
and settings that AUTOMATIC1111, Forge and ComfyUI store in images.
Installed scripts live in `/usr/share/dory/preview.d/` (or
`dory/preview.d/` in any `$XDG_DATA_DIRS` entry).  A file in `~/.config/dory/preview.d/`
with the same name replaces one; an empty, non-executable file turns it
off.

## Theming

Dory uses the GTK theme.  These hooks are for `~/.config/gtk-4.0/gtk.css`:

```css
/* The pane dividers draw nothing by default; bring them back: */
paned.dory-sidebar-paned > separator,
paned.dory-preview-paned > separator { background: image(alpha(currentColor, 0.15)); }

/* Hide the line under the toolbar: */
separator.dory-toolbar-separator { background: none; }

/* Text in the grid and list views: */
dory-browser dory-name > label,
dory-browser columnview label { text-shadow: 0 1px 2px black; }

/* The status bar at the bottom: */
.dory-statusbar { padding: 4px 8px; }

/* Badges: .dory-badge, plus .dory-git-tracked, .dory-git-ignored,
 * .dory-git-modified, .dory-git-added, .dory-git-renamed,
 * .dory-git-untracked, .dory-git-conflict,
 * .dory-badge-repo, .dory-badge-mount and .dory-badge-tmpfs; emblems
 * carry .dory-badge-icon instead of .dory-badge: */
.dory-badge.dory-badge-tmpfs { background-color: crimson; }
```

Other node names: `dory-sidebar`, `dory-pathbar`, `dory-preview`,
`.dory-media` (the audio controls in the preview).

## Runtime dependencies

GTK ≥ 4.14, GLib ≥ 2.80, rsync, udisks2 (`udisksctl`), util-linux (`lsblk`),
coreutils, `fd` or `plocate`.  Optional: tumbler (thumbnails), exiv2 (EXIF),
ffmpeg (`ffprobe`, video details), git (git status badges), GStreamer and its plugins (audio and
video playback, built when found), a terminal (`$TERMINAL`).  On startup
Dory prints to stderr which of these are missing and what stops working.

## Packages

Each release on the
[releases page](https://github.com/c0r73x/dory/releases) has an AppImage
(`Dory-<version>-x86_64.AppImage`) and a Flatpak bundle
(`dory-<version>.flatpak`).  Both are the file manager only; they do not
set up the file picker portal.

The AppImage uses the programs installed on your system (rsync, `lsblk`,
`udisksctl` and the rest under Runtime dependencies).  It has no audio
or video playback in the preview.

```sh
chmod +x Dory-*-x86_64.AppImage
./Dory-*-x86_64.AppImage
```

The Flatpak needs the GNOME runtime from Flathub and brings its own rsync
and `fd`.  Inside the sandbox there is no `udisksctl`, `locate`, `exiv2`
or terminal, so mounting drives, `locate` search, EXIF details and "open
terminal here" do not work there.  Its settings and preview scripts are
in `~/.var/app/io.github.c0r73x.Dory/config/dory/` instead of
`~/.config/dory/`.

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
