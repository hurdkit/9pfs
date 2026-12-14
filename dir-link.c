/* 9P translator

   Copyright (C) 2021-2026 Sergey Bugaev <bugaevc@gmail.com>

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program.  If not, see <https://www.gnu.org/licenses/>. */

/* Proudly written in GNU nano. */

#define _GNU_SOURCE 1

#include "9pfs.h"
#include "9p-rpc.h"
#include "fs_S.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Unlink NAME from directory fid DIR_FID via Tunlinkat. */
static error_t
unlink_at (uint32_t dir_fid, const char *name)
{
  return p9_rpc (P9_UNLINKAT_REQUEST,
                 "4s4", dir_fid, name, 0,
                 "");
}

error_t
S_dir_link (struct protid *dir, struct protid *file,
            const char *name, int excl)
{
  struct node *fn;
  char *target;
  char *temp_name;
  uint32_t mkfile_dir_fid;
  error_t err;

  if (!dir)
    return EOPNOTSUPP;
  if (!file)
    return EXDEV;
  if (p9_readonly)
    return EROFS;
  if (p9_version < P9_VERSION_2000_L)
    return EOPNOTSUPP;

  fn = file->po->np;

  pthread_mutex_lock (&fn->lock);
  if (fn->from_mkfile && fn->pending_symlink_target)
    {
      /* glibc symlinkat() path: the node is an unlinked mkfile
         temp file with a stashed symlink target.  Realise it as
         a genuine 9P symlink, then drop the temp entry.  Needs
         the temp name and its directory fid, both recorded by
         dir_mkfile under the same lock. */
      target = strdup (fn->pending_symlink_target);
      temp_name = fn->temp_name ? strdup (fn->temp_name) : NULL;
      mkfile_dir_fid = fn->mkfile_dir_fid;
      pthread_mutex_unlock (&fn->lock);

      if (!target || !temp_name)
        {
          free (target);
          free (temp_name);
          return ENOMEM;
        }

      {
        struct p9_qid qid;
        err = p9_rpc (P9_SYMLINK_REQUEST,
                      "4ss4", dir->walk_fid, name, target, getegid (),
                      "148", &qid.type, &qid.version, &qid.path);
      }

      /* Whether the symlink landed or failed (e.g. EEXIST), the
         temp file must not linger.  Surface the symlink error. */
      unlink_at (mkfile_dir_fid, temp_name);

      pthread_mutex_lock (&fn->lock);
      free (fn->temp_name);
      fn->temp_name = NULL;
      free (fn->pending_symlink_target);
      fn->pending_symlink_target = NULL;
      fn->from_mkfile = FALSE;
      pthread_mutex_unlock (&fn->lock);

      free (target);
      free (temp_name);
      return err;
    }
  pthread_mutex_unlock (&fn->lock);

  if (fn->from_mkfile)
    /* Mkfile node linked without a symlink target: this would
       hard-link the temp file itself, leaking the staging name
       as a visible file.  Refuse; only symlinkat's sequence
       (mkfile + set_translator + link) is supported. */
    return EOPNOTSUPP;

  /* Ordinary hard link.  TODO: honour !EXCL (replace existing). */
  return p9_rpc (P9_LINK_REQUEST,
                 "44s", dir->walk_fid, file->walk_fid, name,
                 "");
}
