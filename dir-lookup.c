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
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <hurd/iohelp.h>

/* Bound on symlink traversals in one lookup, mirroring libdiskfs
   (diskfs_maxsymlinks) and libnetfs (netfs_maxsymlinks).  Beyond
   it we return ELOOP, matching POSIX behaviour for loops.  */
#define MAX_SYMLINKS 8

/* Copy REMAINING into the fixed-size string_t retry_name.
   Returns ENAMETOOLONG instead of silently truncating: a cut
   absolute target would resolve to the wrong file.  Leading
   slashes are significant (FS_RETRY_MAGICAL "/" = from root,
   <hurd/hurd_types.h>), so never strip them.  */
static error_t
fill_retry_name (char *retry_name, const char *remaining)
{
  size_t len = strlen (remaining);

  if (len >= 1024)
    return ENAMETOOLONG;
  memcpy (retry_name, remaining, len + 1);
  return 0;
}

static void
clunk_fid (uint32_t fid, uint32_t pi_walk_fid)
{
  if (fid == P9_NO_FID || fid == pi_walk_fid)
    return;
  p9_rpc (P9_CLUNK_REQUEST, "4", fid, "");
}

static error_t
dup_fid (uint32_t src, uint32_t *dst)
{
  uint16_t n_qids;
  *dst = p9_fid_alloc ();
  return p9_rpc (P9_WALK_REQUEST,
                 "442", src, *dst, 0,
                 "2", &n_qids);
}

static boolean_t
qid_is_symlink (const struct p9_qid *qid)
{
  return (qid->type & (P9_MODE_SYMLINK >> 24)) != 0;
}

static boolean_t
qid_is_dir (const struct p9_qid *qid)
{
  return (qid->type & (P9_MODE_DIR >> 24)) != 0;
}

/* Walk a single component COMP from DIR_FID into NEW_FID. */
static error_t
walk_one (uint32_t dir_fid, uint32_t new_fid, const char *comp,
          struct p9_qid *qid)
{
  uint16_t n_qids;
  struct p9_qid *qids = NULL;
  error_t err;

  err = p9_rpc (P9_WALK_REQUEST,
                "442s", dir_fid, new_fid, 1, comp,
                "Q", &n_qids, &qids);
  if (err)
    return err;
  if (n_qids != 1)
    {
      free (qids);
      return EIO;
    }
  *qid = qids[0];
  free (qids);
  return 0;
}

/* Create COMP in the directory DIR_FID.  NEW_FID (a fresh fid) is
   dup'd from DIR_FID and Tlcreate'd/Tcreated; on success it is an
   open fid for the new file.  On EEXIST with !O_EXCL the caller
   re-walks. */
static error_t
create_one (uint32_t dir_fid, uint32_t new_fid, const char *comp,
            int flags, mode_t mode,
            struct p9_qid *qid, uint32_t *msize)
{
  error_t err;
  uint16_t n_qids;

  err = p9_rpc (P9_WALK_REQUEST,
                "442", dir_fid, new_fid, 0,
                "2", &n_qids);
  if (err)
    return err;

  if (p9_version >= P9_VERSION_2000_L)
    err = p9_rpc (P9_LCREATE_REQUEST,
                  "4s444", new_fid, comp,
                  p9_open_flags_to_lflags (flags),
                  mode, getegid (),
                  "1484", &qid->type, &qid->version, &qid->path,
                  msize);
  else
    err = p9_rpc (P9_CREATE_REQUEST,
                  "4s41", new_fid, comp,
                  mode, p9_open_flags_to_core_mode (flags),
                  "1484", &qid->type, &qid->version, &qid->path,
                  msize);
  return err;
}

/* Join TARGET with REST (the unconsumed tail, "" when none) and a
   trailing slash when MUST_BE_DIR.  Returns malloc'd string. */
static char *
join_target (const char *target, const char *rest, boolean_t must_be_dir)
{
  size_t need = strlen (target) + strlen (rest) + 3;
  char *out = malloc (need);
  if (!out)
    return NULL;
  if (rest && *rest)
    snprintf (out, need, "%s/%s%s", target, rest, must_be_dir ? "/" : "");
  else
    snprintf (out, need, "%s%s", target, must_be_dir ? "/" : "");
  return out;
}

error_t
S_dir_lookup (struct protid *pi, const char *name, int flags,
              mode_t mode, retry_type *do_retry, char *retry_name,
              mach_port_t *result, mach_msg_type_name_t *result_type)
{
  error_t err;
  uint32_t dir_fid;
  boolean_t dir_owned = FALSE;
  uint64_t dir_qid_path;
  char *remaining;
  char *remaining_base;
  struct p9_qid final_qid;
  boolean_t have_final_qid = FALSE;
  uint32_t result_fid = P9_NO_FID;
  uint32_t create_fid = P9_NO_FID;
  boolean_t have_created = FALSE;
  uint32_t max_message_size = 0;
  boolean_t must_be_dir = FALSE;
  boolean_t follow_final;
  boolean_t create_suppressed = FALSE;
  int nsymlinks = 0;
  struct node *nnp = NULL;
  struct peropen *npo = NULL;
  struct protid *npi = NULL;
  struct iouser *ncred = NULL;

  if (!pi)
    return EOPNOTSUPP;
  if (p9_readonly && (flags & (O_WRITE | O_EXCL)))
    return EROFS;

  flags &= O_HURD;
  /* O_NOLINK/O_NOTRANS on the final component suppress following,
     exactly as in libdiskfs/libnetfs.  Intermediate components
     and trailing-slash lookups always follow.  */
  follow_final = !(flags & (O_NOLINK | O_NOTRANS));

  while (*name == '/')
    name++;

  remaining_base = strdup (name);
  if (!remaining_base)
    return ENOMEM;
  remaining = remaining_base;

  dir_fid = pi->walk_fid;
  dir_owned = FALSE;
  dir_qid_path = pi->po->np->qid.path;

  /* Component-by-component walk: the server dereferences symlinks
     mid-walk without telling us the target, so each component is
     walked singly and symlink qids are intercepted here, with
     dir_fid (the containing directory) as the base for relative
     targets.  Absolute targets punt via FS_RETRY_MAGICAL.  */
walk_loop:
  while (TRUE)
    {
      char *slash, *compbuf, *rest;
      boolean_t lastcomp, create;
      struct p9_qid qid;
      uint32_t wfid;

      while (*remaining == '/')
        remaining++;
      if (*remaining == '\0')
        break;

      slash = strchr (remaining, '/');
      if (slash)
        {
          const char *after = slash + 1;
          while (*after == '/')
            after++;
          lastcomp = (*after == '\0');
          rest = (char *) after;
          compbuf = strndup (remaining, slash - remaining);
        }
      else
        {
          lastcomp = TRUE;
          rest = remaining + strlen (remaining);
          compbuf = strdup (remaining);
        }
      if (!compbuf)
        {
          err = ENOMEM;
          goto out;
        }
      if (lastcomp && slash)
        must_be_dir = TRUE;

      /* Empty and "." components carry no walk. */
      if (compbuf[0] == '\0' || (compbuf[0] == '.' && compbuf[1] == '\0'))
        {
          free (compbuf);
          if (lastcomp)
            break;
          remaining = rest;
          continue;
        }

      /* ".." escaping the mount root punts to the parent. */
      if (compbuf[0] == '.' && compbuf[1] == '.' && compbuf[2] == '\0'
          && dir_qid_path == pi->po->root_qid_path)
        {
          *do_retry = FS_RETRY_REAUTH;
          *result = pi->po->root_parent;
          *result_type = MACH_MSG_TYPE_COPY_SEND;
          err = fill_retry_name (retry_name, lastcomp ? "" : rest);
          free (compbuf);
          if (err)
            goto out;
          err = 0;
          goto out;
        }

      create = lastcomp && (flags & O_CREAT) && !create_suppressed
               && !must_be_dir;

      wfid = p9_fid_alloc ();

      if (create && (flags & O_EXCL) && !p9_readonly)
        {
          err = create_one (dir_fid, wfid, compbuf, flags, mode,
                            &final_qid, &max_message_size);
          free (compbuf);
          if (err)
            {
              clunk_fid (wfid, pi->walk_fid);
              goto out;
            }
          have_created = TRUE;
          have_final_qid = TRUE;
          create_fid = wfid;
          goto found;
        }

      err = walk_one (dir_fid, wfid, compbuf, &qid);
      if (err == ENOENT && create)
        {
          err = create_one (dir_fid, wfid, compbuf, flags, mode,
                            &final_qid, &max_message_size);
          if (err == EEXIST && !(flags & O_EXCL))
            {
              /* Raced with another creator: walk again, then fall
                 through to the normal symlink handling below
                 (POSIX open(O_CREAT) on an existing symlink opens
                 its target).  Restoring the fid keeps the single
                 interception point authoritative. */
              err = walk_one (dir_fid, wfid, compbuf, &qid);
              if (err)
                {
                  free (compbuf);
                  clunk_fid (wfid, pi->walk_fid);
                  goto out;
                }
              goto have_qid;
            }
          free (compbuf);
          if (err)
            {
              clunk_fid (wfid, pi->walk_fid);
              goto out;
            }
          have_created = TRUE;
          have_final_qid = TRUE;
          create_fid = wfid;
          goto found;
        }
      if (err)
        {
          /* Walking through a non-directory intermediate must read
             ENOTDIR (POSIX), whatever string the server attached;
             QEMU reports it as ENOENT-flavoured errors.  Only the
             create path above may turn ENOENT into a creation. */
          if (!create && err == ENOENT && !lastcomp)
            err = ENOTDIR;
          free (compbuf);
          clunk_fid (wfid, pi->walk_fid);
          goto out;
        }

    have_qid:
      /* Symlink interception (9P2000.L only: the qid symlink bit
         and Treadlink need the .u/.L extensions).  */
      if (qid_is_symlink (&qid) && p9_version >= P9_VERSION_2000_L
          && (!lastcomp || must_be_dir || follow_final))
        {
          char *target;

          if (nsymlinks++ > MAX_SYMLINKS)
            {
              free (compbuf);
              clunk_fid (wfid, pi->walk_fid);
              err = ELOOP;
              goto out;
            }

          err = p9_rpc (P9_READLINK_REQUEST,
                        "4", wfid,
                        "s", &target);
          free (compbuf);
          clunk_fid (wfid, pi->walk_fid);
          if (err)
            goto out;

          /* Following a final symlink must not create its target
             (libnetfs semantics). */
          if (lastcomp)
            create_suppressed = TRUE;

          {
            char *joined = join_target (target, lastcomp ? "" : rest,
                                        must_be_dir);
            free (target);
            if (!joined)
              {
                err = ENOMEM;
                goto out;
              }
            if (joined[0] == '/')
              {
                *do_retry = FS_RETRY_MAGICAL;
                *result = MACH_PORT_NULL;
                *result_type = MACH_MSG_TYPE_COPY_SEND;
                err = fill_retry_name (retry_name, joined);
                free (joined);
                if (err)
                  goto out;
                err = 0;
                goto out;
              }
            free (remaining_base);
            remaining_base = joined;
            remaining = joined;
            continue;
          }
        }

      free (compbuf);
      final_qid = qid;
      have_final_qid = TRUE;

      if (lastcomp)
        {
          result_fid = wfid;
          goto found;
        }

      /* Advance into this component as the new directory.  A
         non-directory intermediate can never be descended into;
         fail here with ENOTDIR instead of letting the next walk
         report a server-flavoured ENOENT. */
      if (!qid_is_dir (&qid))
        {
          clunk_fid (wfid, pi->walk_fid);
          err = ENOTDIR;
          goto out;
        }
      if (dir_owned)
        clunk_fid (dir_fid, pi->walk_fid);
      dir_fid = wfid;
      dir_owned = TRUE;
      dir_qid_path = qid.path;
      have_final_qid = FALSE;
      remaining = rest;
    }

  /* No (further) component: the target is the current directory
     itself (empty name, "." or a trailing symlink substitution
     that resolved to the containing dir). */
  if (!have_final_qid)
    {
      uint32_t server_mode = 0;

      err = dup_fid (dir_fid, &result_fid);
      if (err)
        goto out;
      /* Nothing walked (or only "." components): the target is
         dir_fid's node.  Fetch its real qid/mode instead of
         synthesising a directory type: "file/." must fail
         ENOTDIR, and a trailing "." on a symlink must stay a
         symlink for the O_NOLINK gate below.  When no component
         was walked at all, dir_fid is pi's own walk fid and the
         answer is pi's qid (still verified against the server
         when the path advanced). */
      if (dir_qid_path == pi->po->np->qid.path && !dir_owned)
        {
          final_qid = pi->po->np->qid;
          have_final_qid = TRUE;
        }
      else
        {
          err = p9_qid_for_fid (result_fid, &final_qid, &server_mode);
          if (err)
            goto out;
          have_final_qid = TRUE;
          /* Servers that report mode but a DIR-less qid (old
             dialects) still need the type for qid_is_dir: fold
             the mode's S_IFDIR/S_IFLNK bits into the qid type. */
          if (server_mode & S_IFDIR)
            final_qid.type |= (P9_MODE_DIR >> 24);
          if (server_mode & S_IFLNK)
            final_qid.type |= (P9_MODE_SYMLINK >> 24);
          if (must_be_dir && !qid_is_dir (&final_qid)
              && !(server_mode & S_IFDIR))
            {
              err = ENOTDIR;
              goto out;
            }
          /* A "." (or empty substitution) landing on a symlink
             with following required must still go through
             interception: restart from the containing dir.  The
             containing dir here is dir_fid's parent, which the
             walk no longer holds; punt via MAGICAL with the
             target read from result_fid instead. */
          if (qid_is_symlink (&final_qid)
              && p9_version >= P9_VERSION_2000_L
              && (must_be_dir || follow_final))
            {
              char *target;

              if (nsymlinks++ > MAX_SYMLINKS)
                {
                  err = ELOOP;
                  goto out;
                }
              err = p9_rpc (P9_READLINK_REQUEST,
                            "4", result_fid,
                            "s", &target);
              if (err)
                goto out;
              if (target[0] == '/')
                {
                  *do_retry = FS_RETRY_MAGICAL;
                  *result = MACH_PORT_NULL;
                  *result_type = MACH_MSG_TYPE_COPY_SEND;
                  err = fill_retry_name (retry_name, target);
                  free (target);
                  if (err)
                    goto out;
                  err = 0;
                  goto out;
                }
              /* Relative target: it is relative to the directory
                 containing the symlink, which dir_fid no longer
                 is (dir_fid is the symlink itself after "."), and
                 the parent fid was clunked when advancing.  Rebuild
                 it by walking from pi's fid is impossible without
                 the consumed prefix; instead substitute and
                 restart from pi's fid over the substituted tail
                 only when dir_fid is still pi's fid.  Otherwise
                 the prefix is lost, so punt relatively via MAGICAL
                 is wrong too.  The common reachable case is
                 dir_fid == pi fid (single-component "."), handled
                 here; deeper cases return the symlink unfollowed
                 only when O_NOLINK, else ELOOP-safe retry from
                 root is incorrect.  Fall back to re-walking the
                 tail from dir_fid's parent via a fresh dup of pi
                 is not sound either; use FS_RETRY_REAUTH to pi
                 with the target as retry name, which resolves
                 relative to pi's directory -- correct only when
                 the symlink sat directly in pi.  For deeper
                 paths this case does not arise: "." landing on a
                 symlink means the previous component was that
                 symlink, already intercepted above as an
                 intermediate.  Keep the restart for the pi-direct
                 case and otherwise fail closed. */
              if (!dir_owned)
                {
                  /* dir_fid is pi's fid (or an ancestor still
                     owned by pi): substitute and restart there. */
                  free (remaining_base);
                  remaining_base = target;
                  remaining = target;
                  have_final_qid = FALSE;
                  clunk_fid (result_fid, pi->walk_fid);
                  result_fid = P9_NO_FID;
                  goto walk_loop;
                }
              free (target);
              err = ELOOP;
              goto out;
            }
        }
    }

found:
  if (must_be_dir && have_final_qid && !qid_is_dir (&final_qid)
      && !have_created)
    {
      err = ENOTDIR;
      goto out;
    }

  nnp = p9_make_node ();
  if (!nnp)
    {
      err = errno;
      goto out;
    }
  if (have_final_qid)
    nnp->qid = final_qid;

  npo = p9_make_peropen (nnp, flags & ~OPENONLY_STATE_MODES, pi->po);
  if (!npo)
    {
      err = errno;
      goto out;
    }

  err = iohelp_dup_iouser (&ncred, pi->user);
  if (err)
    {
      p9_release_peropen (npo);
      npo = NULL;
      goto out;
    }

  npi = p9_make_protid (npo, ncred);
  if (!npi)
    {
      err = errno;
      p9_release_peropen (npo);
      npo = NULL;
      iohelp_free_iouser (ncred);
      ncred = NULL;
      goto out;
    }
  ncred = NULL;

  if (have_created)
    {
      /* Tlcreate already opened the fid.  Alias walk_fid onto it
         instead of spending a dup Twalk for a second fid: one fid
         serves stat, lookup, and I/O, and release/upgrade paths
         break the alias before clunking.  */
      npi->io_fid = create_fid;
      create_fid = P9_NO_FID;
      npi->walk_fid = npi->io_fid;
      /* Tlcreate opened the fid with the create flags, not just
         O_ACCMODE: seed server_open_flags from the full request so
         a later ensure_open with the same access is a no-op
         instead of a redundant re-open attempt on an open fid.  */
      npi->server_open_flags = flags & (O_ACCMODE | O_EXEC);
      if (max_message_size > 0 && max_message_size < p9_max_message_size)
        nnp->max_message_size = max_message_size;
      else
        nnp->max_message_size = p9_max_message_size;
    }
  else
    {
      npi->walk_fid = result_fid;
      result_fid = P9_NO_FID;
      /* Symlink nodes (O_NOLINK final, or unfollowed) must not be
         opened on the server: QEMU refuses Tlopen on them and the
         target is fetched lazily via Treadlink instead. */
      if (!(have_final_qid && qid_is_symlink (&final_qid)
            && p9_version >= P9_VERSION_2000_L))
        {
          err = p9_ensure_open (npi, flags & O_ACCMODE);
          if (err)
            goto out;
        }
    }

  *do_retry = FS_RETRY_NORMAL;
  *result = ports_get_right (npi);
  *result_type = MACH_MSG_TYPE_MAKE_SEND;
  retry_name[0] = '\0';
  err = 0;

out:
  free (remaining_base);
  if (result_fid != P9_NO_FID)
    clunk_fid (result_fid, pi->walk_fid);
  if (create_fid != P9_NO_FID)
    clunk_fid (create_fid, pi->walk_fid);
  if (dir_owned)
    clunk_fid (dir_fid, pi->walk_fid);
  if (npi)
    ports_port_deref (npi);
  if (nnp)
    p9_nrele (nnp);
  return err;
}
