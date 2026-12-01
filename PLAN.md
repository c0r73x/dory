# Dory: plan

A GTK4 file manager with a file picker for apps, written in C.

Written 2026-12-01. No Qt anywhere.

ETAs are Claude working time: wall-clock hours with parallel agents, including
review and fix rounds. They assume Claude runs on the Linux box, where it can
build and run things. Your testing time is not included.

One program, C + plain GTK4 (no libadwaita) + GIO, built with Meson. Two modes
that share all UI, right-click menu included:
- **File manager window.**
- **File picker for apps** (portal `FileChooser`), its own process
  (`dory --portal`, `dory.portal`, D-Bus name
  `org.freedesktop.impl.portal.desktop.dory`), so a busy file manager window never blocks an app's dialog.
  Flatpak apps get it automatically.

Uses your existing GTK theme (needs a `gtk-4.0` folder). Nemo stays until this
is done. xdg-desktop-portal-gtk stays for good (Flatpak needs it); only
`FileChooser=dory;gtk` changes.

### Features
- List and grid views, zoom, sorting, type-to-filter, show/hide hidden files
  (Ctrl+H, remembered, picker too).
- Status bar like Nemo's: with nothing selected, item count and free space;
  with a selection, how many are selected and the files' total size; a single
  selected folder shows how many items it holds.
- Sidebar: home, standard folders, bookmarks, removable drives
  (mount, unmount, eject).
- Path bar with a Ctrl+L location entry.
- Preview pane: images, text, PDF and video thumbnails; size, dimensions,
  date, EXIF and video details; permissions and owner (read-only).
- Right-click menu: open with, rename, new folder, copy, move, paste, trash,
  delete, custom actions.
- Drag-and-drop; clipboard that works with other file managers.
- Search; trash view with restore.
- Picker: open and save, app filters, choices, overwrite prompt.

**Not included:** tabs, split view, per-folder views, undo/redo, network shares.

Dory quotes go in code comments only, never the UI: e.g. `/* Just keep
swimming. */` on the rsync progress loop, "P. Sherman, 42 Wallaby Way,
Sydney" on the location entry code, and one as the README tagline.

### Existing pieces used instead of own code
| Need | Uses |
|---|---|
| Thumbnails | tumbler over D-Bus (runs your `.thumbnailer` files) |
| Copy, move to another disk | `rsync -a --info=progress2` |
| Trash, rename, new folder, same-disk move, free space | GIO, one call each |
| Permanent delete | `rm -rf --` |
| Drives | `lsblk -P`, `udisksctl monitor`, `udisksctl mount/unmount/power-off` |
| Search | `fd -0` (or `locate -0`) |
| EXIF, video details | `exiv2`, `ffprobe -of flat` |
| "Open with" dialog | `GtkAppChooserDialog` (deprecated, still in GTK4) |
| Location entry completion | `GtkEntryCompletion` (deprecated, still in GTK4) |
| Custom actions | `.desktop` files (`MimeType=`, `Exec=` with `%f`/`%F`), launched by `GDesktopAppInfo`, which fills in the paths |
| Picker option parsing | adapted from xdg-desktop-portal-gtk `filechooser.c` (LGPL-2.1+) |
| Column sorting | `GtkColumnView` header sorters |
| Trash view | `.trashinfo` files read with `GKeyFile` (no gvfs needed) |

All commands get absolute paths after `--`, so a filename can never be read
as an option.

The picker needs no per-app hacks. xdg-desktop-portal-gtk's `filechooser.c`
(692 lines, checked 2026-12-01 at `5409af7`) has none: `app_id` is only used
for recent-files entries. The portal frontend validates filters, choices and
file lists and handles sandboxed apps (document portal) before the backend
is called, so none of that is ours either.

### What we write (~4.2k lines of C + ~300 lines of tests)
| Module | Lines |
|---|---|
| App, window, `--portal` mode, D-Bus activation files | ~200 |
| Browser view: list, grid, sorting, filtering, zoom, saved state, status bar | ~900 |
| Sidebar, incl. drives | ~350 |
| Path bar and location entry | ~250 |
| Thumbnails (tumbler client) and preview pane | ~450 |
| Right-click menu: open with (incl. "Set as default"), rename, new folder, actions | ~300 |
| File operations: rsync/rm runner, conflict check and prompt, progress | ~550 |
| Clipboard and drag-and-drop | ~300 |
| Picker: FileChooser, filters, choices, Save field, overwrite prompt | ~500 |
| Search | ~200 |
| Trash view and restore | ~150 |

### Build order (Claude time)
| Step | Time | What |
|---|---|---|
| 1. Skeleton | 30–45 min | Me: Meson project, app with both modes, one header per module so the parallel work fits together |
| 2. Modules | 1.25–2 h | 8 agents, at most 5 at a time; me on the browser view |
| 3. Integration | 45 min–1.25 h | Wire it together. Ends with the first runnable build with all features (~2.5–4 h from start) |
| 4. Testing | 30–45 min | Run the file-operation tests and the picker `gdbus` script, fix what fails; quick check in Firefox and one Flatpak app; layout fixes from your screenshots |
| 5. Review | 45 min–1 h | `/code-review` on everything; file operations and picker also reviewed by opencode; fixes |

**Total: ~3.75–5.75 h.** Your time testing and sending screenshots comes on top.

### Agents in step 2
1. Sidebar, incl. drives, and the trash view.
2. Path bar and search.
3. Thumbnails and preview pane.
4. Right-click menu and custom actions.
5. File operations.
6. File operation tests, written from the header without seeing the code.
7. Clipboard and drag-and-drop.
8. Picker, plus a `gdbus` script that calls it once per option.

Biggest modules start first (file operations, picker, sidebar, path bar,
thumbnails); the rest take the slots as those free up.

### Runtime dependencies
GTK4, tumbler (`ffmpeg`, `pdf` USE flags), rsync, udisks, util-linux,
coreutils, fd or plocate. Optional: exiv2, ffmpeg.

### Afterwards
Remove Nemo.

## How agents are used
- **At most 5 agents at a time.** A free slot takes the next job, longest
  first.
- **Parallel agents only on separate modules**, with the headers fixed first
  (step 1), so their work never collides.
- **web-fetch agents** for docs lookups (GTK4, portal specs).
- **Local models (typhon)** for bulk drafting: docs, summaries of long test
  logs. Not for C code.
- **opencode (agent-bridge)** as an independent reviewer of the picker and the
  file operations.
- **`/code-review`** on every step's diff before you test it.
- **Not agents:** layout and feel judgement. That's yours.

## Open questions
- Script format of any existing Nemo actions (only if you want them migrated
  to `.desktop` custom actions).
