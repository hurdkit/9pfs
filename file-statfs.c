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
#include <string.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>

/* Linux reports the 9P superblock magic in statfs f_type.  Hurd's
   fsys_statfsbuf f_type is the FSTYPE_* namespace, which has no 9P
   value, so FSTYPE_MISC (already used for st_fstype in io-stat.c)
   is the closest fit; the numeric block/file counts below are what
   df actually displays.  */
#define P9_FSTYPE FSTYPE_MISC

/* QEMU's local 9p server answers Tstatfs with Rstatfs fields
   type[u32], bsize[u32], blocks/bfree/bavail/files/ffree/fsid[u64],
   namelen[u32] -- in p9-rpc format digits "448888884".  Servers
   without Tstatfs (including all pre-2000.L dialects) get a
   minimal synthetic answer so df does not fail on the mount, but
   real errors (auth, I/O) propagate: only ENOSYS/EOPNOTSUPP mean
   "not implemented".  */
error_t
S_file_statfs (struct protid *protid, fsys_statfsbuf_t *statbuf)
{
  error_t err;
  struct node *np;
  uint32_t type, bsize, namelen;
  uint64_t blocks, bfree, bavail, files, ffree, fsid;

  if (!protid)
    return EOPNOTSUPP;

  np = protid->po->np;

  memset (statbuf, 0, sizeof (*statbuf));
  statbuf->f_type = P9_FSTYPE;
  statbuf->f_bsize = 4096;
  statbuf->f_frsize = 4096;
  statbuf->f_namelen = 255;

  /* Mount flags, mirroring libdiskfs (libdiskfs/file-statfs.c):
     f_flag carries the ST_* bits df reads back.  */
  if (p9_readonly)
    statbuf->f_flag |= ST_RDONLY;
  if (p9_nosuid)
    statbuf->f_flag |= ST_NOSUID;
  if (p9_noexec)
    statbuf->f_flag |= ST_NOEXEC;

  if (p9_version < P9_VERSION_2000_L)
    return 0;

  pthread_mutex_lock (&np->lock);
  err = p9_rpc (P9_STATFS_REQUEST,
                "4", protid->walk_fid,
                "448888884", &type, &bsize, &blocks, &bfree, &bavail,
                &files, &ffree, &fsid, &namelen);
  pthread_mutex_unlock (&np->lock);
  if (err)
    {
      if (err == ENOSYS || err == EOPNOTSUPP)
        /* Server without Tstatfs: keep the synthetic answer.  */
        return 0;
      return err;
    }

  if (bsize)
    {
      statbuf->f_bsize = bsize;
      statbuf->f_frsize = bsize;
    }
  statbuf->f_blocks = blocks;
  statbuf->f_bfree = bfree;
  statbuf->f_bavail = bavail;
  statbuf->f_files = files;
  statbuf->f_ffree = ffree;
  statbuf->f_favail = ffree;
  if (namelen)
    statbuf->f_namelen = namelen;
  /* __fsid_t is __UQUAD_TYPE (64-bit) on this target, matching
     the Rstatfs fsid width; cast through __fsid_t for clarity. */
  statbuf->f_fsid = (__fsid_t) fsid;

  return 0;
}
