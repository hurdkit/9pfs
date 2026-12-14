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
#include <refcount.h>

/* Release the creator's reference, libnetfs-style (libnetfs/nrele.c):
   demote hard->weak, then deref that weak ref.  Normally the
   peropen's hard ref remains, so nothing is freed; a failed
   creation with no peropen reaches zero here and frees.  The
   lock is taken before dropping so p9_node_drop runs held, and
   taken before deref_weak settles so a racing last nput cannot
   free the node under us (the first leak patch locked only
   after observing zero, which is a use-after-free window).  */
void
p9_nrele (struct node *np)
{
  struct references result;
  int locked = FALSE;

  refcounts_demote (&np->refcounts, &result);

  if (result.hard == 0)
    {
      pthread_mutex_lock (&np->lock);
      locked = TRUE;
    }

  refcounts_deref_weak (&np->refcounts, &result);

  if (result.hard == 0 && result.weak == 0)
    {
      if (!locked)
        pthread_mutex_lock (&np->lock);
      p9_node_drop (np);
    }
  else if (locked)
    pthread_mutex_unlock (&np->lock);
}
