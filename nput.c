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

/* Drop a hard reference, libnetfs-style (libnetfs/nput.c): demote
   it to weak first so a concurrent nrele that already demoted can
   still reach zero, then deref the weak count just created.
   Without the deref_weak the demoted weak ref leaks forever and
   p9_node_drop never fires (the bug in the first leak patch).
   Callers hold np->lock.  9P nodes have no softrefs to drop, so
   libnetfs's try_dropping_softrefs step is a no-op here: the
   pager hard ref is dropped by pager_dropweak's own nput.  */
void
p9_nput (struct node *np)
{
  struct references result;

  refcounts_demote (&np->refcounts, &result);
  refcounts_deref_weak (&np->refcounts, &result);

  if (result.hard == 0 && result.weak == 0)
    p9_node_drop (np);
  else
    pthread_mutex_unlock (&np->lock);
}
