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
#include <hurd/paths.h>
#include <hurd/fsys.h>

/* glibc symlinkat() creates symlinks by calling
   file_set_translator(node, FS_TRANS_EXCL|FS_TRANS_SET, ...,
   "/hurd/symlink\0<target>\0") on the unlinked mkfile node, then
   dir_link()s it into place.  We stash the target as a pending
   symlink on the mkfile node; dir_link then issues Tsymlink
   (see dir-link.c).  Setting any other translator, clearing one,
   or setting an active translator stays unsupported, matching
   this translator's stateless node model.  */
error_t
S_file_set_translator (struct protid *pi, int passive_flags,
                       int active_flags, int oldtrans_flags,
                       const char *passive,
                       mach_msg_type_number_t passive_size,
                       mach_port_t active)
{
  struct node *np;
  const char *target;
  size_t target_len;

  if (!pi)
    return EOPNOTSUPP;
  if (p9_readonly)
    return EROFS;
  if (p9_version < P9_VERSION_2000_L)
    return EOPNOTSUPP;

  np = pi->po->np;

  /* glibc symlinkat passes FS_TRANS_SET in BOTH flag words (with
     a null active port); only a real active translator port is
     unsupported here. */
  if (!(passive_flags & FS_TRANS_SET))
    return EOPNOTSUPP;
  if ((active_flags & FS_TRANS_SET) && active != MACH_PORT_NULL)
    return EOPNOTSUPP;

  if (passive_size == 0 || passive[passive_size - 1] != '\0')
    return EINVAL;

  /* Must be exactly "/hurd/symlink\0<target>\0". */
  if (passive_size < sizeof (_HURD_SYMLINK) + 1
      || memcmp (passive, _HURD_SYMLINK, sizeof (_HURD_SYMLINK)) != 0)
    return EOPNOTSUPP;

  target = passive + sizeof (_HURD_SYMLINK);
  target_len = passive_size - sizeof (_HURD_SYMLINK);
  if (target_len == 0 || target[target_len - 1] != '\0')
    return EINVAL;
  target_len--;
  if (memchr (target, '\0', target_len) != NULL)
    return EINVAL;

  pthread_mutex_lock (&np->lock);
  if (!np->from_mkfile)
    {
      pthread_mutex_unlock (&np->lock);
      return EOPNOTSUPP;
    }
  free (np->pending_symlink_target);
  np->pending_symlink_target = strndup (target, target_len);
  pthread_mutex_unlock (&np->lock);
  if (!np->pending_symlink_target)
    return ENOMEM;

  return 0;
}
