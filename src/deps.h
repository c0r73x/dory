/* deps.h: startup report of missing optional helper programs. */
#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* Prints to stderr which optional programs (rsync, udisksctl, fd, exiv2,
 * a terminal, the tumbler thumbnailer, ...) are missing and what stops
 * working without them.  Prints nothing when all are there.  The tumbler
 * check is asynchronous on @session_bus (may be NULL to skip it). */
void dory_deps_check (GDBusConnection *session_bus);

G_END_DECLS
