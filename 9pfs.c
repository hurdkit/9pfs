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
#include <string.h>
#include <stdatomic.h>
#include <mach.h>
#include <hurd/fsys.h>
#include <hurd/ports.h>
#include <hurd/pager.h>

enum p9_version p9_version;
uint32_t p9_max_message_size;

struct port_class *p9_control_class;
struct port_class *p9_protid_class;
struct port_bucket *p9_bucket;
struct port_bucket *p9_pager_bucket;
struct port_info *p9_control;

mach_port_t p9_fsys_identity;

struct pager_requests *p9_pager_requests;

/* Fetch the qid (and Unix mode in *MODE when non-NULL) for the
   file FID refers to, via Tgetattr on 9P2000.L or Tstat otherwise.
   Used by dir_lookup for "."/empty lookups, where no component
   walk produced a qid: synthesising one there misreports files
   as directories and breaks trailing-slash ENOTDIR handling.  */
error_t
p9_qid_for_fid (uint32_t fid, struct p9_qid *qid, uint32_t *mode_out)
{
  error_t err;

  if (p9_version >= P9_VERSION_2000_L)
    {
      uint64_t valid_mask;
      uint32_t mode, uid, gid;
      uint64_t nlink, rdev, size, blksize, blocks;
      uint64_t atime_sec, atime_nsec, mtime_sec, mtime_nsec;
      uint64_t ctime_sec, ctime_nsec, btime_sec, btime_nsec;
      uint64_t gen, data_version;

      err = p9_rpc (P9_GETATTR_REQUEST,
                    "48", fid, (uint64_t) P9_GETATTR_MASK_ALL_DEFINED,
                    "8148444888888888888888", &valid_mask,
                    &qid->type, &qid->version, &qid->path,
                    &mode, &uid, &gid, &nlink, &rdev, &size, &blksize,
                    &blocks, &atime_sec, &atime_nsec, &mtime_sec,
                    &mtime_nsec, &ctime_sec, &ctime_nsec, &btime_sec,
                    &btime_nsec, &gen, &data_version);
      if (err)
        return err;
      if (mode_out && (valid_mask & P9_GETATTR_MASK_MODE))
        *mode_out = mode;
      else if (mode_out)
        *mode_out = 0;
      if (!(valid_mask & P9_GETATTR_MASK_INO))
        return EIO;
      return 0;
    }

  {
    uint16_t stat_size;
    int long_stat;
    struct p9_stat s = { 0 };

    err = p9_rpc (P9_STAT_REQUEST,
                  "4", fid,
                  "2" P9_STAT_BASIC "?s444", &stat_size, &s.size,
                  &s.type, &s.dev,
                  &s.qid.type, &s.qid.version, &s.qid.path,
                  &s.mode, &s.atime, &s.mtime, &s.length,
                  &s.name, &s.uid, &s.gid, &s.muid,
                  &long_stat,
                  &s.extension, &s.n_uid, &s.n_gid, &s.n_muid);
    if (err)
      {
        p9_stat_free (&s);
        return err;
      }
    *qid = s.qid;
    if (mode_out)
      *mode_out = s.mode;
    p9_stat_free (&s);
    return 0;
  }
}

void
p9_startup (void)
{
  error_t err;
  mach_port_t underlying, right, bootstrap;
  char *remote_version;

  /* Create the port classes, bucket, and control port.  */
  p9_control_class = ports_create_class (0, 0);
  p9_protid_class = ports_create_class (p9_release_protid, 0);
  p9_bucket = ports_create_bucket ();
  p9_pager_bucket = ports_create_bucket ();

  err = mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                            &p9_fsys_identity);
  assert_perror_backtrace (err);

  if (p9_settrans_path)
    {
      underlying = file_name_lookup (p9_settrans_path, O_CREAT, 0);
      if (underlying == MACH_PORT_NULL)
        error (10, errno, "Cannot open %s", p9_settrans_path);
    }
  else
    {
      /* Obtain and sanity check the bootstrap port.  */
      err = task_get_bootstrap_port (mach_task_self (), &bootstrap);
      assert_perror_backtrace (err);

      if (bootstrap == MACH_PORT_NULL)
        error (10, 0, "Must be started as a translator");
    }

  /* Our own proposed limit on message size.  */
  p9_max_message_size = 16 * 1024 * 1024;

  /* Negotiate the 9P connection.  */
  err = p9_rpc (P9_VERSION_REQUEST,
                "4s", p9_max_message_size, "9P2000.L",
                "4s", &p9_max_message_size, &remote_version);
  if (err)
    error (1, err, "Failed to negotitate protocol version");

  if (strcmp (remote_version, "9P2000.L") == 0)
    p9_version = P9_VERSION_2000_L;
  else if (strcmp (remote_version, "9P2000.u") == 0)
    p9_version = P9_VERSION_2000_U;
  else
    p9_version = P9_VERSION_2000;

  /* 24 is the absolute minimum size we need to send a single byte
     of payload in a write message.  */
  if (p9_max_message_size < 24)
    error (1, 0, "Remote server reports an overly low message size limit");

  err = ports_create_port (p9_control_class, p9_bucket,
                           sizeof (struct port_info), &p9_control);
  assert_perror_backtrace (err);

  right = ports_get_right (p9_control);

  if (p9_settrans_path)
    {
      /* Set ourselves as a translator.  */
      err = file_set_translator (underlying, 0, FS_TRANS_SET, 0, "",
                                 0, right, MACH_MSG_TYPE_MAKE_SEND);
      if (err)
        error (11, err, "file_set_translator");
    }
  else
    {
      /* Check in with whoever started us.  */
      err = fsys_startup (bootstrap, 0,
                          right, MACH_MSG_TYPE_MAKE_SEND,
                          &underlying);
      if (err)
        error (11, err, "fsys_startup");

      err = mach_port_deallocate (mach_task_self (), bootstrap);
      assert_perror_backtrace (err);
    }

  err = mach_port_deallocate (mach_task_self (), underlying);
  assert_perror_backtrace (err);

  err = pager_start_workers (p9_pager_bucket, &p9_pager_requests);
  assert_perror_backtrace (err);
}

/* Open FID on the server with the access mode for FLAGS (plus any
   access mode already open, so an upgrade preserves the old access).
   Caller holds np->lock.  */
static error_t
p9_open_fid (struct protid *pi, uint32_t fid, int flags)
{
  error_t err;
  unsigned char core_mode;
  uint32_t l_flags;
  uint32_t max_message_size;
  struct p9_qid qid;

  switch ((flags | pi->server_open_flags) & O_RDWR)
    {
    case O_READ:
      core_mode = 0;
      l_flags = 0;
      break;
    case O_WRITE:
      core_mode = 1;
      l_flags = 1;
      break;
    case O_RDWR:
      core_mode = 2;
      l_flags = 2;
      break;
    default:
      assert_backtrace (!"Bad flags");
    }

  if (flags & O_EXEC)
    core_mode |= 3;

  if (p9_version >= P9_VERSION_2000_L)
    err = p9_rpc (P9_LOPEN_REQUEST,
                  "44", fid, l_flags,
                  "1484", &qid.type, &qid.version, &qid.path,
                  &max_message_size);
  else
    err = p9_rpc (P9_OPEN_REQUEST,
                  "41", fid, core_mode,
                  "1484", &qid.type, &qid.version, &qid.path,
                  &max_message_size);

  if (!err)
    {
      pi->server_open_flags |= flags;
      /* Some servers are known to send a 0 iounit; ignore it.  */
      if (max_message_size > 0 &&
          max_message_size < pi->po->np->max_message_size)
        pi->po->np->max_message_size = max_message_size;
    }

  return err;
}

/* Clunk FID fire-and-forget.  The fid number is forgotten by the
   caller either way (fids are never reused client-side), so when
   the background submit cannot be used (outstanding cap hit, or
   the reader is dead) simply drop the clunk and let the server
   slot leak until disconnect.  Never fall back to a blocking
   p9_rpc here: callers hold np->lock, and a synchronous clunk can
   deadlock against the reading-token handoff (the background
   reader may consume the Rclunk header and keep the token while
   this thread sleeps holding np->lock).  That is exactly the
   wedge release-protid avoids by dropping.  Caller holds np->lock.  */
static void
p9_clunk_fid (uint32_t fid)
{
  error_t err;

  err = p9_rpc_noreply_try (P9_CLUNK_REQUEST, "4", fid);
  if (err)
    {
      /* Rate-limit the diagnostic: under sustained cap saturation
         this would otherwise log once per dropped fid. */
      static _Atomic unsigned int drops;
      unsigned int n = atomic_fetch_add (&drops, 1);
      if (n == 0 || (n & 0x3FF) == 0)
        error (0, err, "Dropping clunk for fid %d (%u dropped so far)",
               fid, n + 1);
    }
}

error_t
p9_ensure_open (struct protid *pi, int flags)
{
  error_t err;
  uint32_t new_fid;
  uint16_t n_qids;
  boolean_t aliased, is_dir;

  /* Check if it's already open with (at least) those flags.  */
  if ((pi->server_open_flags & flags) == flags)
    return 0;

  /* TODO: Do the below requests concurrently.  */

  if (pi->walk_fid == P9_NO_FID)
    return EBADF;

  /* Directories are never opened for I/O by the lookup path, and
     their walk fid must stay walkable for child lookups, readdir
     dup walks, and the io_map pager dup.  Opening it in place
     would make every later Twalk-from-this-fid depend on the
     server cloning opened fids, which the 9P2000.L spec does not
     guarantee.  Keep directories on the classic dup shape: a
     separate io fid, walk fid left unopened.  */
  is_dir = (pi->po->np->qid.type & (P9_MODE_DIR >> 24)) != 0;

  /* An opened fid cannot be re-opened, so an access-mode upgrade
     cannot happen in place: retire the opened fid and open a fresh
     one.  Created files alias walk_fid == io_fid (one fid, opened
     by Tlcreate); clunking it would destroy the walk fid too, so
     there the alias is broken first with a dup to serve as the new
     walk fid, then the old fid is retired.  Every other first open
     of a regular file happens directly on the walk fid, saving the
     dup Twalk.  */
  aliased = (pi->io_fid != P9_NO_FID && pi->io_fid == pi->walk_fid);
  if (pi->io_fid != P9_NO_FID && pi->server_open_flags != 0)
    {
      if (aliased)
        {
          new_fid = p9_fid_alloc ();
          err = p9_rpc (P9_WALK_REQUEST,
                        "442", pi->walk_fid, new_fid, 0,
                        "2", &n_qids);
          if (err)
            return err;
          pi->walk_fid = new_fid;
          p9_clunk_fid (pi->io_fid);
        }
      else
        p9_clunk_fid (pi->io_fid);
      pi->io_fid = P9_NO_FID;
      pi->server_open_flags = 0;
    }

  /* Regular files: open the walk fid in place.  On failure fall
     through to the classic dup shape below, which also covers
     servers that cannot open a fid in place at all.  */
  if (!is_dir)
    {
      err = p9_open_fid (pi, pi->walk_fid, flags);
      if (!err)
        {
          pi->io_fid = pi->walk_fid;
          return 0;
        }
    }

  /* Classic shape: walk a fresh fid from the walk fid and open
     that, leaving walk_fid unopened for stat/lookup.  Reaching
     here with an io_fid set means the in-place open above failed
     while an unopened io fid from an earlier partial attempt
     still exists; retire it before walking a replacement.  */
  if (pi->io_fid != P9_NO_FID && pi->io_fid != pi->walk_fid)
    {
      p9_clunk_fid (pi->io_fid);
      pi->io_fid = P9_NO_FID;
    }

  new_fid = p9_fid_alloc ();
  err = p9_rpc (P9_WALK_REQUEST,
                "442", pi->walk_fid, new_fid, 0,
                "2", &n_qids);
  if (err)
    return err;

  pi->io_fid = new_fid;
  err = p9_open_fid (pi, new_fid, flags);
  if (err)
    {
      /* Retire the fid we just walked so the protid does not carry
         a known-unopenable fid into the next call.  */
      p9_clunk_fid (new_fid);
      pi->io_fid = P9_NO_FID;
    }
  return err;
}

char *
p9_fetch_link_target (struct node *np, uint32_t fid, error_t *err)
{
  char *target = NULL;
  char *copy;

  if (np->link_target)
    {
      copy = strdup (np->link_target);
      *err = copy ? 0 : ENOMEM;
      return copy;
    }

  *err = p9_rpc (P9_READLINK_REQUEST,
                 "4", fid,
                 "s", &target);
  if (*err)
    return NULL;

  np->link_target = strdup (target ? target : "");
  if (!np->link_target)
    {
      free (target);
      *err = ENOMEM;
      return NULL;
    }
  free (target);
  copy = strdup (np->link_target);
  *err = copy ? 0 : ENOMEM;
  return copy;
}
