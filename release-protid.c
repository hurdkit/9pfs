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
#include <stdatomic.h>
#include <hurd/iohelp.h>

void
p9_release_protid (void *arg)
{
  error_t err;
  struct protid *pi = arg;

  /* Land coalesced writes before clunking either fid.  np->lock
     serializes with S_io_write's buffering, matching every other
     handler's discipline.  Errors follow write-behind policy:
     logged by the background machinery, never reported here.  */
  if (pi->po->wbuf_len > 0 && pi->io_fid != P9_NO_FID)
    {
      pthread_mutex_lock (&pi->po->np->lock);
      p9_flush_wbuf (pi);
      pthread_mutex_unlock (&pi->po->np->lock);
    }

  /* Clunks go fire-and-forget, like write-behind writes: there is no
     one to report an error to during release, and fids are never
     reused client-side, so an unanswered clunk cannot corrupt a
     later request.  Ordering still holds because the connection is
     a single ordered stream: the Tclunk PDUs reach the server after
     every earlier request, including writes flushed above.

     Never fall back to a synchronous Tclunk here.  A blocking
     p9_rpc from a port destructor can deadlock against the very
     traffic it waits for: it takes the reading token and waits
     for its Rclunk, but if the reply header is consumed by the
     background reader (which hands foreground headers off and
     keeps the token), the waiter sleeps forever while holding
     nothing the reader needs, and every later foreground RPC
     queues behind the stolen header.  That was the create-churn
     wedge: mount-wide hang after a burst of releases.

     So: try the background submit; when it cannot be used (cap
     hit, machinery dead), simply drop the clunk.  The fid number
     is never reused, so the server slot leaks until disconnect,
     which is strictly better than wedging the connection.  The
     synchronous fallback stays only for machinery-dead where no
     background reply can arrive at all... in fact not even then:
     dead machinery also means the token handoff above can steal
     the Rclunk.  Drop unconditionally on submit failure.  */
  {
    uint32_t fids[2] = { pi->walk_fid, pi->io_fid };
    int i;

    for (i = 0; i < 2; i++)
      {
        uint32_t fid = fids[i];

        if (fid == P9_NO_FID)
          continue;
        if (i > 0 && fid == pi->walk_fid)
          continue;   /* aliased: already clunked as the walk fid */

        err = p9_rpc_noreply_try (P9_CLUNK_REQUEST, "4", fid);
        if (err)
          {
            /* Rate-limit: under sustained cap saturation every
               release would otherwise log a dropped clunk. */
            static _Atomic unsigned int drops;
            unsigned int n = atomic_fetch_add (&drops, 1);
            if (n == 0 || (n & 0x3FF) == 0)
              error (0, err, "Dropping clunk for fid %d (%u dropped so far)",
                     fid, n + 1);
          }
      }
  }

  if (pi->dir.buffer.base != NULL)
    {
      err = vm_deallocate (mach_task_self (),
                           (vm_address_t) pi->dir.buffer.base,
                           pi->dir.buffer.allocated_size);
      assert_perror_backtrace (err);
    }

  iohelp_free_iouser (pi->user);
  p9_release_peropen (pi->po);
}
