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
#include <stdlib.h>
#include <string.h>

/* Free NP and everything it owns.  Caller must hold np->lock with
   hard==0 && weak==0 (last drop already decided), i.e. no peropen,
   pager, or creator reference remains and no handler can be inside
   np->lock.  The lock itself is destroyed and memory freed with
   the lock still held, matching libnetfs's node drop discipline:
   anyone reaching the node afterwards would need a reference,
   which by definition no longer exists.  Moves the mkfile temp
   unlink + pager fid clunk here so early-exit paths in dir_mkfile
   cannot leak them either.  */
void
p9_node_drop (struct node *np)
{
  char *temp_name = NULL;
  uint32_t mkfile_dir_fid = P9_NO_FID;
  uint32_t pager_fid = P9_NO_FID;

  if (np->from_mkfile && np->temp_name)
    {
      /* Orphaned mkfile staging file (symlinkat aborted before
         dir_link): remove it so a failed symlink() never leaves
         a visible temp entry behind.  Take ownership by NULLing
         before the free below so the string is freed exactly
         once (here, after the unlink), never by the generic
         frees. */
      temp_name = np->temp_name;
      mkfile_dir_fid = np->mkfile_dir_fid;
      np->temp_name = NULL;
    }
  else if (np->mkfile_dir_fid != P9_NO_FID)
    {
      /* Temp already unlinked by dir_link, but its directory fid
         is still ours to clunk; otherwise one fid leaks per
         successful symlink(). */
      mkfile_dir_fid = np->mkfile_dir_fid;
    }
  if (np->pager_fid != P9_NO_FID)
    {
      pager_fid = np->pager_fid;
      np->pager_fid = P9_NO_FID;
    }

  free (np->path);
  free (np->link_target);
  free (np->pending_symlink_target);
  /* temp_name handled below; pending target already freed. */
  np->path = NULL;
  np->link_target = NULL;
  np->pending_symlink_target = NULL;
  np->temp_name = NULL;
  np->pager = NULL;

  pthread_mutex_destroy (&np->lock);
  free (np);

  if (temp_name)
    {
      if (mkfile_dir_fid != P9_NO_FID)
        {
          p9_rpc (P9_UNLINKAT_REQUEST,
                  "4s4", mkfile_dir_fid, temp_name, 0,
                  "");
          p9_rpc (P9_CLUNK_REQUEST, "4", mkfile_dir_fid, "");
        }
      free (temp_name);
    }
  else if (mkfile_dir_fid != P9_NO_FID)
    p9_rpc (P9_CLUNK_REQUEST, "4", mkfile_dir_fid, "");
  if (pager_fid != P9_NO_FID)
    p9_rpc (P9_CLUNK_REQUEST, "4", pager_fid, "");
}
