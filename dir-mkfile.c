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
#include <hurd/iohelp.h>

/* Create an unlinked regular file in DIR under a temp name and
   return a port for it.  This is the Hurd symlink(2) staging area:
   glibc's symlinkat does dir_mkfile, then file_set_translator
   ("/hurd/symlink" + target) on the unlinked node, then dir_link
   into place.  9P has no unlinked-file concept, so the temp file
   really lands in the directory; file_set_translator stashes the
   pending target on the node (see file-set-translator.c) and
   dir_link replaces the temp entry with a real Tsymlink, unlinking
   the temp name.  A crash between the steps leaves a stray temp
   file, never a half-made symlink.  Temp names carry the creating
   pid plus an atomic counter, so concurrent symlink() calls from
   threads of one process (same pid) also do not collide. */

#define TEMP_PREFIX ".9pfs-mkfile-"

static uint32_t mkfile_counter;

error_t
S_dir_mkfile (struct protid *dir, int flags,
              mode_t mode, mach_port_t *newnode,
              mach_msg_type_name_t *newnode_poly)
{
  error_t err;
  char *temp_name;
  struct p9_qid qid;
  uint32_t fid, max_message_size = 0;
  uint32_t dir_fid_copy;
  uint16_t n_qids;
  struct node *np;
  struct peropen *po;
  struct iouser *cred;
  struct protid *pi;

  if (!dir)
    return EOPNOTSUPP;
  if (p9_readonly)
    return EROFS;
  if (p9_version < P9_VERSION_2000_L)
    return EOPNOTSUPP;

  temp_name = NULL;
  {
    uint32_t seq = __atomic_add_fetch (&mkfile_counter, 1,
                                       __ATOMIC_RELAXED);
    if (asprintf (&temp_name, TEMP_PREFIX "%d-%u",
                  (int) getpid (), seq) < 0)
      return ENOMEM;
  }

  /* The create fid is a dup of the directory fid. */
  fid = p9_fid_alloc ();
  err = p9_rpc (P9_WALK_REQUEST,
                "442", dir->walk_fid, fid, 0,
                "2", &n_qids);
  if (err)
    {
      free (temp_name);
      return err;
    }

  err = p9_rpc (P9_LCREATE_REQUEST,
                "4s444", fid, temp_name,
                p9_open_flags_to_lflags (flags),
                mode, getegid (),
                "1484", &qid.type, &qid.version, &qid.path,
                &max_message_size);
  if (err)
    {
      p9_rpc (P9_CLUNK_REQUEST, "4", fid, "");
      free (temp_name);
      return err;
    }

  /* Remember which directory fid to unlink the temp name from
     later (dir_link needs it).  Keep a private dup so the caller's
     dir protid staying alive is not required after this returns;
     the node owns it and node-drop clunks it (and unlinks an
     orphaned temp) on last release. */
  dir_fid_copy = p9_fid_alloc ();
  err = p9_rpc (P9_WALK_REQUEST,
                "442", dir->walk_fid, dir_fid_copy, 0,
                "2", &n_qids);
  if (err)
    {
      p9_rpc (P9_CLUNK_REQUEST, "4", fid, "");
      free (temp_name);
      return err;
    }

  np = p9_make_node ();
  if (!np)
    {
      err = errno;
      p9_rpc (P9_CLUNK_REQUEST, "4", fid, "");
      p9_rpc (P9_CLUNK_REQUEST, "4", dir_fid_copy, "");
      free (temp_name);
      return err;
    }
  np->qid = qid;
  np->from_mkfile = TRUE;
  np->temp_name = temp_name;
  np->mkfile_dir_fid = dir_fid_copy;
  np->max_message_size = max_message_size ? max_message_size
                                          : p9_max_message_size;

  po = p9_make_peropen (np, flags & ~OPENONLY_STATE_MODES, dir->po);
  if (!po)
    {
      err = errno;
      /* Node owns fid/dir_fid_copy/temp_name now; dropping the
         creator ref frees the node and clunks/unlinks via
         node-drop.  Do not clunk here as well (double-clunk). */
      p9_nrele (np);
      return err;
    }

  err = iohelp_dup_iouser (&cred, dir->user);
  if (err)
    {
      /* Peropen release drops its hard ref; the creator ref is
         demoted below via nrele only when no protid took the
         node.  Here releasing the peropen leaves hard==1 (the
         creator ref), so demote to reach zero and free. */
      p9_release_peropen (po);
      p9_nrele (np);
      return err;
    }

  pi = p9_make_protid (po, cred);
  if (!pi)
    {
      err = errno;
      p9_release_peropen (po);
      iohelp_free_iouser (cred);
      p9_nrele (np);
      return err;
    }

  /* Tlcreate already opened the fid; alias walk_fid onto it
     instead of spending a dup Twalk (see dir_lookup's created
     path).  */
  pi->io_fid = fid;
  pi->walk_fid = fid;
  /* Tlcreate opened the fid with these flags; seed so a later
     ensure_open with the same access is a no-op.  */
  pi->server_open_flags = flags & (O_ACCMODE | O_EXEC);

  *newnode = ports_get_right (pi);
  *newnode_poly = MACH_MSG_TYPE_MAKE_SEND;
  ports_port_deref (pi);
  p9_nrele (np);
  return 0;
}
