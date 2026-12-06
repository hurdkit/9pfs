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
#include <stdlib.h>

void
p9_release_peropen (struct peropen *po)
{
  error_t err;

  if (refcount_deref (&po->refcount) > 0)
    return;

  pthread_mutex_lock (&po->np->lock);
  /* Last reference: buffered writes can no longer be flushed via a
     protid (each protid owns its io_fid), so drop them with the
     buffer.  Protid release flushes before clunking (see
     release-protid.c), which is the normal close path.  */
  free (po->wbuf);
  po->wbuf = NULL;
  po->wbuf_len = 0;
  p9_nput (po->np);

  if (MACH_PORT_VALID (po->root_parent))
    {
      err = mach_port_deallocate (mach_task_self (), po->root_parent);
      assert_perror_backtrace (err);
    }

  free (po);
}
