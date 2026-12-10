/* git-status.c: git status of a folder's entries, and the git repositories
 * among its subfolders.  See git-status.h. */

#include "config.h"

#include "git-status.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gio/gunixmounts.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct _DoryGitStatus
{
  GHashTable *states;        /* entry name -> GINT_TO_POINTER (DoryGitState) */
  gboolean all_untracked;    /* the folder is inside an untracked one */
  gboolean all_ignored;      /* the folder is, or is inside, an ignored one */
  char *branch;
  int ahead, behind;
  guint n_changed;
  char *git_dir;
};

void
dory_git_status_free (DoryGitStatus *status)
{
  if (status == NULL)
    return;
  g_hash_table_unref (status->states);
  g_free (status->branch);
  g_free (status->git_dir);
  g_free (status);
}

DoryGitState
dory_git_status_lookup (DoryGitStatus *status, const char *name)
{
  g_return_val_if_fail (status != NULL, DORY_GIT_NONE);

  /* Files added with --force inside an ignored folder have their own. */
  DoryGitState state = GPOINTER_TO_INT (g_hash_table_lookup (status->states, name));
  if (state != DORY_GIT_NONE)
    return state;
  if (status->all_ignored)
    return DORY_GIT_IGNORED;
  if (status->all_untracked)
    return DORY_GIT_UNTRACKED;
  return DORY_GIT_NONE;
}

const char *
dory_git_status_get_branch (DoryGitStatus *status)
{
  return status->branch;
}

void
dory_git_status_get_ahead_behind (DoryGitStatus *status, int *ahead, int *behind)
{
  *ahead = status->ahead;
  *behind = status->behind;
}

guint
dory_git_status_get_n_changed (DoryGitStatus *status)
{
  return status->n_changed;
}

const char *
dory_git_status_get_git_dir (DoryGitStatus *status)
{
  return status->git_dir;
}

const char *
dory_git_state_letter (DoryGitState state)
{
  switch (state)
    {
    case DORY_GIT_IGNORED:   return "";   /* these two only ever an emblem */
    case DORY_GIT_TRACKED:   return "";
    case DORY_GIT_UNTRACKED: return "U";
    case DORY_GIT_ADDED:     return "A";
    case DORY_GIT_RENAMED:   return "R";
    case DORY_GIT_MODIFIED:  return "M";
    case DORY_GIT_CONFLICT:  return "!";
    case DORY_GIT_NONE:
    default:                 return "";
    }
}

const char *
dory_git_state_describe (DoryGitState state)
{
  switch (state)
    {
    case DORY_GIT_IGNORED:   return "Ignored";
    case DORY_GIT_TRACKED:   return "Unchanged";
    case DORY_GIT_UNTRACKED: return "Untracked";
    case DORY_GIT_ADDED:     return "Added";
    case DORY_GIT_RENAMED:   return "Renamed";
    case DORY_GIT_MODIFIED:  return "Modified";
    case DORY_GIT_CONFLICT:  return "Conflict";
    case DORY_GIT_NONE:
    default:                 return "";
    }
}

/* ---- running git ------------------------------------------------------- */

/* Runs git in @cwd; its standard output on success.  FALSE without an error
 * when git ran and failed (not a work tree, say). */
static gboolean
run_git (const char         *cwd,
         const char * const *argv,
         GCancellable       *cancellable,
         GBytes            **output,
         GError            **error)
{
  g_autoptr (GSubprocessLauncher) launcher =
    g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
  g_autoptr (GError) local_error = NULL;

  /* Git must find the repository from @cwd alone. */
  g_subprocess_launcher_unsetenv (launcher, "GIT_DIR");
  g_subprocess_launcher_unsetenv (launcher, "GIT_WORK_TREE");
  g_subprocess_launcher_unsetenv (launcher, "GIT_INDEX_FILE");
  g_subprocess_launcher_unsetenv (launcher, "GIT_OBJECT_DIRECTORY");
  g_subprocess_launcher_unsetenv (launcher, "GIT_COMMON_DIR");
  g_subprocess_launcher_set_cwd (launcher, cwd);

  g_autoptr (GSubprocess) proc = g_subprocess_launcher_spawnv (launcher, argv, &local_error);
  if (proc == NULL)
    return FALSE;   /* git cannot run: treated as no repository */
  if (!g_subprocess_communicate (proc, NULL, cancellable, output, NULL, &local_error))
    {
      g_subprocess_force_exit (proc);
      if (g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_propagate_error (error, g_steal_pointer (&local_error));
      return FALSE;
    }
  if (!g_subprocess_get_successful (proc))
    {
      g_clear_pointer (output, g_bytes_unref);
      return FALSE;
    }
  return TRUE;
}

/* ---- status ------------------------------------------------------------ */

static DoryGitState
state_from_xy (char x, char y)
{
  if (y != '.')
    return DORY_GIT_MODIFIED;
  if (x == 'A')
    return DORY_GIT_ADDED;
  if (x == 'R' || x == 'C')
    return DORY_GIT_RENAMED;
  return DORY_GIT_MODIFIED;
}

/* The text after the @n-th space of @record, or NULL. */
static const char *
after_fields (const char *record, int n)
{
  const char *p = record;

  for (int i = 0; i < n; i++)
    {
      p = strchr (p, ' ');
      if (p == NULL)
        return NULL;
      p++;
    }
  return p;
}

/* @path is relative to the top of the work tree, @prefix is the folder's
 * own path there ("" or "sub/dir/"). */
static void
add_path (DoryGitStatus *status, const char *prefix, const char *path, DoryGitState state)
{
  size_t plen = strlen (prefix);

  status->n_changed++;
  if (strncmp (path, prefix, plen) == 0)
    {
      const char *rest = path + plen;
      const char *slash = strchr (rest, '/');

      if (*rest == '\0')
        {
          /* The folder itself: an untracked folder is listed as "dir/". */
          if (state == DORY_GIT_UNTRACKED)
            status->all_untracked = TRUE;
          return;
        }

      g_autofree char *name = slash ? g_strndup (rest, (gsize) (slash - rest)) : g_strdup (rest);
      DoryGitState old = GPOINTER_TO_INT (g_hash_table_lookup (status->states, name));
      if (state > old)
        g_hash_table_insert (status->states, g_steal_pointer (&name), GINT_TO_POINTER (state));
    }
  else if (state == DORY_GIT_UNTRACKED && g_str_has_suffix (path, "/")
           && g_str_has_prefix (prefix, path))
    {
      /* An untracked folder above this one. */
      status->all_untracked = TRUE;
    }
}

/* An ignored path ("! path" record).  Marks only the entry that matches
 * itself: a folder holding ignored files is not ignored.  Not counted as
 * changed. */
static void
add_ignored (DoryGitStatus *status, const char *prefix, const char *path)
{
  size_t plen = strlen (prefix);

  if (strncmp (path, prefix, plen) == 0)
    {
      const char *rest = path + plen;
      const char *slash = strchr (rest, '/');

      if (*rest == '\0')
        status->all_ignored = TRUE;   /* the folder itself */
      else if (slash == NULL || slash[1] == '\0')
        {
          g_autofree char *name = slash ? g_strndup (rest, (gsize) (slash - rest)) : g_strdup (rest);
          if (!g_hash_table_contains (status->states, name))
            g_hash_table_insert (status->states, g_steal_pointer (&name),
                                 GINT_TO_POINTER (DORY_GIT_IGNORED));
        }
    }
  else if (g_str_has_suffix (path, "/") && g_str_has_prefix (prefix, path))
    status->all_ignored = TRUE;       /* an ignored folder above this one */
}

/* Entries of the folder in HEAD: `git ls-tree -z --name-only` output,
 * paths relative to the top.  Marks those with no other state tracked;
 * not counted as changed. */
static void
add_tracked (DoryGitStatus *status, const char *prefix, const char *data, gsize size)
{
  size_t plen = strlen (prefix);
  const char *end = data + size;

  for (const char *p = data; p < end;)
    {
      const char *nul = memchr (p, '\0', (size_t) (end - p));
      if (nul == NULL)
        break;
      if (strncmp (p, prefix, plen) == 0 && p[plen] != '\0')
        {
          const char *rest = p + plen;
          const char *slash = strchr (rest, '/');
          g_autofree char *name = slash ? g_strndup (rest, (gsize) (slash - rest)) : g_strdup (rest);

          if (!g_hash_table_contains (status->states, name))
            g_hash_table_insert (status->states, g_steal_pointer (&name),
                                 GINT_TO_POINTER (DORY_GIT_TRACKED));
        }
      p = nul + 1;
    }
}

static void
parse_status (DoryGitStatus *status, const char *top, const char *prefix,
              const char *data, gsize size)
{
  const char *end = data + size;
  const char *head = NULL, *oid = NULL;

  for (const char *rec = data; rec < end;)
    {
      const char *nul = memchr (rec, '\0', (size_t) (end - rec));
      if (nul == NULL)
        break;   /* -z ends every record with NUL; a cut-off one is ignored */
      const char *next = nul + 1;
      const char *path = NULL;
      DoryGitState state = DORY_GIT_NONE;

      if (g_str_has_prefix (rec, "# branch.head "))
        head = rec + strlen ("# branch.head ");
      else if (g_str_has_prefix (rec, "# branch.oid "))
        oid = rec + strlen ("# branch.oid ");
      else if (g_str_has_prefix (rec, "# branch.ab "))
        {
          int a = 0, b = 0;
          if (sscanf (rec + strlen ("# branch.ab "), "+%d -%d", &a, &b) == 2)
            {
              status->ahead = a;
              status->behind = b;
            }
        }
      else if (rec[0] == '1' && nul - rec > 4)
        {
          path = after_fields (rec, 8);
          state = state_from_xy (rec[2], rec[3]);
        }
      else if (rec[0] == '2' && nul - rec > 4)
        {
          path = after_fields (rec, 9);
          state = state_from_xy (rec[2], rec[3]);
          /* The original path follows as a record of its own. */
          const char *orig_end = memchr (next, '\0', (size_t) (end - next));
          next = orig_end ? orig_end + 1 : end;
        }
      else if (rec[0] == 'u')
        {
          path = after_fields (rec, 10);
          state = DORY_GIT_CONFLICT;
        }
      else if (rec[0] == '?' && rec[1] == ' ')
        {
          path = rec + 2;
          state = DORY_GIT_UNTRACKED;
          /* A repository of its own inside the work tree (cloned there,
           * or a submodule that was never added): not untracked content. */
          if (g_str_has_suffix (path, "/"))
            {
              g_autofree char *dotgit = g_build_filename (top, path, ".git", NULL);
              if (g_file_test (dotgit, G_FILE_TEST_EXISTS))
                path = NULL;
            }
        }

      else if (rec[0] == '!' && rec[1] == ' ' && rec[2] != '\0')
        add_ignored (status, prefix, rec + 2);

      if (path != NULL && *path != '\0')
        add_path (status, prefix, path, state);
      rec = next;
    }

  if (head == NULL)
    status->branch = g_strdup ("");
  else if (strcmp (head, "(detached)") == 0 && oid != NULL && strlen (oid) >= 7)
    status->branch = g_strdup_printf ("detached at %.7s", oid);
  else
    status->branch = g_strdup (head);
}

/* yadm keeps the dotfiles in a repository outside the work tree ($HOME),
 * which git cannot find from a folder.  Its path, or NULL. */
static char *
yadm_repo (void)
{
  const char *const bases[] = { g_get_user_data_dir (), g_get_user_config_dir () };

  for (gsize i = 0; i < G_N_ELEMENTS (bases); i++)
    {
      g_autofree char *repo = g_build_filename (bases[i], "yadm", "repo.git", NULL);
      g_autofree char *head = g_build_filename (repo, "HEAD", NULL);
      if (g_file_test (head, G_FILE_TEST_IS_REGULAR))
        return g_steal_pointer (&repo);
    }
  return NULL;
}

/* `git [--git-dir=@git_dir] @args...` */
static GStrv
git_argv (const char *git, const char *git_dir, ...)
{
  GStrvBuilder *builder = g_strv_builder_new ();
  va_list ap;

  g_strv_builder_add (builder, git);
  if (git_dir != NULL)
    g_strv_builder_take (builder, g_strconcat ("--git-dir=", git_dir, NULL));
  va_start (ap, git_dir);
  for (const char *arg; (arg = va_arg (ap, const char *)) != NULL;)
    g_strv_builder_add (builder, arg);
  va_end (ap);
  GStrv argv = g_strv_builder_end (builder);
  g_strv_builder_unref (builder);
  return argv;
}

/* Top, prefix and git directory of the work tree holding @dir, as three
 * lines; NULL when there is none.  @git_dir: an explicit repository. */
static GStrv
find_work_tree (const char *git, const char *dir, const char *git_dir,
                GCancellable *cancellable, GError **error)
{
  g_auto (GStrv) argv = git_argv (git, git_dir, "rev-parse", "--show-toplevel", "--show-prefix",
                                  "--absolute-git-dir", NULL);
  g_autoptr (GBytes) where = NULL;

  if (!run_git (dir, (const char *const *) argv, cancellable, &where, error))
    return NULL;

  /* Three lines: top, prefix (maybe empty), git dir.  A path with a
   * newline in it does not fit that, and gets no status. */
  gsize len;
  const char *text = g_bytes_get_data (where, &len);
  g_autofree char *copy = g_strndup (text, len);
  g_auto (GStrv) lines = g_strsplit (copy, "\n", -1);
  if (g_strv_length (lines) != 4 || *lines[0] == '\0' || *lines[2] == '\0' || *lines[3] != '\0')
    return NULL;

  /* With --git-dir git answers for any folder, even outside the work
   * tree; only the top and what is under it belong to it. */
  if (git_dir != NULL)
    {
      g_autofree char *top_slash = g_strconcat (lines[0], "/", NULL);
      if (strcmp (dir, lines[0]) != 0 && !g_str_has_prefix (dir, top_slash))
        return NULL;
    }
  g_free (lines[3]);
  lines[3] = NULL;
  return g_steal_pointer (&lines);
}

static void
status_thread (GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
  const char *dir = task_data;
  g_autofree char *git = g_find_program_in_path ("git");
  g_autoptr (GBytes) out = NULL;
  g_autofree char *yadm = NULL;
  GError *error = NULL;

  if (git == NULL)
    {
      g_task_return_pointer (task, NULL, NULL);
      return;
    }

  g_auto (GStrv) where = find_work_tree (git, dir, NULL, cancellable, &error);
  if (where == NULL && error == NULL && (yadm = yadm_repo ()) != NULL)
    where = find_work_tree (git, dir, yadm, cancellable, &error);
  if (where == NULL)
    {
      if (error)
        g_task_return_error (task, error);
      else
        g_task_return_pointer (task, NULL, NULL);
      return;
    }
  const char *top = where[0];
  const char *prefix = where[1];
  const char *pathspec = *prefix ? prefix : ".";

  /* From the top, so the paths in the output are relative to it however
   * git is configured; --literal-pathspecs: a name like "*" is a name.
   * In yadm's work tree, the home folder, everything else is untracked:
   * neither untracked nor ignored files are looked for there. */
  g_auto (GStrv) status_argv =
    yadm ? git_argv (git, yadm, "--no-optional-locks", "--literal-pathspecs", "status",
                     "--porcelain=v2", "-z", "--branch", "--untracked-files=no",
                     "--", pathspec, NULL)
         : git_argv (git, NULL, "--no-optional-locks", "--literal-pathspecs", "status",
                     "--porcelain=v2", "-z", "--branch", "--untracked-files=normal",
                     "--ignored=matching", "--", pathspec, NULL);
  if (!run_git (top, (const char *const *) status_argv, cancellable, &out, &error))
    {
      if (error)
        g_task_return_error (task, error);
      else
        g_task_return_pointer (task, NULL, NULL);
      return;
    }

  DoryGitStatus *status = g_new0 (DoryGitStatus, 1);
  status->states = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  status->git_dir = g_strdup (where[2]);
  gsize len;
  const char *data = g_bytes_get_data (out, &len);
  parse_status (status, top, prefix, data ? data : "", data ? len : 0);

  /* What is committed directly in the folder (one level, so cheap in big
   * trees).  Fails without commits; then nothing is tracked yet. */
  g_auto (GStrv) tree_argv = git_argv (git, yadm, "--literal-pathspecs", "ls-tree", "-z",
                                       "--name-only", "--full-name", "HEAD", "--", pathspec, NULL);
  g_autoptr (GBytes) tree = NULL;
  if (run_git (top, (const char *const *) tree_argv, cancellable, &tree, NULL))
    {
      data = g_bytes_get_data (tree, &len);
      add_tracked (status, prefix, data ? data : "", data ? len : 0);
    }
  if (g_task_return_error_if_cancelled (task))
    {
      dory_git_status_free (status);
      return;
    }
  g_task_return_pointer (task, status, (GDestroyNotify) dory_git_status_free);
}

void
dory_git_status_async (GFile               *dir,
                       GCancellable        *cancellable,
                       GAsyncReadyCallback  callback,
                       gpointer             user_data)
{
  g_autoptr (GTask) task = g_task_new (NULL, cancellable, callback, user_data);
  char *path = g_file_get_path (dir);

  g_task_set_source_tag (task, dory_git_status_async);
  if (path == NULL)
    {
      g_task_return_pointer (task, NULL, NULL);
      return;
    }
  g_task_set_task_data (task, path, g_free);
  g_task_run_in_thread (task, status_thread);
}

DoryGitStatus *
dory_git_status_finish (GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer (G_TASK (result), error);
}

/* ---- repositories in a folder ------------------------------------------ */

/* Up to @size - 1 bytes of a small regular file, NUL-terminated; never
 * blocks on a FIFO or device. */
static gboolean
read_small (const char *path, char *buf, size_t size)
{
  int fd = open (path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
  struct stat st;
  ssize_t n = -1;

  if (fd < 0)
    return FALSE;
  if (fstat (fd, &st) == 0 && S_ISREG (st.st_mode))
    {
      do
        n = read (fd, buf, size - 1);
      while (n < 0 && errno == EINTR);
    }
  close (fd);
  if (n < 0)
    return FALSE;
  buf[n] = '\0';
  g_strchomp (buf);
  return TRUE;
}

/* The branch checked out in the work tree at @top whose .git is @dotgit. */
static char *
read_branch (const char *top, const char *dotgit, const struct stat *st)
{
  g_autofree char *head_path = NULL;
  char buf[512];

  if (S_ISDIR (st->st_mode))
    head_path = g_build_filename (dotgit, "HEAD", NULL);
  else if (S_ISREG (st->st_mode))
    {
      /* A linked work tree or a submodule: "gitdir: <path>". */
      if (!read_small (dotgit, buf, sizeof buf) || !g_str_has_prefix (buf, "gitdir: "))
        return g_strdup ("");
      const char *gitdir = buf + strlen ("gitdir: ");
      head_path = g_path_is_absolute (gitdir) ? g_build_filename (gitdir, "HEAD", NULL)
                                              : g_build_filename (top, gitdir, "HEAD", NULL);
    }
  else
    return g_strdup ("");

  if (!read_small (head_path, buf, sizeof buf))
    return g_strdup ("");
  if (g_str_has_prefix (buf, "ref: refs/heads/"))
    return g_strdup (buf + strlen ("ref: refs/heads/"));
  if (g_str_has_prefix (buf, "ref: "))
    return g_strdup (buf + strlen ("ref: "));
  if (strlen (buf) >= 7)
    return g_strdup_printf ("detached at %.7s", buf);
  return g_strdup ("");
}

/* Mount points that mount something when they are entered. */
static GHashTable *
automount_points (void)
{
  GHashTable *set = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  GList *mounts = g_unix_mounts_get (NULL);

  for (GList *l = mounts; l != NULL; l = l->next)
    if (g_strcmp0 (g_unix_mount_get_fs_type (l->data), "autofs") == 0)
      g_hash_table_add (set, g_strdup (g_unix_mount_get_mount_path (l->data)));
  g_list_free_full (mounts, (GDestroyNotify) g_unix_mount_free);
  return set;
}

static void
repos_thread (GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
  const char *dir = task_data;
  DIR *d = opendir (dir);

  if (d == NULL)
    {
      int saved = errno;
      g_task_return_new_error (task, G_IO_ERROR, g_io_error_from_errno (saved),
                               "%s", g_strerror (saved));
      return;
    }

  g_autoptr (GHashTable) automounts = automount_points ();
  GHashTable *repos = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  g_autofree char *yadm = yadm_repo ();
  struct dirent *entry;

  while ((entry = readdir (d)) != NULL)
    {
      const char *name = entry->d_name;

      if (g_cancellable_is_cancelled (cancellable))
        break;
      if (strcmp (name, ".") == 0 || strcmp (name, "..") == 0)
        continue;
      /* Only folders can hold a .git; unknown types are looked at. */
      if (entry->d_type != DT_DIR && entry->d_type != DT_LNK && entry->d_type != DT_UNKNOWN)
        continue;

      g_autofree char *child = g_build_filename (dir, name, NULL);
      if (g_hash_table_contains (automounts, child))
        continue;   /* looking inside would mount it */
      g_autofree char *dotgit = g_build_filename (child, ".git", NULL);
      struct stat st;
      /* The home folder is yadm's work tree. */
      if (yadm != NULL && strcmp (child, g_get_home_dir ()) == 0 && stat (yadm, &st) == 0)
        g_set_str (&dotgit, yadm);
      else if (stat (dotgit, &st) != 0)
        continue;
      g_hash_table_insert (repos, g_strdup (name), read_branch (child, dotgit, &st));
    }
  closedir (d);

  if (g_task_return_error_if_cancelled (task))
    {
      g_hash_table_unref (repos);
      return;
    }
  g_task_return_pointer (task, repos, (GDestroyNotify) g_hash_table_unref);
}

void
dory_git_find_repos_async (GFile               *dir,
                           GCancellable        *cancellable,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
  g_autoptr (GTask) task = g_task_new (NULL, cancellable, callback, user_data);
  char *path = g_file_get_path (dir);

  g_task_set_source_tag (task, dory_git_find_repos_async);
  if (path == NULL)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                               "Not a local folder");
      return;
    }
  g_task_set_task_data (task, path, g_free);
  g_task_run_in_thread (task, repos_thread);
}

GHashTable *
dory_git_find_repos_finish (GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer (G_TASK (result), error);
}
