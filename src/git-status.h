/* git-status.h: what git says about the entries of one folder.
 *
 * Both lookups run git or the file system in a worker thread and are
 * cancellable.  Nothing here touches GTK.
 */
#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* Ordered: a folder shows the highest state of what is inside it. */
typedef enum
{
  DORY_GIT_NONE = 0,   /* not in a work tree */
  DORY_GIT_IGNORED,    /* matches .gitignore (the entry itself) */
  DORY_GIT_TRACKED,    /* committed and unchanged */
  DORY_GIT_UNTRACKED,
  DORY_GIT_ADDED,      /* new in the index */
  DORY_GIT_RENAMED,    /* renamed or copied in the index */
  DORY_GIT_MODIFIED,   /* changed, staged or not, or deleted inside a folder */
  DORY_GIT_CONFLICT,   /* unmerged */
} DoryGitState;

typedef struct _DoryGitStatus DoryGitStatus;

/* `git status` of the entries directly in @dir (a local folder).  The
 * result is NULL without an error when @dir is not in a work tree or git
 * is not installed. */
void           dory_git_status_async  (GFile               *dir,
                                       GCancellable        *cancellable,
                                       GAsyncReadyCallback  callback,
                                       gpointer             user_data);
DoryGitStatus *dory_git_status_finish (GAsyncResult *result,
                                       GError      **error);
void           dory_git_status_free   (DoryGitStatus *status);

/* State of the entry @name in the folder. */
DoryGitState dory_git_status_lookup (DoryGitStatus *status, const char *name);
/* The branch, or "detached at 1a2b3c4"; never NULL. */
const char  *dory_git_status_get_branch (DoryGitStatus *status);
/* Commits ahead of and behind the upstream (0 without one). */
void         dory_git_status_get_ahead_behind (DoryGitStatus *status, int *ahead, int *behind);
/* Changed entries under the folder, at any depth. */
guint        dory_git_status_get_n_changed (DoryGitStatus *status);
/* The repository's git directory (holds index and HEAD). */
const char  *dory_git_status_get_git_dir (DoryGitStatus *status);

/* The folders directly in @dir that are the top of a git work tree (they
 * hold a .git).  Result: a GHashTable of name -> branch ("" when unknown),
 * or NULL with an error. */
void        dory_git_find_repos_async  (GFile               *dir,
                                        GCancellable        *cancellable,
                                        GAsyncReadyCallback  callback,
                                        gpointer             user_data);
GHashTable *dory_git_find_repos_finish (GAsyncResult *result,
                                        GError      **error);

/* Short text and description of a state: "M", "Modified". */
const char *dory_git_state_letter (DoryGitState state);
const char *dory_git_state_describe (DoryGitState state);

G_END_DECLS
