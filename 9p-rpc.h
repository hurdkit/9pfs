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

#include "9p.h"
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>
#include <error.h>
#include <hurd/ihash.h>

#define P9_STAT_BASIC "2241484448ssss"

/* Describes a thread interested in receiving an expected response
   with the given tag.  Once this response is received, also contains
   its header.  */
struct p9_response_interest
{
  pthread_cond_t cond;  /* the thread waits on this */
  uint16_t tag;  /* this tag is expected / was received */
  uint32_t size;  /* this size was received, or 0 while not received */
  unsigned char type; /* this type was received */
  hurd_ihash_locp_t locp;
  /* Set for a fire-and-forget request.  No thread waits on the
     condition variable.  Whoever reads the reply consumes it.  */
  int background;
  /* Request type of a background request, so its collector knows
     which reply shape to expect: P9_WRITE_REQUEST replies carry a
     count, P9_CLUNK_REQUEST replies carry nothing.  Unused for
     foreground interests.  */
  enum p9_message_type bg_request_type;
};

/* The characters supported inside FORMAT are:

   1 -- 1-byte integer
   2 -- 2-byte integer
   4 -- 4-byte integer
   8 -- 8-byte integer
   d -- a blob of data
   s -- a string
   S -- an array of strings (send only)
   Q -- an array of qids (recv only)
   ? -- the rest is optional (recv only)

   The integers are passed by value on send, and by out-pointer on recv.
   A string is passed as (const char *) on send, and (const char **) on
   recv, into which the string buffer is malloced.  Data blobs are passed
   as a uint32_t size + buffer ptr on send and uint32_t *size + buffer ptr
   on recv; it's an error if more data is received than *size, and *size is
   updated to reflect the amount actually received.  A borrowed blob 'D'
   is passed like a data blob on send, but its bytes are never copied
   into the send buffer: the 4-byte size is serialized, then the blob is
   written straight from the caller's memory with writev.  The caller
   must keep the blob alive until p9_send returns, and 'D' must be the
   last field of the format.  An array of strings is
   passed in as (const char * const *) and should be null-terminated; the
   strings themselves can be either null-terminated or '/'-terminated.  An
   array of qids is passed in as uint16_t *count, struct p9_qid **qbuf, and
   malloced on return.  The '?' must correspond to an (int *) that will be
   set to 1 if more data was available in the message, or to 0 otherwise.
   */

uint32_t p9_serialized_size (const char *format, ...);

/* Register the interest in response with the message dispatch machinery.
   Do this before sending the request, otherwise it'll be racing against
   receiving the response and dispatching it.  */
error_t p9_register_interest (struct p9_response_interest *interest);

error_t p9_send (enum p9_message_type type,
                 uint16_t tag, const char *fmt, ...);

error_t p9_recv (struct p9_response_interest *interest,
                 enum p9_message_type request_type,
                 const char *fmt, ...);

/* Register interest, send, receive.  */
error_t p9_rpc (enum p9_message_type request_type,
                const char *request_format, ...);

/* Send a request the way p9_rpc does, but return without waiting for
   the reply.  The reply is collected in the background.  Its outcome,
   including errors, is only logged, never reported to the client.
   Used for writes (write-behind) and clunks: fids are never reused
   client-side, so an unanswered Tclunk cannot corrupt a later
   request, and the sync paths that need ordering still drain
   outstanding background requests first.  */
error_t p9_rpc_noreply (enum p9_message_type request_type,
                        const char *request_format, ...);

/* Like p9_rpc_noreply, but never blocks waiting for the outstanding
   cap to drain: returns EAGAIN instead when the cap is hit.  For
   callers that must not sleep (port release destructors), which
   fall back to a synchronous request.  Returns EIO when the
   background machinery is dead, so callers need only distinguish
   EAGAIN from other errors.  */
error_t p9_rpc_noreply_try (enum p9_message_type request_type,
                            const char *request_format, ...);

/* Wait until no fire-and-forget write is outstanding, or until the
   connection is known to be dead.  Called by sync paths before they
   rely on server state.  */
void p9_wait_bg_writes (void);

/* Wait until fewer than MAX fire-and-forget requests are outstanding.
   Called by p9_rpc_noreply itself to bound the interest table: at the
   cap the sender waits for replies to arrive first.  */
void p9_wait_bg_requests_outstanding (uint32_t max);

/* Send the peropen's coalesced write buffer (io-write.c) as one
   fire-and-forget T-write.  Caller holds np->lock.  Clears the
   buffer even on error (write-behind loss policy).  Declared here
   rather than in 9pfs.h because 9p-rpc.h is included first by most
   handlers; struct protid is complete via 9pfs.h in includers.  */
struct protid;
error_t p9_flush_wbuf (struct protid *protid);

/* Whether fire-and-forget requests can be sent right now.  When this
   returns false, fall back to the synchronous path.  */
int p9_bg_writes_usable (void);

/* Start the background reader thread.  Call once at startup.  */
void p9_start_bg_reader (void);
