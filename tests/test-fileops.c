/* test-fileops.c: black-box tests for the file operations engine.
 *
 * Written from the contract in src/fileops.h (and src/util.h) only, without
 * looking at the implementation.  Every case works in a fresh temporary tree
 * made with g_dir_make_tmp() (plus, for cross-filesystem cases, one more in
 * /dev/shm or $XDG_RUNTIME_DIR) and removes it afterwards.  The suite runs
 * with G_TEST_OPTION_ISOLATE_DIRS, so trashing goes to a throw-away
 * $XDG_DATA_HOME/Trash, never the user's real trash.
 */
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib/gstdio.h>
#include <gio/gio.h>

#include "fileops.h"
#include "util.h"

#define GUARD_SECONDS 60
#define BIG_FILE_SIZE ((gsize) 200 * 1024 * 1024)
#define SAMPLE_MTIME ((time_t) 981158400) /* 2001-02-03 00:00:00 UTC */

static GThread *main_thread;
static char *other_fs_candidates[2];

/* Like g_assert_true() but with a printf-style message. */
#define check(cond, ...)                                                    \
  G_STMT_START                                                              \
  {                                                                         \
    if (!(cond))                                                            \
      {                                                                     \
        g_autofree char *check_msg_ = g_strdup_printf (__VA_ARGS__);        \
        g_assertion_message (G_LOG_DOMAIN, __FILE__, __LINE__, G_STRFUNC,   \
                             check_msg_);                                   \
      }                                                                     \
  }                                                                         \
  G_STMT_END

/* ------------------------------------------------------------------------ */
/* Temporary trees                                                          */

typedef struct
{
  GFile *root;
  char *path;
} Tree;

static void
tree_init (Tree *t)
{
  g_autoptr(GError) error = NULL;

  t->path = g_dir_make_tmp ("dory-test-XXXXXX", &error);
  g_assert_no_error (error);
  t->root = g_file_new_for_path (t->path);
}

/* Plain GIO recursive delete; never follows symlinks. */
static void
delete_recursive (GFile *file)
{
  g_autoptr(GFileInfo) info = NULL;
  g_autoptr(GError) error = NULL;

  info = g_file_query_info (file, G_FILE_ATTRIBUTE_STANDARD_TYPE,
                            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
  if (info == NULL)
    return;

  if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
    {
      g_autofree char *path = g_file_get_path (file);
      g_autoptr(GFileEnumerator) children = NULL;

      g_chmod (path, 0700);  /* tests make read-only folders */
      children = g_file_enumerate_children (file, G_FILE_ATTRIBUTE_STANDARD_NAME,
                                            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                            NULL, NULL);
      while (children != NULL)
        {
          GFileInfo *child_info = NULL;
          GFile *child = NULL;

          if (!g_file_enumerator_iterate (children, &child_info, &child, NULL, NULL)
              || child_info == NULL)
            break;
          delete_recursive (child);
        }
    }

  if (!g_file_delete (file, NULL, &error))
    g_test_message ("cleanup failed: %s", error->message);
}

static void
tree_clear (Tree *t)
{
  g_autofree char *base = NULL;

  if (t->path == NULL)
    return;
  base = g_path_get_basename (t->path);
  /* Only ever remove what tree_init()/other_fs_init() created. */
  g_assert_true (g_str_has_prefix (base, "dory-test-"));
  delete_recursive (t->root);
  g_clear_object (&t->root);
  g_clear_pointer (&t->path, g_free);
}

/* A temp dir on a filesystem other than @ref's, or FALSE. */
static gboolean
other_fs_init (Tree *other, const Tree *ref)
{
  GStatBuf ref_st;

  g_assert_cmpint (g_stat (ref->path, &ref_st), ==, 0);
  for (guint i = 0; i < G_N_ELEMENTS (other_fs_candidates); i++)
    {
      GStatBuf st;
      char *tmpl;

      if (other_fs_candidates[i] == NULL
          || g_stat (other_fs_candidates[i], &st) != 0
          || st.st_dev == ref_st.st_dev)
        continue;
      tmpl = g_build_filename (other_fs_candidates[i], "dory-test-XXXXXX", NULL);
      if (g_mkdtemp (tmpl) == NULL)
        {
          g_free (tmpl);
          continue;
        }
      other->path = tmpl;
      other->root = g_file_new_for_path (tmpl);
      return TRUE;
    }
  return FALSE;
}

/* ------------------------------------------------------------------------ */
/* File helpers                                                             */

static char *
join (const char *dir, const char *rel)
{
  return g_build_filename (dir, rel, NULL);
}

static GFile *
file_at (const char *dir, const char *rel)
{
  g_autofree char *path = join (dir, rel);
  return g_file_new_for_path (path);
}

static void
put_file_len (const char *dir, const char *rel, const char *contents, gssize len)
{
  g_autofree char *path = join (dir, rel);
  g_autofree char *parent = g_path_get_dirname (path);
  g_autoptr(GError) error = NULL;

  g_assert_cmpint (g_mkdir_with_parents (parent, 0755), ==, 0);
  g_file_set_contents (path, contents, len, &error);
  g_assert_no_error (error);
}

static void
put_file (const char *dir, const char *rel, const char *contents)
{
  put_file_len (dir, rel, contents, -1);
}

static void
put_dir (const char *dir, const char *rel)
{
  g_autofree char *path = join (dir, rel);
  g_assert_cmpint (g_mkdir_with_parents (path, 0755), ==, 0);
}

static void
put_link (const char *dir, const char *rel, const char *target)
{
  g_autofree char *path = join (dir, rel);
  g_assert_cmpint (symlink (target, path), ==, 0);
}

/* Contents of dir/rel, or NULL when it cannot be read. */
static char *
get_file (const char *dir, const char *rel)
{
  g_autofree char *path = join (dir, rel);
  char *contents = NULL;

  if (!g_file_get_contents (path, &contents, NULL, NULL))
    return NULL;
  return contents;
}

static gboolean
exists (const char *dir, const char *rel)
{
  g_autofree char *path = join (dir, rel);
  GStatBuf st;
  return g_lstat (path, &st) == 0;
}

static gboolean
is_symlink (const char *dir, const char *rel)
{
  g_autofree char *path = join (dir, rel);
  GStatBuf st;
  return g_lstat (path, &st) == 0 && S_ISLNK (st.st_mode);
}

static gboolean
is_dir (const char *dir, const char *rel)
{
  g_autofree char *path = join (dir, rel);
  GStatBuf st;
  return g_lstat (path, &st) == 0 && S_ISDIR (st.st_mode);
}

static void
set_attrs (const char *dir, const char *rel, mode_t mode)
{
  g_autofree char *path = join (dir, rel);
  struct timespec times[2] = { { SAMPLE_MTIME, 0 }, { SAMPLE_MTIME, 0 } };

  g_assert_cmpint (g_chmod (path, mode), ==, 0);
  g_assert_cmpint (utimensat (AT_FDCWD, path, times, 0), ==, 0);
}

static void
set_mtime (const char *dir, const char *rel)
{
  g_autofree char *path = join (dir, rel);
  struct timespec times[2] = { { SAMPLE_MTIME, 0 }, { SAMPLE_MTIME, 0 } };

  g_assert_cmpint (utimensat (AT_FDCWD, path, times, 0), ==, 0);
}

/* dir/
 *   a.txt              0640
 *   dir/               0750
 *     f1.txt           0600
 *     link -> f1.txt
 *     emptydir/        0711
 *     sub/             0700
 *       f2.bin         0755, contains NUL bytes
 *       empty          0644, zero length
 * Every file and folder gets mtime SAMPLE_MTIME.  Building it twice gives
 * two identical trees. */
static void
build_sample (const char *dir)
{
  put_dir (dir, "");
  put_file (dir, "a.txt", "alpha\n");
  put_dir (dir, "dir/sub");
  put_dir (dir, "dir/emptydir");
  put_file (dir, "dir/f1.txt", "one\n");
  put_file_len (dir, "dir/sub/f2.bin", "\0\1\2bin\0\377", 8);
  put_file (dir, "dir/sub/empty", "");
  put_link (dir, "dir/link", "f1.txt");

  set_attrs (dir, "a.txt", 0640);
  set_attrs (dir, "dir/f1.txt", 0600);
  set_attrs (dir, "dir/sub/f2.bin", 0755);
  set_attrs (dir, "dir/sub/empty", 0644);
  set_attrs (dir, "dir/sub", 0700);
  set_attrs (dir, "dir/emptydir", 0711);
  set_attrs (dir, "dir", 0750);
}

static int
compare_names (gconstpointer a, gconstpointer b)
{
  return strcmp (*(const char *const *) a, *(const char *const *) b);
}

/* Sorted child names of @path joined with '/' (cannot occur in names). */
static char *
list_names (const char *path)
{
  g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func (g_free);
  g_autoptr(GDir) dir = g_dir_open (path, 0, NULL);
  const char *name;

  if (dir == NULL)
    return g_strdup ("<not a readable folder>");
  while ((name = g_dir_read_name (dir)) != NULL)
    g_ptr_array_add (names, g_strescape (name, NULL));
  g_ptr_array_sort (names, compare_names);
  g_ptr_array_add (names, NULL);
  return g_strjoinv ("/", (char **) names->pdata);
}

/* @actual is a faithful copy of @expected: same type, contents, symlink
 * targets, children, and with @attrs also permission bits and mtime. */
static void
assert_same_tree (const char *expected, const char *actual, gboolean attrs)
{
  GStatBuf e, a;

  check (g_lstat (expected, &e) == 0, "expected path %s missing", expected);
  check (g_lstat (actual, &a) == 0, "%s missing (should match %s)", actual, expected);
  check ((e.st_mode & S_IFMT) == (a.st_mode & S_IFMT),
         "%s has file type %o, expected %o", actual,
         (unsigned) (a.st_mode & S_IFMT), (unsigned) (e.st_mode & S_IFMT));

  if (S_ISLNK (e.st_mode))
    {
      g_autofree char *te = g_file_read_link (expected, NULL);
      g_autofree char *ta = g_file_read_link (actual, NULL);
      check (g_strcmp0 (te, ta) == 0, "symlink %s -> %s, expected -> %s", actual, ta, te);
      return;
    }

  if (attrs)
    {
      check ((e.st_mode & 07777) == (a.st_mode & 07777),
             "%s has mode %04o, expected %04o", actual,
             (unsigned) (a.st_mode & 07777), (unsigned) (e.st_mode & 07777));
      check (e.st_mtime == a.st_mtime, "%s has mtime %lld, expected %lld", actual,
             (long long) a.st_mtime, (long long) e.st_mtime);
    }

  if (S_ISREG (e.st_mode))
    {
      g_autofree char *ce = NULL;
      g_autofree char *ca = NULL;
      gsize le = 0, la = 0;

      g_assert_true (g_file_get_contents (expected, &ce, &le, NULL));
      check (g_file_get_contents (actual, &ca, &la, NULL), "cannot read %s", actual);
      check (le == la && memcmp (ce, ca, le) == 0, "contents of %s differ from %s",
             actual, expected);
    }
  else if (S_ISDIR (e.st_mode))
    {
      g_autofree char *ne = list_names (expected);
      g_autofree char *na = list_names (actual);
      g_autoptr(GDir) dir = NULL;
      const char *name;

      check (g_strcmp0 (ne, na) == 0, "%s contains [%s], expected [%s]", actual, na, ne);
      dir = g_dir_open (expected, 0, NULL);
      g_assert_nonnull (dir);
      while ((name = g_dir_read_name (dir)) != NULL)
        {
          g_autofree char *ce = join (expected, name);
          g_autofree char *ca = join (actual, name);
          assert_same_tree (ce, ca, attrs);
        }
    }
}

static void
snapshot_into (GString *out, const char *root, const char *rel)
{
  g_autofree char *path = join (root, rel);
  g_autofree char *esc = g_strescape (rel, NULL);
  GStatBuf st;

  if (g_lstat (path, &st) != 0)
    return;
  g_string_append_printf (out, "%s:%o:%lld:%04o\n", esc, (unsigned) (st.st_mode & S_IFMT),
                          S_ISDIR (st.st_mode) ? 0LL : (long long) st.st_size,
                          (unsigned) (st.st_mode & 07777));
  if (S_ISDIR (st.st_mode))
    {
      g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func (g_free);
      g_autoptr(GDir) dir = g_dir_open (path, 0, NULL);
      const char *name;

      while (dir != NULL && (name = g_dir_read_name (dir)) != NULL)
        g_ptr_array_add (names, g_strdup (name));
      g_ptr_array_sort (names, compare_names);
      for (guint i = 0; i < names->len; i++)
        {
          g_autofree char *child = *rel ? g_build_filename (rel, names->pdata[i], NULL)
                                        : g_strdup (names->pdata[i]);
          snapshot_into (out, root, child);
        }
    }
}

/* Every path below @root with type, size and mode, sorted. */
static char *
snapshot (const char *root)
{
  GString *out = g_string_new (NULL);
  snapshot_into (out, root, "");
  return g_string_free (out, FALSE);
}

static GList *
sources_in (const char *dir, ...) G_GNUC_NULL_TERMINATED;

/* GList of GFile* for the NULL-terminated names inside @dir. */
static GList *
sources_in (const char *dir, ...)
{
  GList *list = NULL;
  const char *name;
  va_list ap;

  va_start (ap, dir);
  while ((name = va_arg (ap, const char *)) != NULL)
    list = g_list_append (list, file_at (dir, name));
  va_end (ap);
  return list;
}

/* dory_job_get_results() == exactly @dir/@names (any order). */
static void
assert_results (DoryJob *job, const char *dir, const char *const *names)
{
  g_autoptr(GPtrArray) got = g_ptr_array_new_with_free_func (g_free);
  g_autoptr(GPtrArray) want = g_ptr_array_new_with_free_func (g_free);
  g_autofree char *got_s = NULL;
  g_autofree char *want_s = NULL;

  for (GList *l = dory_job_get_results (job); l != NULL; l = l->next)
    {
      g_autofree char *path = g_file_get_path (l->data);
      GStatBuf st;

      check (path != NULL && g_lstat (path, &st) == 0, "result %s does not exist", path);
      g_ptr_array_add (got, g_strescape (path ? path : "(null)", NULL));
    }
  for (guint i = 0; names[i] != NULL; i++)
    {
      g_autofree char *path = join (dir, names[i]);
      g_ptr_array_add (want, g_strescape (path, NULL));
    }
  g_ptr_array_sort (got, compare_names);
  g_ptr_array_sort (want, compare_names);
  g_ptr_array_add (got, NULL);
  g_ptr_array_add (want, NULL);
  got_s = g_strjoinv ("\n", (char **) got->pdata);
  want_s = g_strjoinv ("\n", (char **) want->pdata);
  g_assert_cmpstr (got_s, ==, want_s);
}

#define NAMES(...) ((const char *const[]) { __VA_ARGS__, NULL })
#define NO_NAMES ((const char *const[]) { NULL })

/* ------------------------------------------------------------------------ */
/* Running jobs                                                             */

typedef struct
{
  GMainLoop *loop;
  GAsyncResult *result;
  gboolean timed_out;
} Waiter;

static void
job_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  Waiter *w = user_data;

  g_assert_true (g_thread_self () == main_thread);
  w->result = g_object_ref (result);
  g_main_loop_quit (w->loop);
}

static gboolean
waiter_timeout (gpointer user_data)
{
  Waiter *w = user_data;

  w->timed_out = TRUE;
  g_main_loop_quit (w->loop);
  return G_SOURCE_REMOVE;
}

static void
wait_for_result (Waiter *w, guint seconds)
{
  guint id;

  if (w->result != NULL)
    return;
  w->timed_out = FALSE;
  id = g_timeout_add_seconds (seconds, waiter_timeout, w);
  g_main_loop_run (w->loop);
  if (!w->timed_out)
    g_source_remove (id);
}

static DoryJob *
job_new (DoryJobKind kind, GList *sources, const char *dest_dir)
{
  g_autoptr(GFile) dest = dest_dir ? g_file_new_for_path (dest_dir) : NULL;
  DoryJob *job = dory_job_new (kind, sources, dest);

  g_assert_nonnull (job);
  g_assert_cmpint (dory_job_get_kind (job), ==, kind);
  return job;
}

/* Runs @job to completion on a nested main loop (default main context).
 * A job that does not finish within GUARD_SECONDS is cancelled and the test
 * aborts instead of hanging. */
static gboolean
run_job (DoryJob *job, GCancellable *cancellable, GError **error)
{
  g_autoptr(GCancellable) cancel = cancellable ? g_object_ref (cancellable)
                                               : g_cancellable_new ();
  Waiter w = { g_main_loop_new (NULL, FALSE), NULL, FALSE };
  gboolean ok;

  dory_job_run_async (job, cancel, job_done, &w);
  wait_for_result (&w, GUARD_SECONDS);
  if (w.result == NULL)
    {
      g_cancellable_cancel (cancel);
      wait_for_result (&w, 10);
      g_error ("job did not finish within %d s (%s)", GUARD_SECONDS,
               w.result ? "it stopped after cancelling" : "it ignored cancellation too");
    }
  ok = dory_job_run_finish (job, w.result, error);
  if (error != NULL)
    g_assert_true (ok == (*error == NULL));
  g_object_unref (w.result);
  g_main_loop_unref (w.loop);

  /* Let pending notifications run before the caller inspects the job. */
  while (g_main_context_iteration (NULL, FALSE))
    ;
  return ok;
}

static void
run_ok (DoryJob *job)
{
  g_autoptr(GError) error = NULL;

  run_job (job, NULL, &error);
  g_assert_no_error (error);
}

static void
run_expect_error (DoryJob *job, GQuark domain, int code)
{
  g_autoptr(GError) error = NULL;

  g_assert_false (run_job (job, NULL, &error));
  g_assert_error (error, domain, code);
}

/* ------------------------------------------------------------------------ */
/* dory_fileops_unique_name                                                 */

/* @existing: names to create in a fresh folder ("d:" prefix = folder).
 * @expected: documented result, or NULL when fileops.h does not specify the
 * name (then only uniqueness is checked). */
static void
check_unique_name (const char *const *existing, const char *basename, const char *expected)
{
  Tree t;
  g_autoptr(GFile) result = NULL;
  g_autoptr(GFile) parent = NULL;
  g_autofree char *name = NULL;

  tree_init (&t);
  for (guint i = 0; existing[i] != NULL; i++)
    {
      if (g_str_has_prefix (existing[i], "d:"))
        put_dir (t.path, existing[i] + 2);
      else if (g_str_has_prefix (existing[i], "l:"))
        put_link (t.path, existing[i] + 2, "does-not-exist");
      else
        put_file (t.path, existing[i], "x");
    }

  result = dory_fileops_unique_name (t.root, basename);
  g_assert_nonnull (result);
  parent = g_file_get_parent (result);
  check (parent != NULL && g_file_equal (parent, t.root),
         "unique_name(\"%s\") is not a child of the folder", basename);
  name = g_file_get_basename (result);
  check (!exists (t.path, name), "unique_name(\"%s\") = \"%s\", which exists", basename, name);
  check (g_strcmp0 (name, basename) != 0, "unique_name(\"%s\") returned the taken name", basename);
  if (expected != NULL)
    check (g_strcmp0 (name, expected) == 0,
           "unique_name(\"%s\") = \"%s\", fileops.h documents \"%s\"", basename, name, expected);
  else
    g_test_message ("unique_name(\"%s\") = \"%s\" (format not specified)", basename, name);

  tree_clear (&t);
}

static void
test_unique_name_file (void)
{
  check_unique_name (NAMES ("a.txt"), "a.txt", "a (2).txt");
  check_unique_name (NAMES ("a.txt", "a (2).txt"), "a.txt", "a (3).txt");
  check_unique_name (NAMES ("a.txt", "a (2).txt", "a (3).txt"), "a.txt", "a (4).txt");
  check_unique_name (NAMES ("a.txt", "a (2).txt", "a (3).txt", "a (4).txt", "a (5).txt",
                            "a (6).txt", "a (7).txt", "a (8).txt", "a (9).txt"),
                     "a.txt", "a (10).txt");
  check_unique_name (NAMES ("noext"), "noext", "noext (2)");
  check_unique_name (NAMES ("with space.txt"), "with space.txt", "with space (2).txt");
}

static void
test_unique_name_bumped (void)
{
  check_unique_name (NAMES ("a (2).txt"), "a (2).txt", "a (3).txt");
  check_unique_name (NAMES ("a.txt", "a (2).txt", "a (3).txt"), "a (2).txt", "a (4).txt");
  check_unique_name (NAMES ("a (9).txt"), "a (9).txt", "a (10).txt");
  check_unique_name (NAMES ("d:dir", "d:dir (2)"), "dir (2)", "dir (3)");
}

static void
test_unique_name_folder (void)
{
  check_unique_name (NAMES ("d:dir"), "dir", "dir (2)");
  check_unique_name (NAMES ("d:dir", "d:dir (2)"), "dir", "dir (3)");
  check_unique_name (NAMES ("d:dir", "dir (2)"), "dir", "dir (3)");  /* a file takes the name too */
  check_unique_name (NAMES ("d:my.folder"), "my.folder", NULL);
}

static void
test_unique_name_dotfile (void)
{
  check_unique_name (NAMES (".bashrc"), ".bashrc", ".bashrc (2)");
  check_unique_name (NAMES (".bashrc", ".bashrc (2)"), ".bashrc", ".bashrc (3)");
  check_unique_name (NAMES ("d:.config"), ".config", ".config (2)");
  check_unique_name (NAMES (".config.json"), ".config.json", NULL);
}

static void
test_unique_name_tar (void)
{
  check_unique_name (NAMES ("a.tar.gz"), "a.tar.gz", "a (2).tar.gz");
  check_unique_name (NAMES ("a.tar.gz", "a (2).tar.gz"), "a.tar.gz", "a (3).tar.gz");
  check_unique_name (NAMES ("b.tar.xz"), "b.tar.xz", "b (2).tar.xz");
  check_unique_name (NAMES ("c.tar.bz2"), "c.tar.bz2", "c (2).tar.bz2");
  check_unique_name (NAMES ("a (2).tar.gz"), "a (2).tar.gz", "a (3).tar.gz");
}

static void
test_unique_name_unspecified (void)
{
  /* fileops.h does not say how these are named: uniqueness only. */
  check_unique_name (NAMES ("x.y.z"), "x.y.z", NULL);
  check_unique_name (NAMES ("file."), "file.", NULL);
  check_unique_name (NAMES ("weird (x).txt"), "weird (x).txt", NULL);
  check_unique_name (NAMES ("-dash"), "-dash", NULL);
  check_unique_name (NAMES ("new\nline.txt"), "new\nline.txt", NULL);
  check_unique_name (NAMES ("l:dangling"), "dangling", NULL);
}

static void
test_unique_name_dangling_symlink (void)
{
  /* "a (2).txt" is a dangling symlink.  The header does not say whether
   * that name counts as existing; find_conflicts uses lstat semantics, so
   * report (not fail) when unique_name hands out the symlink's name. */
  Tree t;
  g_autoptr(GFile) result = NULL;
  g_autofree char *name = NULL;

  tree_init (&t);
  put_file (t.path, "a.txt", "x");
  put_link (t.path, "a (2).txt", "nowhere");
  result = dory_fileops_unique_name (t.root, "a.txt");
  name = g_file_get_basename (result);
  if (exists (t.path, name))
    g_test_message ("NOTE: unique_name(\"a.txt\") returned \"%s\", a dangling symlink "
                    "(lstat: exists); KEEP_BOTH would then write over that symlink", name);
  else
    g_test_message ("unique_name(\"a.txt\") with dangling \"a (2).txt\" = \"%s\"", name);
  tree_clear (&t);
}

/* ------------------------------------------------------------------------ */
/* dory_fileops_same_filesystem                                             */

static void
test_same_fs_same_dir (void)
{
  Tree t;
  g_autoptr(GFile) a = NULL;
  g_autoptr(GFile) sub = NULL;
  g_autoptr(GFile) missing = NULL;

  tree_init (&t);
  put_file (t.path, "a.txt", "x");
  put_dir (t.path, "sub");
  a = file_at (t.path, "a.txt");
  sub = file_at (t.path, "sub");
  missing = file_at (t.path, "sub/not/yet/there");

  g_assert_true (dory_fileops_same_filesystem (a, sub));
  g_assert_true (dory_fileops_same_filesystem (sub, a));
  g_assert_true (dory_fileops_same_filesystem (t.root, t.root));
  g_assert_true (dory_fileops_same_filesystem (a, missing));
  g_assert_true (dory_fileops_same_filesystem (missing, t.root));
  tree_clear (&t);
}

static void
test_same_fs_cross (void)
{
  Tree t, o = { 0 };
  g_autoptr(GFile) a = NULL;
  g_autoptr(GFile) oa = NULL;
  g_autoptr(GFile) missing = NULL;
  g_autoptr(GFile) omissing = NULL;

  tree_init (&t);
  if (!other_fs_init (&o, &t))
    {
      tree_clear (&t);
      g_test_skip ("no second filesystem (/dev/shm, $XDG_RUNTIME_DIR)");
      return;
    }
  put_file (t.path, "a.txt", "x");
  put_file (o.path, "a.txt", "x");
  a = file_at (t.path, "a.txt");
  oa = file_at (o.path, "a.txt");
  missing = file_at (t.path, "nope/deeper");
  omissing = file_at (o.path, "nope/deeper");

  g_assert_false (dory_fileops_same_filesystem (a, oa));
  g_assert_false (dory_fileops_same_filesystem (t.root, o.root));
  g_assert_false (dory_fileops_same_filesystem (a, omissing));
  g_assert_false (dory_fileops_same_filesystem (missing, omissing));
  g_assert_true (dory_fileops_same_filesystem (oa, omissing));
  tree_clear (&o);
  tree_clear (&t);
}

/* ------------------------------------------------------------------------ */
/* dory_fileops_find_conflicts                                              */

static DoryConflict *
find_conflict (GPtrArray *conflicts, const char *basename)
{
  for (guint i = 0; i < conflicts->len; i++)
    {
      DoryConflict *c = conflicts->pdata[i];
      g_autofree char *name = g_file_get_basename (c->source);
      if (g_strcmp0 (name, basename) == 0)
        return c;
    }
  return NULL;
}

static void
assert_conflict (GPtrArray *conflicts, const char *src_dir, const char *dest_dir,
                 const char *name, gboolean source_is_dir, gboolean dest_is_dir)
{
  DoryConflict *c = find_conflict (conflicts, name);
  g_autoptr(GFile) src = file_at (src_dir, name);
  g_autoptr(GFile) dest = file_at (dest_dir, name);

  check (c != NULL, "no conflict reported for %s", name);
  g_assert_true (g_file_equal (c->source, src));
  g_assert_true (g_file_equal (c->dest, dest));
  check (c->source_is_dir == source_is_dir, "%s: source_is_dir = %d", name, c->source_is_dir);
  check (c->dest_is_dir == dest_is_dir, "%s: dest_is_dir = %d", name, c->dest_is_dir);
}

static void
test_find_conflicts_basic (void)
{
  Tree t;
  g_autofree char *s = NULL;
  g_autofree char *d = NULL;
  g_autoptr(GPtrArray) conflicts = NULL;
  g_autoptr(GFile) dest = NULL;
  GList *sources;

  tree_init (&t);
  s = join (t.path, "src");
  d = join (t.path, "dst");
  put_dir (s, "b");
  put_dir (d, "b");
  put_file (s, "a.txt", "new");
  put_file (s, "c.txt", "new");
  put_file (s, "d.txt", "new");
  put_file (s, "e", "new");
  put_dir (s, "f");
  put_file (d, "a.txt", "old");
  put_dir (d, "c.txt");
  put_link (d, "e", "dangling-target");
  put_file (d, "f", "a file where the source has a folder");
  put_file (d, "unrelated", "x");

  sources = sources_in (s, "a.txt", "b", "c.txt", "d.txt", "e", "f", NULL);
  dest = g_file_new_for_path (d);
  conflicts = dory_fileops_find_conflicts (sources, dest);
  g_assert_nonnull (conflicts);
  g_assert_cmpuint (conflicts->len, ==, 5);
  assert_conflict (conflicts, s, d, "a.txt", FALSE, FALSE);
  assert_conflict (conflicts, s, d, "b", TRUE, TRUE);
  assert_conflict (conflicts, s, d, "c.txt", FALSE, TRUE);
  assert_conflict (conflicts, s, d, "e", FALSE, FALSE);  /* dangling symlink counts */
  assert_conflict (conflicts, s, d, "f", TRUE, FALSE);
  g_assert_null (find_conflict (conflicts, "d.txt"));

  dory_file_list_free (sources);
  tree_clear (&t);
}

static void
test_find_conflicts_none (void)
{
  Tree t;
  g_autofree char *s = NULL;
  g_autofree char *d = NULL;
  g_autoptr(GPtrArray) conflicts = NULL;
  g_autoptr(GPtrArray) empty = NULL;
  g_autoptr(GFile) dest = NULL;
  GList *sources;

  tree_init (&t);
  s = join (t.path, "src");
  d = join (t.path, "dst");
  put_file (s, "a.txt", "x");
  put_dir (d, "");
  sources = sources_in (s, "a.txt", NULL);
  dest = g_file_new_for_path (d);
  conflicts = dory_fileops_find_conflicts (sources, dest);
  g_assert_nonnull (conflicts);
  g_assert_cmpuint (conflicts->len, ==, 0);

  empty = dory_fileops_find_conflicts (NULL, dest);
  g_assert_nonnull (empty);
  g_assert_cmpuint (empty->len, ==, 0);

  dory_file_list_free (sources);
  tree_clear (&t);
}

static void
test_find_conflicts_same_dir (void)
{
  Tree t;
  g_autofree char *s = NULL;
  g_autofree char *o = NULL;
  g_autoptr(GPtrArray) conflicts = NULL;
  g_autoptr(GFile) dest = NULL;
  GList *sources;

  tree_init (&t);
  s = join (t.path, "src");
  o = join (t.path, "other");
  put_file (s, "a.txt", "x");
  put_dir (s, "dir");
  put_file (s, "b.txt", "old");
  put_file (o, "b.txt", "new");

  /* a.txt and dir are copied into their own parent: not conflicts.  b.txt
   * comes from another folder and collides with src/b.txt. */
  sources = sources_in (s, "a.txt", "dir", NULL);
  sources = g_list_append (sources, file_at (o, "b.txt"));
  dest = g_file_new_for_path (s);
  conflicts = dory_fileops_find_conflicts (sources, dest);
  g_assert_nonnull (conflicts);
  g_assert_cmpuint (conflicts->len, ==, 1);
  assert_conflict (conflicts, o, s, "b.txt", FALSE, FALSE);

  dory_file_list_free (sources);
  tree_clear (&t);
}

/* ------------------------------------------------------------------------ */
/* New folder, rename                                                       */

static void
test_new_folder (void)
{
  Tree t;
  g_autoptr(GFile) out = NULL;
  g_autoptr(GFile) out2 = NULL;
  g_autoptr(GFile) expected = NULL;
  g_autoptr(GError) error = NULL;

  tree_init (&t);
  g_assert_true (dory_fileops_new_folder (t.root, "New Folder", &out, &error));
  g_assert_no_error (error);
  expected = file_at (t.path, "New Folder");
  g_assert_nonnull (out);
  g_assert_true (g_file_equal (out, expected));
  g_assert_true (is_dir (t.path, "New Folder"));

  g_assert_false (dory_fileops_new_folder (t.root, "New Folder", &out2, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS);
  tree_clear (&t);
}

static void
test_rename (void)
{
  Tree t;
  g_autoptr(GFile) a = NULL;
  g_autoptr(GFile) out = NULL;
  g_autoptr(GFile) expected = NULL;
  g_autoptr(GError) error = NULL;
  g_autofree char *before = NULL;
  g_autofree char *after = NULL;
  g_autofree char *contents = NULL;
  const char *bad[] = { "x/y", "", ".", "..", "/abs" };

  tree_init (&t);
  put_file (t.path, "a.txt", "A");
  put_file (t.path, "b.txt", "B");
  put_dir (t.path, "dir/inner");

  a = file_at (t.path, "a.txt");
  g_assert_true (dory_fileops_rename (a, "c.txt", &out, &error));
  g_assert_no_error (error);
  expected = file_at (t.path, "c.txt");
  g_assert_true (g_file_equal (out, expected));
  g_assert_false (exists (t.path, "a.txt"));
  contents = get_file (t.path, "c.txt");
  g_assert_cmpstr (contents, ==, "A");

  /* Taken name. */
  before = snapshot (t.path);
  g_clear_object (&out);
  g_assert_false (dory_fileops_rename (expected, "b.txt", &out, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS);
  g_clear_error (&error);
  g_clear_object (&out);
  after = snapshot (t.path);
  g_assert_cmpstr (before, ==, after);

  /* Invalid names. */
  for (guint i = 0; i < G_N_ELEMENTS (bad); i++)
    {
      g_autofree char *now = NULL;

      check (!dory_fileops_rename (expected, bad[i], &out, &error),
             "rename to \"%s\" succeeded", bad[i]);
      check (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME),
             "rename to \"%s\": expected G_IO_ERROR_INVALID_FILENAME, got %s", bad[i],
             error ? error->message : "no error");
      g_clear_error (&error);
      g_clear_object (&out);
      now = snapshot (t.path);
      g_assert_cmpstr (before, ==, now);
    }

  /* Folders rename too. */
  {
    g_autoptr(GFile) dir = file_at (t.path, "dir");
    g_assert_true (dory_fileops_rename (dir, "-renamed dir", &out, &error));
    g_assert_no_error (error);
    g_assert_true (is_dir (t.path, "-renamed dir/inner"));
  }
  tree_clear (&t);
}

/* ------------------------------------------------------------------------ */
/* COPY                                                                     */

typedef struct
{
  Tree t;
  char *src;
  char *dst;
  char *ref;
} Fixture;

static void
fixture_init (Fixture *f)
{
  tree_init (&f->t);
  f->src = join (f->t.path, "src");
  f->dst = join (f->t.path, "dst");
  f->ref = join (f->t.path, "ref");
  put_dir (f->dst, "");
}

static void
fixture_clear (Fixture *f)
{
  tree_clear (&f->t);
  g_clear_pointer (&f->src, g_free);
  g_clear_pointer (&f->dst, g_free);
  g_clear_pointer (&f->ref, g_free);
}

static void
assert_same (const char *dir1, const char *dir2, const char *rel, gboolean attrs)
{
  g_autofree char *p1 = join (dir1, rel);
  g_autofree char *p2 = join (dir2, rel);
  assert_same_tree (p1, p2, attrs);
}

static void
test_copy_file (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  GList *sources;

  fixture_init (&f);
  build_sample (f.src);
  build_sample (f.ref);
  sources = sources_in (f.src, "a.txt", NULL);
  job = job_new (DORY_JOB_COPY, sources, f.dst);
  dory_file_list_free (sources);  /* not consumed: the job keeps its own copy */
  run_ok (job);

  assert_same (f.src, f.dst, "a.txt", TRUE);
  assert_same (f.ref, f.src, "a.txt", TRUE);  /* source untouched */
  assert_results (job, f.dst, NAMES ("a.txt"));
  fixture_clear (&f);
}

static void
test_copy_folder_nested (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  GList *sources;

  fixture_init (&f);
  build_sample (f.src);
  build_sample (f.ref);
  sources = sources_in (f.src, "dir", "a.txt", NULL);
  job = job_new (DORY_JOB_COPY, sources, f.dst);
  run_ok (job);

  assert_same (f.src, f.dst, "dir", TRUE);
  assert_same (f.src, f.dst, "a.txt", TRUE);
  assert_same (f.ref, f.src, "dir", TRUE);
  g_assert_true (is_symlink (f.dst, "dir/link"));
  assert_results (job, f.dst, NAMES ("dir", "a.txt"));
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_copy_symlink (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autofree char *abs_target = NULL;
  GList *sources;

  fixture_init (&f);
  build_sample (f.src);
  abs_target = join (f.src, "a.txt");
  put_link (f.src, "rel-link", "a.txt");
  put_link (f.src, "abs-link", abs_target);
  put_link (f.src, "dangling", "does-not-exist");
  put_link (f.src, "dir-link", "dir");

  sources = sources_in (f.src, "rel-link", "abs-link", "dangling", "dir-link", NULL);
  job = job_new (DORY_JOB_COPY, sources, f.dst);
  run_ok (job);

  g_assert_true (is_symlink (f.dst, "rel-link"));
  g_assert_true (is_symlink (f.dst, "abs-link"));
  g_assert_true (is_symlink (f.dst, "dangling"));
  g_assert_true (is_symlink (f.dst, "dir-link"));  /* not a copy of the folder */
  assert_same (f.src, f.dst, "rel-link", FALSE);
  assert_same (f.src, f.dst, "abs-link", FALSE);
  assert_same (f.src, f.dst, "dangling", FALSE);
  assert_same (f.src, f.dst, "dir-link", FALSE);
  assert_results (job, f.dst, NAMES ("rel-link", "abs-link", "dangling", "dir-link"));
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static const char *const odd_names[] = {
  "with spaces.txt",
  "-leading-dash.txt",
  "-r",
  "--",
  "new\nline.txt",
  "tab\there",
  "quote's \"dq\" $HOME `id` ;&|.txt",
  "glob*?[a].txt",
  "back\\slash",
  "latin1-\xe9.txt",
  "-dash dir",
  NULL,
};

static void
build_odd (const char *dir)
{
  for (guint i = 0; odd_names[i] != NULL; i++)
    {
      if (g_str_has_suffix (odd_names[i], "dir"))
        {
          g_autofree char *inner = g_build_filename (odd_names[i], "-f", NULL);
          put_dir (dir, odd_names[i]);
          put_file (dir, inner, odd_names[i]);
        }
      else
        put_file (dir, odd_names[i], odd_names[i]);
    }
}

static GList *
odd_sources (const char *dir)
{
  GList *list = NULL;

  for (guint i = 0; odd_names[i] != NULL; i++)
    list = g_list_append (list, file_at (dir, odd_names[i]));
  return list;
}

static void
test_copy_odd_names (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  GList *sources;

  fixture_init (&f);
  build_odd (f.src);
  sources = odd_sources (f.src);
  job = job_new (DORY_JOB_COPY, sources, f.dst);
  run_ok (job);

  for (guint i = 0; odd_names[i] != NULL; i++)
    assert_same (f.src, f.dst, odd_names[i], FALSE);
  assert_same_tree (f.src, f.dst, FALSE);  /* nothing extra */
  assert_results (job, f.dst, odd_names);
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_copy_same_folder_keeps_both (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autoptr(DoryJob) job2 = NULL;
  g_autofree char *contents = NULL;
  GList *sources;

  fixture_init (&f);
  build_sample (f.src);
  build_sample (f.ref);
  put_file (f.src, "b.txt", "bee");
  put_file (f.src, "b (2).txt", "bee two");

  /* Default conflict action (SKIP) does not matter: always keep both. */
  sources = sources_in (f.src, "a.txt", "b.txt", "dir", NULL);
  job = job_new (DORY_JOB_COPY, sources, f.src);
  run_ok (job);
  dory_file_list_free (sources);

  assert_same (f.ref, f.src, "a.txt", TRUE);
  assert_same (f.ref, f.src, "dir", TRUE);
  {
    g_autofree char *a2 = join (f.src, "a (2).txt");
    g_autofree char *a = join (f.ref, "a.txt");
    g_autofree char *dir2 = join (f.src, "dir (2)");
    g_autofree char *dir = join (f.ref, "dir");
    assert_same_tree (a, a2, FALSE);
    assert_same_tree (dir, dir2, FALSE);
  }
  contents = get_file (f.src, "b (3).txt");
  g_assert_cmpstr (contents, ==, "bee");
  g_clear_pointer (&contents, g_free);
  contents = get_file (f.src, "b (2).txt");
  g_assert_cmpstr (contents, ==, "bee two");
  assert_results (job, f.src, NAMES ("a (2).txt", "b (3).txt", "dir (2)"));

  /* Even with REPLACE as the default, copying into the parent keeps both. */
  sources = sources_in (f.src, "a.txt", NULL);
  job2 = job_new (DORY_JOB_COPY, sources, f.src);
  dory_job_set_default_conflict_action (job2, DORY_CONFLICT_REPLACE);
  run_ok (job2);
  dory_file_list_free (sources);
  assert_same (f.ref, f.src, "a.txt", TRUE);
  g_clear_pointer (&contents, g_free);
  contents = get_file (f.src, "a (3).txt");
  g_assert_cmpstr (contents, ==, "alpha\n");
  assert_results (job2, f.src, NAMES ("a (3).txt"));
  fixture_clear (&f);
}

static void
check_into_itself (DoryJobKind kind, gboolean force_rsync)
{
  Fixture f;
  g_autofree char *before = NULL;
  const char *dests[] = { "dir", "dir/sub", "dir/emptydir" };

  fixture_init (&f);
  build_sample (f.src);
  before = snapshot (f.t.path);

  for (guint i = 0; i < G_N_ELEMENTS (dests); i++)
    {
      g_autoptr(DoryJob) job = NULL;
      g_autofree char *dest = join (f.src, dests[i]);
      g_autofree char *after = NULL;
      GList *sources;

      /* a.txt is fine on its own, but the job must fail before touching
       * anything at all. */
      sources = sources_in (f.src, "a.txt", "dir", NULL);
      job = job_new (kind, sources, dest);
      dory_job_set_force_rsync (job, force_rsync);
      dory_job_set_default_conflict_action (job, DORY_CONFLICT_KEEP_BOTH);
      run_expect_error (job, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
      after = snapshot (f.t.path);
      g_assert_cmpstr (before, ==, after);
      assert_results (job, dest, NO_NAMES);
      dory_file_list_free (sources);
    }

  /* A sibling whose name starts with the folder's name is not inside it. */
  {
    g_autoptr(DoryJob) job = NULL;
    g_autofree char *dest = join (f.src, "dir2");
    GList *sources = sources_in (f.src, "dir", NULL);

    put_dir (f.src, "dir2");
    build_sample (f.ref);
    job = job_new (kind, sources, dest);
    dory_job_set_force_rsync (job, force_rsync);
    run_ok (job);
    {
      g_autofree char *expected = join (f.ref, "dir");
      g_autofree char *actual = join (dest, "dir");
      assert_same_tree (expected, actual, TRUE);
    }
    assert_results (job, dest, NAMES ("dir"));
    dory_file_list_free (sources);
  }
  fixture_clear (&f);
}

static void
test_copy_into_itself (void)
{
  check_into_itself (DORY_JOB_COPY, FALSE);
}

static void
test_move_into_itself (void)
{
  check_into_itself (DORY_JOB_MOVE, FALSE);
}

static void
test_move_into_itself_rsync (void)
{
  check_into_itself (DORY_JOB_MOVE, TRUE);
}

static void
test_copy_partial_failure (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autoptr(GError) error = NULL;
  GList *sources;

  fixture_init (&f);
  build_sample (f.src);
  sources = sources_in (f.src, "missing.txt", "a.txt", "dir", NULL);
  job = job_new (DORY_JOB_COPY, sources, f.dst);
  g_assert_false (run_job (job, NULL, &error));
  g_assert_nonnull (error);
  g_test_message ("missing source: %s", error->message);
  assert_same (f.src, f.dst, "a.txt", TRUE);
  assert_same (f.src, f.dst, "dir", TRUE);
  g_assert_false (exists (f.dst, "missing.txt"));
  assert_results (job, f.dst, NAMES ("a.txt", "dir"));
  dory_file_list_free (sources);
  fixture_clear (&f);
}

/* ------------------------------------------------------------------------ */
/* MOVE                                                                     */

static void
check_move (const char *dst, gboolean force_rsync)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  GList *sources;

  fixture_init (&f);
  if (dst == NULL)
    dst = f.dst;
  build_sample (f.src);
  build_sample (f.ref);
  put_file (f.src, "-moved\nfile.txt", "odd");
  put_file (f.ref, "-moved\nfile.txt", "odd");
  set_mtime (f.src, "");
  set_mtime (f.ref, "");

  sources = sources_in (f.src, "a.txt", "dir", "-moved\nfile.txt", NULL);
  job = job_new (DORY_JOB_MOVE, sources, dst);
  dory_job_set_force_rsync (job, force_rsync);
  run_ok (job);

  g_assert_false (exists (f.src, "a.txt"));
  g_assert_false (exists (f.src, "dir"));
  g_assert_false (exists (f.src, "-moved\nfile.txt"));
  assert_same (f.ref, dst, "a.txt", TRUE);
  assert_same (f.ref, dst, "dir", TRUE);
  assert_same (f.ref, dst, "-moved\nfile.txt", FALSE);
  assert_results (job, dst, NAMES ("a.txt", "dir", "-moved\nfile.txt"));
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_move_same_fs (void)
{
  check_move (NULL, FALSE);
}

static void
test_move_force_rsync (void)
{
  check_move (NULL, TRUE);
}

static void
test_move_cross_fs (void)
{
  Tree probe, o = { 0 };

  tree_init (&probe);
  if (!other_fs_init (&o, &probe))
    {
      tree_clear (&probe);
      g_test_skip ("no second filesystem (/dev/shm, $XDG_RUNTIME_DIR)");
      return;
    }
  tree_clear (&probe);
  check_move (o.path, FALSE);
  tree_clear (&o);
}

static void
test_move_onto_itself (void)
{
  Fixture f;
  g_autofree char *before = NULL;
  g_autofree char *after = NULL;

  fixture_init (&f);
  build_sample (f.src);
  before = snapshot (f.t.path);

  for (int rsync = 0; rsync <= 1; rsync++)
    {
      g_autoptr(DoryJob) job = NULL;
      GList *sources = sources_in (f.src, "a.txt", "dir", NULL);

      job = job_new (DORY_JOB_MOVE, sources, f.src);
      dory_job_set_force_rsync (job, rsync);
      dory_job_set_default_conflict_action (job, DORY_CONFLICT_REPLACE);
      run_ok (job);
      g_clear_pointer (&after, g_free);
      after = snapshot (f.t.path);
      g_assert_cmpstr (before, ==, after);
      dory_file_list_free (sources);
    }
  build_sample (f.ref);
  assert_same (f.ref, f.src, "dir", TRUE);
  assert_same (f.ref, f.src, "a.txt", TRUE);
  fixture_clear (&f);
}

static void
test_move_cross_fs_failure_keeps_source (void)
{
  Fixture f;
  Tree o = { 0 };
  g_autoptr(DoryJob) job = NULL;
  g_autoptr(GError) error = NULL;
  g_autofree char *ro = NULL;
  GList *sources;

  if (geteuid () == 0)
    {
      g_test_skip ("running as root: read-only folders are writable");
      return;
    }
  fixture_init (&f);
  if (!other_fs_init (&o, &f.t))
    {
      fixture_clear (&f);
      g_test_skip ("no second filesystem (/dev/shm, $XDG_RUNTIME_DIR)");
      return;
    }
  build_sample (f.src);
  build_sample (f.ref);
  ro = join (o.path, "read-only");
  put_dir (o.path, "read-only");
  g_assert_cmpint (g_chmod (ro, 0555), ==, 0);

  sources = sources_in (f.src, "a.txt", "dir", NULL);
  job = job_new (DORY_JOB_MOVE, sources, ro);
  g_assert_false (run_job (job, NULL, &error));
  g_assert_nonnull (error);
  g_test_message ("move into read-only folder: %s", error->message);

  /* rsync failed, so the sources must still be there, intact. */
  assert_same (f.ref, f.src, "a.txt", TRUE);
  assert_same (f.ref, f.src, "dir", TRUE);
  g_assert_false (exists (ro, "a.txt"));
  assert_results (job, ro, NO_NAMES);

  dory_file_list_free (sources);
  tree_clear (&o);
  fixture_clear (&f);
}

/* ------------------------------------------------------------------------ */
/* Conflicts                                                                */

/* src/a.txt = "new", dst/a.txt = "old". */
static void
conflict_setup (Fixture *f)
{
  fixture_init (f);
  put_file (f->src, "a.txt", "new");
  put_file (f->dst, "a.txt", "old");
}

static void
assert_contents (const char *dir, const char *rel, const char *expected)
{
  g_autofree char *contents = get_file (dir, rel);
  check (g_strcmp0 (contents, expected) == 0, "%s/%s contains \"%s\", expected \"%s\"",
         dir, rel, contents ? contents : "(unreadable)", expected ? expected : "(nothing)");
}

static void
check_conflict_skip (gboolean explicit_action)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autofree char *before = NULL;
  g_autofree char *after = NULL;
  GList *sources;

  conflict_setup (&f);
  before = snapshot (f.dst);
  sources = sources_in (f.src, "a.txt", NULL);
  job = job_new (DORY_JOB_COPY, sources, f.dst);
  if (explicit_action)
    {
      /* Matched with g_file_equal: a different GFile for the same path. */
      g_autoptr(GFile) other = file_at (f.src, "a.txt");
      dory_job_set_default_conflict_action (job, DORY_CONFLICT_REPLACE);
      dory_job_set_conflict_action (job, other, DORY_CONFLICT_SKIP);
    }
  run_ok (job);

  after = snapshot (f.dst);
  g_assert_cmpstr (before, ==, after);
  assert_contents (f.dst, "a.txt", "old");
  assert_contents (f.src, "a.txt", "new");
  assert_results (job, f.dst, NO_NAMES);
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_conflict_skip (void)
{
  check_conflict_skip (TRUE);
}

static void
test_conflict_default_is_skip (void)
{
  check_conflict_skip (FALSE);
}

static void
test_conflict_replace_file (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autoptr(GFile) other = NULL;
  GList *sources;

  conflict_setup (&f);
  set_attrs (f.src, "a.txt", 0600);
  sources = sources_in (f.src, "a.txt", NULL);
  job = job_new (DORY_JOB_COPY, sources, f.dst);
  other = file_at (f.src, "a.txt");
  dory_job_set_conflict_action (job, other, DORY_CONFLICT_REPLACE);
  run_ok (job);

  assert_same (f.src, f.dst, "a.txt", TRUE);
  assert_contents (f.dst, "a.txt", "new");
  g_assert_false (exists (f.dst, "a (2).txt"));
  assert_results (job, f.dst, NAMES ("a.txt"));
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
check_replace_folder_merges (DoryJobKind kind, gboolean force_rsync)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  GList *sources;

  fixture_init (&f);
  put_file (f.src, "dir/shared.txt", "new");
  put_file (f.src, "dir/extra.txt", "extra");
  put_file (f.src, "dir/sub/deep.txt", "deep");
  put_file (f.dst, "dir/shared.txt", "old");
  put_file (f.dst, "dir/keep.txt", "keep");
  put_file (f.dst, "dir/sub/other.txt", "other");

  sources = sources_in (f.src, "dir", NULL);
  job = job_new (kind, sources, f.dst);
  dory_job_set_force_rsync (job, force_rsync);
  dory_job_set_default_conflict_action (job, DORY_CONFLICT_REPLACE);
  run_ok (job);

  assert_contents (f.dst, "dir/shared.txt", "new");
  assert_contents (f.dst, "dir/extra.txt", "extra");
  assert_contents (f.dst, "dir/sub/deep.txt", "deep");
  assert_contents (f.dst, "dir/keep.txt", "keep");
  assert_contents (f.dst, "dir/sub/other.txt", "other");
  g_assert_false (exists (f.dst, "dir (2)"));
  if (kind == DORY_JOB_MOVE)
    g_assert_false (exists (f.src, "dir"));
  else
    assert_contents (f.src, "dir/shared.txt", "new");
  assert_results (job, f.dst, NAMES ("dir"));
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_conflict_replace_folder_merges (void)
{
  check_replace_folder_merges (DORY_JOB_COPY, FALSE);
}

static void
test_conflict_move_replace_folder_merges (void)
{
  check_replace_folder_merges (DORY_JOB_MOVE, FALSE);
}

static void
test_conflict_move_replace_folder_merges_rsync (void)
{
  check_replace_folder_merges (DORY_JOB_MOVE, TRUE);
}

static void
check_replace_type_change (DoryJobKind kind)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  GList *sources;

  fixture_init (&f);
  put_file (f.src, "thing/f.txt", "inside");   /* folder replaces a file */
  put_file (f.dst, "thing", "a file");
  put_file (f.src, "thing2", "now a file");    /* file replaces a folder */
  put_file (f.dst, "thing2/old/deep.txt", "x");

  sources = sources_in (f.src, "thing", "thing2", NULL);
  job = job_new (kind, sources, f.dst);
  dory_job_set_default_conflict_action (job, DORY_CONFLICT_REPLACE);
  run_ok (job);

  g_assert_true (is_dir (f.dst, "thing"));
  assert_contents (f.dst, "thing/f.txt", "inside");
  g_assert_false (is_dir (f.dst, "thing2"));
  assert_contents (f.dst, "thing2", "now a file");
  assert_results (job, f.dst, NAMES ("thing", "thing2"));
  if (kind == DORY_JOB_MOVE)
    {
      g_assert_false (exists (f.src, "thing"));
      g_assert_false (exists (f.src, "thing2"));
    }
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_conflict_replace_type_change (void)
{
  check_replace_type_change (DORY_JOB_COPY);
}

static void
test_conflict_move_replace_type_change (void)
{
  check_replace_type_change (DORY_JOB_MOVE);
}

static void
test_conflict_replace_dangling_symlink (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autofree char *target = NULL;
  GList *sources;

  conflict_setup (&f);
  {
    g_autofree char *old = join (f.dst, "a.txt");
    g_assert_cmpint (g_unlink (old), ==, 0);
  }
  target = join (f.t.path, "outside-target.txt");
  put_link (f.dst, "a.txt", target);

  sources = sources_in (f.src, "a.txt", NULL);
  job = job_new (DORY_JOB_COPY, sources, f.dst);
  dory_job_set_default_conflict_action (job, DORY_CONFLICT_REPLACE);
  run_ok (job);

  g_assert_false (is_symlink (f.dst, "a.txt"));
  assert_contents (f.dst, "a.txt", "new");
  check (!g_file_test (target, G_FILE_TEST_EXISTS),
         "REPLACE wrote through the destination symlink to %s", target);
  assert_results (job, f.dst, NAMES ("a.txt"));
  dory_file_list_free (sources);
  fixture_clear (&f);
}

/* Replacing a symlink to a folder replaces the link; rsync must not follow
 * it and write into the folder it points to. */
static void
check_replace_symlink_to_dir (DoryJobKind kind)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autofree char *outside = NULL;
  GList *sources;

  conflict_setup (&f);
  {
    g_autofree char *old = join (f.dst, "a.txt");
    g_assert_cmpint (g_unlink (old), ==, 0);
  }
  put_dir (f.t.path, "outside");
  outside = join (f.t.path, "outside");
  put_link (f.dst, "a.txt", outside);

  sources = sources_in (f.src, "a.txt", NULL);
  job = job_new (kind, sources, f.dst);
  dory_job_set_force_rsync (job, TRUE);
  dory_job_set_default_conflict_action (job, DORY_CONFLICT_REPLACE);
  run_ok (job);

  g_assert_false (is_symlink (f.dst, "a.txt"));
  assert_contents (f.dst, "a.txt", "new");
  check (!exists (outside, "a.txt"), "REPLACE wrote into the symlinked folder %s", outside);
  assert_results (job, f.dst, NAMES ("a.txt"));
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_conflict_replace_symlink_to_dir (void)
{
  check_replace_symlink_to_dir (DORY_JOB_COPY);
}

static void
test_conflict_move_replace_symlink_to_dir (void)
{
  check_replace_symlink_to_dir (DORY_JOB_MOVE);
}

/* "link/dir" into "real/dir/sub" where link -> real: the same folder under
 * another path is still the folder itself. */
static void
check_into_itself_via_symlink (DoryJobKind kind)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autofree char *before = NULL;
  g_autofree char *after = NULL;
  g_autofree char *dest = NULL;
  g_autofree char *via = NULL;
  GList *sources;

  fixture_init (&f);
  build_sample (f.src);
  put_link (f.t.path, "via", f.src);
  via = join (f.t.path, "via");
  dest = join (f.src, "dir/sub");
  before = snapshot (f.t.path);

  sources = sources_in (via, "dir", NULL);
  job = job_new (kind, sources, dest);
  dory_job_set_force_rsync (job, TRUE);
  run_expect_error (job, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
  after = snapshot (f.t.path);
  g_assert_cmpstr (before, ==, after);
  assert_results (job, dest, NO_NAMES);
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_copy_into_itself_via_symlink (void)
{
  check_into_itself_via_symlink (DORY_JOB_COPY);
}

static void
test_move_into_itself_via_symlink (void)
{
  check_into_itself_via_symlink (DORY_JOB_MOVE);
}

static void
check_keep_both (DoryJobKind kind)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autoptr(GFile) a = NULL;
  g_autoptr(GFile) dir = NULL;
  GList *sources;

  conflict_setup (&f);
  build_sample (f.ref);
  put_dir (f.src, "");
  {
    /* src/dir = sample dir, dst/dir has unrelated contents */
    g_autofree char *sdir = join (f.src, "x");
    g_autofree char *from = join (sdir, "dir");
    g_autofree char *to = join (f.src, "dir");
    build_sample (sdir);
    g_assert_cmpint (g_rename (from, to), ==, 0);
  }
  put_file (f.dst, "dir/mine.txt", "mine");

  sources = sources_in (f.src, "a.txt", "dir", NULL);
  job = job_new (kind, sources, f.dst);
  a = file_at (f.src, "a.txt");
  dir = file_at (f.src, "dir");
  dory_job_set_conflict_action (job, a, DORY_CONFLICT_KEEP_BOTH);
  dory_job_set_conflict_action (job, dir, DORY_CONFLICT_KEEP_BOTH);
  run_ok (job);

  assert_contents (f.dst, "a.txt", "old");
  assert_contents (f.dst, "a (2).txt", "new");
  assert_contents (f.dst, "dir/mine.txt", "mine");
  {
    g_autofree char *d = join (f.dst, "dir");
    g_autofree char *n = list_names (d);
    g_assert_cmpstr (n, ==, "mine.txt");
  }
  {
    g_autofree char *expected = join (f.ref, "dir");
    g_autofree char *actual = join (f.dst, "dir (2)");
    assert_same_tree (expected, actual, TRUE);
  }
  assert_results (job, f.dst, NAMES ("a (2).txt", "dir (2)"));
  if (kind == DORY_JOB_MOVE)
    {
      g_assert_false (exists (f.src, "a.txt"));
      g_assert_false (exists (f.src, "dir"));
    }
  else
    assert_contents (f.src, "a.txt", "new");
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_conflict_keep_both (void)
{
  check_keep_both (DORY_JOB_COPY);
}

static void
test_conflict_move_keep_both (void)
{
  check_keep_both (DORY_JOB_MOVE);
}

static void
test_conflict_per_source_overrides_default (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autoptr(GFile) a = NULL;
  g_autoptr(GFile) b = NULL;
  GList *sources;

  fixture_init (&f);
  put_file (f.src, "a.txt", "new a");
  put_file (f.src, "b.txt", "new b");
  put_file (f.src, "c.txt", "new c");
  put_file (f.src, "d.txt", "new d");   /* no conflict */
  put_file (f.dst, "a.txt", "old a");
  put_file (f.dst, "b.txt", "old b");
  put_file (f.dst, "c.txt", "old c");

  sources = sources_in (f.src, "a.txt", "b.txt", "c.txt", "d.txt", NULL);
  job = job_new (DORY_JOB_COPY, sources, f.dst);
  a = file_at (f.src, "a.txt");
  b = file_at (f.src, "b.txt");
  dory_job_set_conflict_action (job, a, DORY_CONFLICT_SKIP);
  dory_job_set_conflict_action (job, b, DORY_CONFLICT_KEEP_BOTH);
  dory_job_set_default_conflict_action (job, DORY_CONFLICT_REPLACE);
  run_ok (job);

  assert_contents (f.dst, "a.txt", "old a");
  assert_contents (f.dst, "b.txt", "old b");
  assert_contents (f.dst, "b (2).txt", "new b");
  assert_contents (f.dst, "c.txt", "new c");
  assert_contents (f.dst, "d.txt", "new d");
  g_assert_false (exists (f.dst, "a (2).txt"));
  g_assert_false (exists (f.dst, "c (2).txt"));
  assert_results (job, f.dst, NAMES ("b (2).txt", "c.txt", "d.txt"));
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_conflict_move_skip_keeps_source (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  GList *sources;

  conflict_setup (&f);
  put_file (f.src, "b.txt", "moved");
  sources = sources_in (f.src, "a.txt", "b.txt", NULL);
  job = job_new (DORY_JOB_MOVE, sources, f.dst);
  run_ok (job);   /* default: SKIP */

  assert_contents (f.dst, "a.txt", "old");
  assert_contents (f.src, "a.txt", "new");  /* skipped, so not deleted */
  assert_contents (f.dst, "b.txt", "moved");
  g_assert_false (exists (f.src, "b.txt"));
  assert_results (job, f.dst, NAMES ("b.txt"));
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
check_move_replace_file (gboolean force_rsync)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  GList *sources;

  conflict_setup (&f);
  sources = sources_in (f.src, "a.txt", NULL);
  job = job_new (DORY_JOB_MOVE, sources, f.dst);
  dory_job_set_force_rsync (job, force_rsync);
  dory_job_set_default_conflict_action (job, DORY_CONFLICT_REPLACE);
  run_ok (job);

  assert_contents (f.dst, "a.txt", "new");
  g_assert_false (exists (f.src, "a.txt"));
  assert_results (job, f.dst, NAMES ("a.txt"));
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_conflict_move_replace_file (void)
{
  check_move_replace_file (FALSE);
}

static void
test_conflict_move_replace_file_rsync (void)
{
  check_move_replace_file (TRUE);
}

/* ------------------------------------------------------------------------ */
/* Cancel                                                                   */

typedef struct
{
  GCancellable *cancellable;
  gboolean cancelled;
  double fraction_at_cancel;
  guint timeout_id;
  gint64 cancelled_at;
} CancelCtx;

static void
cancel_now (CancelCtx *c, double fraction)
{
  if (c->cancelled)
    return;
  c->cancelled = TRUE;
  c->fraction_at_cancel = fraction;
  c->cancelled_at = g_get_monotonic_time ();
  g_cancellable_cancel (c->cancellable);
}

static void
cancel_on_progress (GObject *object, GParamSpec *pspec, gpointer user_data)
{
  double fraction = dory_job_get_fraction (DORY_JOB (object));

  if (fraction > 0.0 && fraction < 1.0)
    cancel_now (user_data, fraction);
}

static gboolean
cancel_on_timeout (gpointer user_data)
{
  CancelCtx *c = user_data;

  c->timeout_id = 0;
  cancel_now (c, -2);
  return G_SOURCE_REMOVE;
}

static gboolean
write_big_file (const char *path, gsize size, GError **error)
{
  g_autoptr(GFile) file = g_file_new_for_path (path);
  g_autoptr(GFileOutputStream) out = NULL;
  g_autofree guint8 *buf = NULL;
  const gsize chunk = 1024 * 1024;

  out = g_file_replace (file, NULL, FALSE, G_FILE_CREATE_NONE, NULL, error);
  if (out == NULL)
    return FALSE;
  buf = g_malloc (chunk);
  for (gsize i = 0; i < chunk; i++)
    buf[i] = (guint8) (i * 31 + 7);
  for (gsize done = 0; done < size; done += chunk)
    {
      memcpy (buf, &done, sizeof done);  /* every chunk differs */
      if (!g_output_stream_write_all (G_OUTPUT_STREAM (out), buf, MIN (chunk, size - done),
                                      NULL, NULL, error))
        return FALSE;
    }
  return g_output_stream_close (G_OUTPUT_STREAM (out), NULL, error);
}

static void
test_cancel_large_copy (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileInfo) fs = NULL;
  g_autoptr(GCancellable) cancellable = g_cancellable_new ();
  g_autofree char *big = NULL;
  g_autofree char *leftover = NULL;
  CancelCtx c = { cancellable, FALSE, 0, 0, 0 };
  GStatBuf st;
  gboolean ok, source_intact;
  gint64 finished_at;
  GList *sources;

  fixture_init (&f);
  fs = g_file_query_filesystem_info (f.t.root, G_FILE_ATTRIBUTE_FILESYSTEM_FREE, NULL, NULL);
  if (fs == NULL
      || g_file_info_get_attribute_uint64 (fs, G_FILE_ATTRIBUTE_FILESYSTEM_FREE)
         < 3 * BIG_FILE_SIZE + 64 * 1024 * 1024)
    {
      fixture_clear (&f);
      g_test_skip ("not enough free space for a 200 MB file");
      return;
    }
  put_dir (f.src, "");
  big = join (f.src, "big.bin");
  if (!write_big_file (big, BIG_FILE_SIZE, &error))
    {
      g_test_message ("cannot write test file: %s", error->message);
      fixture_clear (&f);
      g_test_skip ("cannot write the 200 MB test file");
      return;
    }

  sources = sources_in (f.src, "big.bin", NULL);
  job = job_new (DORY_JOB_COPY, sources, f.dst);
  g_signal_connect (job, "notify::fraction", G_CALLBACK (cancel_on_progress), &c);
  c.timeout_id = g_timeout_add (100, cancel_on_timeout, &c);
  ok = run_job (job, cancellable, &error);
  finished_at = g_get_monotonic_time ();
  if (c.timeout_id != 0)
    g_source_remove (c.timeout_id);
  g_signal_handlers_disconnect_by_data (job, &c);

  source_intact = g_stat (big, &st) == 0 && (gsize) st.st_size == BIG_FILE_SIZE;
  leftover = snapshot (f.dst);
  g_test_message ("cancelled at fraction %.3f (-2 = by timer), finished %.0f ms later; "
                  "destination after cancel:\n%s",
                  c.fraction_at_cancel,
                  c.cancelled ? (finished_at - c.cancelled_at) / 1000.0 : -1.0, leftover);
  dory_file_list_free (sources);
  fixture_clear (&f);  /* clean up the 400 MB before asserting */

  g_assert_true (source_intact);
  if (ok)
    {
      g_test_skip ("the copy finished before the cancellation reached it");
      return;
    }
  g_assert_true (c.cancelled);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  check (finished_at - c.cancelled_at < 5 * G_USEC_PER_SEC,
         "job took %.1f s to stop after cancel", (finished_at - c.cancelled_at) / 1e6);
}

static void
test_cancel_before_start (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autoptr(GError) error = NULL;
  g_autoptr(GCancellable) cancellable = g_cancellable_new ();
  GList *sources;

  fixture_init (&f);
  build_sample (f.src);
  sources = sources_in (f.src, "a.txt", "dir", NULL);
  job = job_new (DORY_JOB_COPY, sources, f.dst);
  g_cancellable_cancel (cancellable);
  g_assert_false (run_job (job, cancellable, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  dory_file_list_free (sources);
  fixture_clear (&f);
}

/* ------------------------------------------------------------------------ */
/* TRASH                                                                    */

static void
test_trash (void)
{
  Tree t;
  g_autoptr(DoryJob) job = NULL;
  g_autoptr(GError) error = NULL;
  g_autofree char *name = NULL;
  g_autofree char *dir_name = NULL;
  g_autofree char *dir_inner = NULL;
  g_autofree char *trash = NULL;
  g_autofree char *files = NULL;
  g_autofree char *info = NULL;
  g_autofree char *info_name = NULL;
  g_autofree char *info_dir_name = NULL;
  g_autofree char *trashed_contents = NULL;
  g_autofree char *trashed_inner = NULL;
  GStatBuf home_st, tree_st;
  gboolean ok, file_gone, dir_gone, info_file, info_dir;
  GList *sources;

  tree_init (&t);
  /* The isolated dirs live below the GLib test temp dir; create them. */
  if (g_str_has_prefix (g_get_home_dir (), g_get_tmp_dir ()))
    g_mkdir_with_parents (g_get_home_dir (), 0700);
  if (g_str_has_prefix (g_get_user_data_dir (), g_get_tmp_dir ()))
    g_mkdir_with_parents (g_get_user_data_dir (), 0700);
  /* g_file_trash() uses the home trash only on the home filesystem; the
   * isolated $HOME lives in the temp dir.  Anything else would trash into
   * a .Trash-$UID at the top of a real filesystem: refuse that. */
  if (g_stat (g_get_home_dir (), &home_st) != 0
      || g_stat (t.path, &tree_st) != 0
      || home_st.st_dev != tree_st.st_dev
      || !g_str_has_prefix (g_get_user_data_dir (), g_get_tmp_dir ()))
    {
      g_test_message ("home %s, data %s, tmp %s, tree %s", g_get_home_dir (),
                      g_get_user_data_dir (), g_get_tmp_dir (), t.path);
      tree_clear (&t);
      g_test_skip ("isolated home trash is not on the temp filesystem");
      return;
    }

  name = g_strdup_printf ("dory-test-trash-%08x%08x", g_random_int (), g_random_int ());
  dir_name = g_strconcat (name, "-dir", NULL);
  dir_inner = g_build_filename (dir_name, "inner.txt", NULL);
  put_file (t.path, name, "trash me");
  put_dir (t.path, dir_name);
  put_file (t.path, dir_inner, "inner");

  trash = g_build_filename (g_get_user_data_dir (), "Trash", NULL);
  files = g_build_filename (trash, "files", NULL);
  info = g_build_filename (trash, "info", NULL);
  info_name = g_strconcat (name, ".trashinfo", NULL);
  info_dir_name = g_strconcat (dir_name, ".trashinfo", NULL);

  sources = sources_in (t.path, name, dir_name, NULL);
  job = job_new (DORY_JOB_TRASH, sources, NULL);
  ok = run_job (job, NULL, &error);
  dory_file_list_free (sources);

  if (!ok && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
    {
      tree_clear (&t);
      g_test_skip ("trash not supported here");
      return;
    }

  file_gone = !exists (t.path, name);
  dir_gone = !exists (t.path, dir_name);
  trashed_contents = get_file (files, name);
  trashed_inner = get_file (files, dir_inner);
  info_file = exists (info, info_name);
  info_dir = exists (info, info_dir_name);

  /* Remove exactly what this test put in the trash. */
  {
    const char *const in_files[] = { name, dir_name };
    const char *const in_info[] = { info_name, info_dir_name };

    for (guint i = 0; i < G_N_ELEMENTS (in_files); i++)
      {
        g_autoptr(GFile) gf = file_at (files, in_files[i]);
        g_autoptr(GFile) gi = file_at (info, in_info[i]);
        delete_recursive (gf);
        delete_recursive (gi);
      }
  }
  tree_clear (&t);

  g_assert_no_error (error);
  g_assert_true (ok);
  g_assert_true (file_gone);
  g_assert_true (dir_gone);
  g_assert_cmpstr (trashed_contents, ==, "trash me");
  g_assert_cmpstr (trashed_inner, ==, "inner");
  g_assert_true (info_file);
  g_assert_true (info_dir);
}

/* ------------------------------------------------------------------------ */
/* DELETE                                                                   */

static void
test_delete_nested (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autofree char *outside = NULL;
  GList *sources;

  fixture_init (&f);
  build_sample (f.src);
  put_file (f.src, "dir/sub/deeper/deepest/x.txt", "x");
  put_file (f.t.path, "outside/keep.txt", "keep");
  outside = join (f.t.path, "outside");
  put_link (f.src, "dir/sub/to-outside", outside);
  /* No read-only folders here: DELETE is documented as `rm -rf`, which
   * cannot empty a folder without write permission either. */

  sources = sources_in (f.src, "dir", "a.txt", NULL);
  job = job_new (DORY_JOB_DELETE, sources, NULL);
  run_ok (job);
  dory_file_list_free (sources);

  g_assert_false (exists (f.src, "dir"));
  g_assert_false (exists (f.src, "a.txt"));
  g_assert_true (is_dir (f.src, ""));
  assert_contents (f.t.path, "outside/keep.txt", "keep");
  fixture_clear (&f);
}

static void
test_delete_dash_names (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autofree char *names = NULL;
  GList *sources;

  fixture_init (&f);
  put_file (f.src, "-f", "dash");
  put_file (f.src, "--help", "dash dash");
  put_file (f.src, "-rf dir/-i", "inside");
  put_file (f.src, "new\nline", "nl");
  put_file (f.src, "bystander", "stay");

  sources = sources_in (f.src, "-f", "--help", "-rf dir", "new\nline", NULL);
  job = job_new (DORY_JOB_DELETE, sources, NULL);
  run_ok (job);
  dory_file_list_free (sources);

  names = list_names (f.src);
  g_assert_cmpstr (names, ==, "bystander");
  fixture_clear (&f);
}

static void
test_delete_symlink_to_dir (void)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autofree char *target = NULL;
  GList *sources;

  fixture_init (&f);
  put_file (f.t.path, "target/precious.txt", "precious");
  target = join (f.t.path, "target");
  put_dir (f.src, "");
  put_link (f.src, "link", target);

  sources = sources_in (f.src, "link", NULL);
  job = job_new (DORY_JOB_DELETE, sources, NULL);
  run_ok (job);
  dory_file_list_free (sources);

  g_assert_false (exists (f.src, "link"));
  assert_contents (f.t.path, "target/precious.txt", "precious");
  fixture_clear (&f);
}

/* ------------------------------------------------------------------------ */
/* Progress and properties                                                  */

typedef struct
{
  GArray *fractions;
  gboolean saw_running;
  guint off_thread;
} Progress;

static void
on_fraction (GObject *object, GParamSpec *pspec, gpointer user_data)
{
  Progress *p = user_data;
  double fraction = dory_job_get_fraction (DORY_JOB (object));

  if (g_thread_self () != main_thread)
    p->off_thread++;
  g_array_append_val (p->fractions, fraction);
}

static void
on_running (GObject *object, GParamSpec *pspec, gpointer user_data)
{
  Progress *p = user_data;

  if (g_thread_self () != main_thread)
    p->off_thread++;
  if (dory_job_get_running (DORY_JOB (object)))
    p->saw_running = TRUE;
}

static void
check_progress (DoryJobKind kind, gboolean force_rsync)
{
  Fixture f;
  g_autoptr(DoryJob) job = NULL;
  g_autoptr(GError) error = NULL;
  g_autofree char *big = NULL;
  Progress p = { g_array_new (FALSE, FALSE, sizeof (double)), FALSE, 0 };
  double last = -1, final;
  GString *seen = g_string_new (NULL);
  GList *sources;

  fixture_init (&f);
  build_sample (f.src);
  big = join (f.src, "big.bin");
  g_assert_true (write_big_file (big, 48 * 1024 * 1024, NULL));
  for (int i = 0; i < 50; i++)
    {
      g_autofree char *small = g_strdup_printf ("dir/small-%02d", i);
      put_file (f.src, small, small);
    }

  sources = sources_in (f.src, "a.txt", "dir", "big.bin", NULL);
  job = job_new (kind, sources, f.dst);
  dory_job_set_force_rsync (job, force_rsync);
  g_assert_false (dory_job_get_running (job));
  g_signal_connect (job, "notify::fraction", G_CALLBACK (on_fraction), &p);
  g_signal_connect (job, "notify::running", G_CALLBACK (on_running), &p);
  run_job (job, NULL, &error);
  g_assert_no_error (error);
  g_signal_handlers_disconnect_by_data (job, &p);

  for (guint i = 0; i < p.fractions->len; i++)
    {
      double v = g_array_index (p.fractions, double, i);

      g_string_append_printf (seen, " %.3f", v);
      check (v == -1 || (v >= 0.0 && v <= 1.0), "fraction %g out of range", v);
      if (v >= 0.0)
        {
          check (v >= last, "fraction went down from %g to %g (emission %u)", last, v, i);
          last = v;
        }
    }
  g_test_message ("%u fraction notifications:%s", p.fractions->len, seen->str);
  g_string_free (seen, TRUE);

  check (p.off_thread == 0, "%u notify:: emissions off the main thread", p.off_thread);
  final = dory_job_get_fraction (job);
  check (final == -1 || (final >= 0.0 && final <= 1.0), "final fraction %g", final);
  if (final != 1.0)
    g_test_message ("NOTE: fraction after success is %g, not 1.0 (header does not promise 1.0)",
                    final);
  if (!p.saw_running)
    g_test_message ("NOTE: \"running\" never notified as TRUE");
  g_assert_false (dory_job_get_running (job));
  g_test_message ("title: \"%s\"; status: \"%s\"", dory_job_get_title (job),
                  dory_job_get_status_text (job));
  g_assert_true (kind == DORY_JOB_COPY ? exists (f.src, "big.bin") : !exists (f.src, "big.bin"));
  g_assert_true (exists (f.dst, "big.bin"));
  g_assert_true (exists (f.dst, "dir/small-49"));
  if (kind == DORY_JOB_COPY)
    assert_same (f.src, f.dst, "dir", TRUE);

  g_array_unref (p.fractions);
  dory_file_list_free (sources);
  fixture_clear (&f);
}

static void
test_progress_copy (void)
{
  check_progress (DORY_JOB_COPY, FALSE);
}

static void
test_progress_move_rsync (void)
{
  check_progress (DORY_JOB_MOVE, TRUE);
}

static void
test_job_kind (void)
{
  Fixture f;
  GList *sources;
  const DoryJobKind kinds[] = { DORY_JOB_COPY, DORY_JOB_MOVE, DORY_JOB_TRASH, DORY_JOB_DELETE };

  fixture_init (&f);
  put_file (f.src, "a.txt", "x");
  sources = sources_in (f.src, "a.txt", NULL);
  for (guint i = 0; i < G_N_ELEMENTS (kinds); i++)
    {
      gboolean needs_dest = kinds[i] == DORY_JOB_COPY || kinds[i] == DORY_JOB_MOVE;
      g_autoptr(DoryJob) job = job_new (kinds[i], sources, needs_dest ? f.dst : NULL);

      g_assert_false (dory_job_get_running (job));
    }
  dory_file_list_free (sources);
  fixture_clear (&f);
}

/* ------------------------------------------------------------------------ */

int
main (int argc, char **argv)
{
  /* Read before g_test_init() isolates the XDG dirs. */
  other_fs_candidates[0] = g_strdup ("/dev/shm");
  other_fs_candidates[1] = g_strdup (g_getenv ("XDG_RUNTIME_DIR"));
  main_thread = g_thread_self ();

  g_test_init (&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

  g_test_add_func ("/fileops/unique-name/file", test_unique_name_file);
  g_test_add_func ("/fileops/unique-name/bumped", test_unique_name_bumped);
  g_test_add_func ("/fileops/unique-name/folder", test_unique_name_folder);
  g_test_add_func ("/fileops/unique-name/dotfile", test_unique_name_dotfile);
  g_test_add_func ("/fileops/unique-name/tar", test_unique_name_tar);
  g_test_add_func ("/fileops/unique-name/unspecified", test_unique_name_unspecified);
  g_test_add_func ("/fileops/unique-name/dangling-symlink", test_unique_name_dangling_symlink);

  g_test_add_func ("/fileops/same-fs/same-dir", test_same_fs_same_dir);
  g_test_add_func ("/fileops/same-fs/cross", test_same_fs_cross);

  g_test_add_func ("/fileops/find-conflicts/basic", test_find_conflicts_basic);
  g_test_add_func ("/fileops/find-conflicts/none", test_find_conflicts_none);
  g_test_add_func ("/fileops/find-conflicts/same-dir", test_find_conflicts_same_dir);

  g_test_add_func ("/fileops/new-folder", test_new_folder);
  g_test_add_func ("/fileops/rename", test_rename);

  g_test_add_func ("/fileops/copy/file", test_copy_file);
  g_test_add_func ("/fileops/copy/folder-nested", test_copy_folder_nested);
  g_test_add_func ("/fileops/copy/symlink", test_copy_symlink);
  g_test_add_func ("/fileops/copy/odd-names", test_copy_odd_names);
  g_test_add_func ("/fileops/copy/same-folder-keeps-both", test_copy_same_folder_keeps_both);
  g_test_add_func ("/fileops/copy/into-itself", test_copy_into_itself);
  g_test_add_func ("/fileops/copy/partial-failure", test_copy_partial_failure);

  g_test_add_func ("/fileops/move/same-fs", test_move_same_fs);
  g_test_add_func ("/fileops/move/force-rsync", test_move_force_rsync);
  g_test_add_func ("/fileops/move/cross-fs", test_move_cross_fs);
  g_test_add_func ("/fileops/move/onto-itself", test_move_onto_itself);
  g_test_add_func ("/fileops/move/into-itself", test_move_into_itself);
  g_test_add_func ("/fileops/move/into-itself-rsync", test_move_into_itself_rsync);
  g_test_add_func ("/fileops/move/cross-fs-failure-keeps-source",
                   test_move_cross_fs_failure_keeps_source);

  g_test_add_func ("/fileops/conflict/skip", test_conflict_skip);
  g_test_add_func ("/fileops/conflict/default-is-skip", test_conflict_default_is_skip);
  g_test_add_func ("/fileops/conflict/replace-file", test_conflict_replace_file);
  g_test_add_func ("/fileops/conflict/replace-folder-merges", test_conflict_replace_folder_merges);
  g_test_add_func ("/fileops/conflict/replace-type-change", test_conflict_replace_type_change);
  g_test_add_func ("/fileops/conflict/replace-dangling-symlink",
                   test_conflict_replace_dangling_symlink);
  g_test_add_func ("/fileops/conflict/replace-symlink-to-dir",
                   test_conflict_replace_symlink_to_dir);
  g_test_add_func ("/fileops/conflict/move-replace-symlink-to-dir",
                   test_conflict_move_replace_symlink_to_dir);
  g_test_add_func ("/fileops/copy/into-itself-via-symlink", test_copy_into_itself_via_symlink);
  g_test_add_func ("/fileops/move/into-itself-via-symlink", test_move_into_itself_via_symlink);
  g_test_add_func ("/fileops/conflict/keep-both", test_conflict_keep_both);
  g_test_add_func ("/fileops/conflict/per-source-overrides-default",
                   test_conflict_per_source_overrides_default);
  g_test_add_func ("/fileops/conflict/move-skip-keeps-source", test_conflict_move_skip_keeps_source);
  g_test_add_func ("/fileops/conflict/move-replace-file", test_conflict_move_replace_file);
  g_test_add_func ("/fileops/conflict/move-replace-file-rsync", test_conflict_move_replace_file_rsync);
  g_test_add_func ("/fileops/conflict/move-replace-folder-merges",
                   test_conflict_move_replace_folder_merges);
  g_test_add_func ("/fileops/conflict/move-replace-folder-merges-rsync",
                   test_conflict_move_replace_folder_merges_rsync);
  g_test_add_func ("/fileops/conflict/move-replace-type-change",
                   test_conflict_move_replace_type_change);
  g_test_add_func ("/fileops/conflict/move-keep-both", test_conflict_move_keep_both);

  g_test_add_func ("/fileops/cancel/large-copy", test_cancel_large_copy);
  g_test_add_func ("/fileops/cancel/before-start", test_cancel_before_start);

  g_test_add_func ("/fileops/trash", test_trash);

  g_test_add_func ("/fileops/delete/nested", test_delete_nested);
  g_test_add_func ("/fileops/delete/dash-names", test_delete_dash_names);
  g_test_add_func ("/fileops/delete/symlink-to-dir", test_delete_symlink_to_dir);

  g_test_add_func ("/fileops/progress/copy", test_progress_copy);
  g_test_add_func ("/fileops/progress/move-rsync", test_progress_move_rsync);
  g_test_add_func ("/fileops/job/kind", test_job_kind);

  return g_test_run ();
}
