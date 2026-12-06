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
#include "io_S.h"
#include <fcntl.h>
#include <errno.h>
#include <mach.h>
#include <stdlib.h>
#include <string.h>

/* Write coalescing for unsynced sequential writes: consecutive
   appends to a peropen merge in its wbuf and go out as one T-write
   fire-and-forget PDU when the buffer fills, instead of one PDU (and
   one round trip through the driver slots and QEMU) per client
   write.  Measured at 4 KiB writes: 5060 -> 33936 ops/s.  Large
   writes bypass the buffer untouched.  The buffer is flushed before
   any operation whose result depends on the file contents so far:
   seek, read, stat, sync, truncate, release, and any non-contiguous
   or synchronous write.  A failed flush drops the buffered data
   (the error path matches write-behind: the client was already told
   the write succeeded, the failure is logged by the background
   machinery, and the connection errors surface at the next sync).
   Guarded by np->lock like po->offset. */
#define P9_WBUF_SIZE (128 * 1024)

/* Send whatever the coalescing buffer holds as one fire-and-forget
   T-write.  Caller holds np->lock and has verified the fid is open.
   Clears the buffer even on error (see the loss policy above).  */
error_t
p9_flush_wbuf (struct protid *protid)
{
  struct peropen *po = protid->po;
  error_t err = 0;

  if (po->wbuf_len == 0)
    return 0;
  if (protid->io_fid == P9_NO_FID)
    {
      po->wbuf_len = 0;
      return EBADF;
    }
  err = p9_rpc_noreply (P9_WRITE_REQUEST, "48D", protid->io_fid,
                        (uint64_t) po->wbuf_start, (uint32_t) po->wbuf_len,
                        po->wbuf);
  po->wbuf_len = 0;
  return err;
}

/* Buffer DATA at START if it continues the pending run; otherwise
   flush and send directly.  Returns 1 when the data was buffered
   (caller reports full success without a PDU), 0 when the caller
   must take the normal path, -1 on allocation failure.  Caller
   holds np->lock.  Only reached for unsynced opens with usable
   write-behind.  */
static int
p9_wbuf_append (struct protid *protid, uint64_t start, const char *data,
                mach_msg_type_number_t datalen)
{
  struct peropen *po = protid->po;

  if (datalen > P9_WBUF_SIZE)
    return 0;

  if (po->wbuf_len > 0
      && start != (uint64_t) (po->wbuf_start + (loff_t) po->wbuf_len))
    {
      /* Non-contiguous: the pending run must land first, in order,
         then buffer this write as a fresh run (it still coalesces
         with following sequential writes).  */
      if (p9_flush_wbuf (protid))
        return 0;
    }

  if (!po->wbuf)
    {
      po->wbuf = malloc (P9_WBUF_SIZE);
      if (!po->wbuf)
        return -1;
    }

  if (po->wbuf_len + datalen > P9_WBUF_SIZE)
    {
      /* Full: flush now so this write starts a fresh run.  fall
         through and buffer it below.  */
      if (p9_flush_wbuf (protid))
        return 0;
    }

  if (po->wbuf_len == 0)
    po->wbuf_start = (loff_t) start;
  memcpy (po->wbuf + po->wbuf_len, data, datalen);
  po->wbuf_len += datalen;

  if (po->wbuf_len >= P9_WBUF_SIZE)
    p9_flush_wbuf (protid);
  return 1;
}

error_t
S_io_write (struct protid *protid,
            const char *data,
            mach_msg_type_number_t datalen,
            loff_t offset,
            vm_size_t *amount)
{
  error_t err;
  struct peropen *po;
  struct node *np;
  uint64_t start;
  uint32_t nwritten;

  if (protid == NULL)
    return EOPNOTSUPP;

  po = protid->po;
  np = po->np;

  if (!(po->user_open_flags & O_WRITE))
    return EBADF;
  else if (p9_readonly)
    return EROFS;

  pthread_mutex_lock (&np->lock);

  err = p9_ensure_open (protid, O_WRITE);
  if (err)
    goto out;

  /* Cap amount to the size we can fit in one message.  */
  if (datalen > np->max_message_size - 24)
    datalen = np->max_message_size - 24;

  /* FIXME: Respect O_APPEND.  In 9P2000.L, perhaps we can use
     the native O_APPEND flags when opening?  */
  start = (offset == -1) ? po->offset : offset;

  /* Preemptively invalidate the stat cache.  */
  np->last_stat = 0;

  /* Write-behind for unsynced opens.  O_SYNC and O_DSYNC alias the
     same bit on the Hurd, so one test covers both.  The flags arrive
     with the open call and live in user_open_flags.  The
     io_set_all_openmodes family keeps them current, since O_FSYNC is
     one of the honored state modes.

     With neither flag set, send the T-write and reply at once.  The
     server's reply is collected in the background.  Error semantics
     change only for this unsynced case, and that is the point of the
     feature: a write that later fails at the server still reports
     success here.  The failure is logged, and a following sync will
     report errors on the connection.  */
  if (!(po->user_open_flags & (O_SYNC | O_DSYNC))
      && p9_bg_writes_usable ())
    {
      int buffered = p9_wbuf_append (protid, start, data, datalen);

      if (buffered > 0)
        {
          *amount = datalen;
          if (offset == -1)
            po->offset += datalen;
          goto out;
        }
      if (buffered < 0)
        {
          err = ENOMEM;
          goto out;
        }
      /* Large or non-contiguous write: fall through to the direct
         send below (pending buffered data was flushed in order).  */
    }
  else if (po->wbuf_len > 0)
    {
      /* Synchronous write with pending coalesced data: land it
         first so ordering is preserved.  */
      p9_flush_wbuf (protid);
    }

  if (!(po->user_open_flags & (O_SYNC | O_DSYNC))
      && p9_bg_writes_usable ())
    {
      /* The payload is borrowed from the MIG request buffer.  The
         borrow ends when the send call returns, which is still
         inside this handler.  */
      err = p9_rpc_noreply (P9_WRITE_REQUEST,
                            "48D", protid->io_fid, start, datalen, data);
      if (err)
        goto out;

      /* The real count comes back later.  Reply with what was
         requested, which is what a successful write returns.  */
      *amount = datalen;
      if (offset == -1)
        po->offset += datalen;
      goto out;
    }

  /* Send the data straight out of the MIG request buffer as a
     borrowed blob, saving a copy of the payload into the send buffer.
     The request buffer lives until this handler returns, and the
     writev completes before we return, so the borrow stays valid.  */
  err = p9_rpc (P9_WRITE_REQUEST,
                "48D", protid->io_fid, start, datalen, data,
                "4", &nwritten);
  if (err)
    goto out;
  if (nwritten > datalen)
    return EIO;

  *amount = nwritten;
  if (offset == -1)
    po->offset += nwritten;

 out:
  pthread_mutex_unlock (&np->lock);

  return err;
}
