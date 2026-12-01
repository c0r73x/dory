#!/usr/bin/env bash
# Interactive test of Dory's org.freedesktop.impl.portal.FileChooser backend.
#
# Start the backend first:  ./build/src/dory --portal
# Then run this script.  Each call opens a picker and waits for you to
# accept or cancel it; the (response, results) reply is printed.
# Response 0 = success, 1 = cancelled, 2 = other.
#
# Usage: tests/picker-test.sh [TEST...]   (default: all tests)
set -u

DEST=org.freedesktop.impl.portal.desktop.dory
OBJ=/org/freedesktop/portal/desktop
IFACE=org.freedesktop.impl.portal.FileChooser
APP_ID=org.example.DoryTest
SEQ=0

# ay literal for gdbus: a nul-terminated byte string.
bytes () {
  printf "b'%s'" "$1"
}

call () {
  local name=$1 method=$2 title=$3 options=$4
  SEQ=$((SEQ + 1))
  local handle=/org/freedesktop/portal/desktop/request/1_1/dorytest$SEQ
  echo "== $name: $method $options"
  gdbus call --session --timeout 3600 --dest "$DEST" --object-path "$OBJ" \
    --method "$IFACE.$method" "$handle" "$APP_ID" "" "$title" "$options"
  echo
}

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
touch "$TMP/existing.txt" "$TMP/a.txt"

FILTERS="[('Images', [(uint32 0, '*.png'), (uint32 0, '*.jpg'), (uint32 1, 'image/*')]), ('Text', [(uint32 1, 'text/plain')]), ('All files', [(uint32 0, '*')])]"
CHOICES="[('encoding', 'Encoding', [('utf8', 'Unicode (UTF-8)'), ('latin15', 'Western')], 'latin15'), ('reencode', 'Reencode', @a(ss) [], 'true')]"

t_open ()        { call open OpenFile "Open a file" "{}"; }
t_multiple ()    { call multiple OpenFile "Open several files" "{'multiple': <true>}"; }
t_directory ()   { call directory OpenFile "Pick a folder" "{'directory': <true>}"; }
t_filters ()     { call filters OpenFile "Filters, Text current" \
                     "{'filters': <$FILTERS>, 'current_filter': <('Text', [(uint32 1, 'text/plain')])>}"; }
t_onefilter ()   { call onefilter OpenFile "Only current_filter (*.txt)" \
                     "{'current_filter': <('Text files', [(uint32 0, '*.txt')])>}"; }
t_choices ()     { call choices OpenFile "Choices" "{'choices': <$CHOICES>}"; }
t_accept ()      { call accept_label OpenFile "Custom accept label" "{'accept_label': <'_Import'>}"; }
t_modal ()       { call modal OpenFile "Not modal" "{'modal': <false>}"; }
t_save ()        { call save SaveFile "Save (current_name)" "{'current_name': <'Untitled document.txt'>}"; }
t_savefolder ()  { call save_folder SaveFile "Save in $TMP" \
                     "{'current_name': <'new.txt'>, 'current_folder': <$(bytes "$TMP")>}"; }
t_savefile ()    { call save_file SaveFile "Save over existing.txt" \
                     "{'current_file': <$(bytes "$TMP/existing.txt")>, 'filters': <$FILTERS>, 'choices': <$CHOICES>}"; }
t_savefiles ()   { call save_files SaveFiles "Save a.txt, b.txt" \
                     "{'current_folder': <$(bytes "$TMP")>, 'files': <[$(bytes a.txt), $(bytes b.txt)]>}"; }

ALL=(open multiple directory filters onefilter choices accept modal save savefolder savefile savefiles)
TESTS=("$@")
[ ${#TESTS[@]} -eq 0 ] && TESTS=("${ALL[@]}")

for t in "${TESTS[@]}"; do
  if ! declare -F "t_$t" >/dev/null; then
    echo "Unknown test $t (have: ${ALL[*]})" >&2
    exit 1
  fi
  "t_$t"
done
