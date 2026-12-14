/* 9P translator

   Copyright (C) 2021-2026 Sergey Bugaev <bugaevc@gmail.com>

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.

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
#include <sys/mman.h>
#include <hurd/paths.h>

/* Report a symlink node's translator as "/hurd/symlink\0<target>\0",
   the passive form glibc (and `settrans -g`) expect for Hurd
   symlinks.  Non-symlink nodes have no translator record here:
   9P servers do not store Hurd passive translators, so there is
   nothing truthful to report for them.  */
error_t
S_file_get_translator (struct protid *pi, char **translator,
                       mach_msg_type_number_t *translator_size)
{
  struct node *np;
  char *target;
  error_t err;
  size_t total;

  if (!pi)
    return EOPNOTSUPP;

  np = pi->po->np;

  pthread_mutex_lock (&np->lock);
  if (!(np->qid.type & (P9_MODE_SYMLINK >> 24)))
    {
      pthread_mutex_unlock (&np->lock);
      return EOPNOTSUPP;
    }
  if (p9_version < P9_VERSION_2000_L)
    {
      pthread_mutex_unlock (&np->lock);
      return EOPNOTSUPP;
    }
  target = p9_fetch_link_target (np, pi->walk_fid, &err);
  pthread_mutex_unlock (&np->lock);
  if (!target)
    return err;

  total = sizeof (_HURD_SYMLINK) + strlen (target) + 1;
  /* MIG hands us its inline reply buffer (*translator_size bytes);
     grow it with mmap when the record overflows, exactly as
     libnetfs does.  malloc'd memory here makes the stub's
     deallocate descriptor invalid and the client sees EINVAL.  */
  if (total > *translator_size)
    {
      void *buf = mmap (0, total, PROT_READ | PROT_WRITE,
                        MAP_ANON, 0, 0);
      if (buf == MAP_FAILED)
        {
          free (target);
          return errno;
        }
      *translator = buf;
    }
  memcpy (*translator, _HURD_SYMLINK, sizeof (_HURD_SYMLINK));
  memcpy (*translator + sizeof (_HURD_SYMLINK), target,
          strlen (target) + 1);
  *translator_size = total;
  free (target);
  return 0;
}
