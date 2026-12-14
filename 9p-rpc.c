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

#include "9p-rpc.h"
#include "9p-err.h"
#include "9pfs.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/uio.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <error.h>
#include <assert-backtrace.h>
#include <hurd/ihash.h>

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static struct hurd_ihash interest_table
  = HURD_IHASH_INITIALIZER (offsetof (struct p9_response_interest, locp));
static int some_thread_is_reading = 0;
/* Tag 0xFFFF (NOTAG) is reserved by the protocol for tagless
   messages; tag 0 is held by the one-shot Tversion at startup.
   The allocator starts at 1 and wraps 0xFFFE -> 1, skipping both
   reserved values.  A plain incrementing uint16_t handed out
   NOTAG after 65535 requests (~2200 create+unlink cycles here):
   the server then answers tagless with NOTAG, which collides
   with the still-long-lived early interest and poisons the
   connection for every later RPC.  Skipping reserved tags on
   wrap keeps every wraparound safe.  Wrap onto an in-flight tag
   remains impossible in practice: the outstanding cap (128) is
   far below the 65534-tag space.  */
#define P9_NOTAG 0xFFFFu
static uint16_t next_tag = 1;

static pthread_mutex_t write_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Fire-and-forget machinery.

   S_io_write can send a T-write and return without waiting for the
   server to confirm it, and releasing a protid can send its Tclunks
   the same way.  Such requests are registered in the interest table
   like any other, but no thread waits on their condition variables.
   Replies are collected by whoever reads them off the connection:
   the background reader thread, or a foreground thread that happens
   to be reading when a reply arrives.

   Scope choice: the outstanding count and the drain condition are
   global, not per node.  A sync on any file waits for every
   outstanding background request in the whole filesystem.  That is
   the simplest correct scope for a single shared 9P connection.  */
/* Background write-behind state: the wakeup and drain conditions, the
   outstanding write count, and the reader lifecycle flags.  */
struct p9_background {
  pthread_cond_t work_cond;
  pthread_cond_t drain_cond;
  uint32_t outstanding;
  /* Set when the background reader dies, so the connection is broken.
   * Atomic: every read and write of it is an explicit atomic, several
   * of them outside the mutex, see p9_bg_writes_usable and
   * p9_rpc_noreply.  */
  atomic_int dead;
  /* Set by the caller that starts the reader, with a compare and
     exchange so that two callers cannot both start one.  Cleared
     again only when thread creation fails, which lets a later call
     retry.  */
  atomic_int reader_started;
};

static struct p9_background bg = {
  .work_cond = PTHREAD_COND_INITIALIZER,
  .drain_cond = PTHREAD_COND_INITIALIZER,
  .dead = 0,
};

/* Cap on unacknowledged fire-and-forget requests.  Bounds the
   interest table and the tags one sender can hold.  At the cap the
   sender waits for replies to arrive first.  */
#define P9_BG_MAX_OUTSTANDING 128

static void p9_collect_bg_reply (struct p9_response_interest *interest);

/* The header at the front of every 9P message: a 4-byte
   little-endian size counting the whole message including the
   header, a 1-byte type, and a 2-byte little-endian tag.  */
struct p9_header
{
  uint32_t size;
  unsigned char type;
  uint16_t tag;
} __attribute__ ((packed));

_Static_assert (sizeof (struct p9_header) == 7,
                "the 9P message header is 7 bytes");

/* A blob segment that is sent straight out of the caller's memory
   instead of being copied into the send buffer.  Registered by the
   'D' format specifier, which must be the last field of the message.  */
struct p9_send_borrow
{
  const void *ptr;
  size_t len;
};

/* A heap buffer that grows on demand.  */
struct p9_buffer
{
  unsigned char *buffer;
  size_t size;
};

/* Heap buffer holding the message being sent.  Starts at 64 KiB,
   which covers version negotiation, and grows to fit larger
   messages.  Guarded by write_mutex.  */
static struct p9_buffer p9_send_buffer;

/* Persistent receive stream buffer.  The connection is a byte
   stream (the virtio-9p char device, or a socket), so every reply
   used to cost two device_read Mach RPCs: a 7-byte header read,
   then a body read into a shared scratch buffer that the parse
   then copied field by field into its destinations.  Instead, one
   buffered stream feeds every reader: bytes already pulled from
   the connection stay here (pushback for over-read), headers are
   assembled from it without a syscall when possible, and message
   bodies are read straight into their parse destinations with the
   stream as the only staging.  Guarded by the reading token
   (some_thread_is_reading): only the token holder touches it.  */
static struct p9_buffer p9_recv_stream;
static unsigned char *p9_recv_pos;   /* first unconsumed byte */
static unsigned char *p9_recv_fill;  /* one past the last valid byte */

/* Fetch granularity for the stream buffer.  Large enough that a
   typical reply arrives in one device_read, small enough that
   over-read waste stays bounded.  Grows to fit a single stream
   read that must hold a whole message header plus body prefix.  */
#define P9_RECV_CHUNK_SIZE (64 * 1024)
#define P9_MIN_BUFFER_SIZE P9_RECV_CHUNK_SIZE

error_t
p9_register_interest (struct p9_response_interest *interest)
{
  error_t err;

  pthread_mutex_lock (&mutex);
  interest->tag = next_tag++;
  if (next_tag == 0 || next_tag == P9_NOTAG)
    next_tag++;
  err = hurd_ihash_add (&interest_table, interest->tag, interest);
  pthread_mutex_unlock (&mutex);

  return err;
}

/* Ensure at least N bytes are buffered in the receive stream,
   compacting unconsumed bytes to the buffer start and growing the
   buffer when one field needs more than a chunk.  Reading past
   the field is fine: surplus bytes stay buffered (pushback) for
   the next field or message.  Only the reading-token holder may
   call this.  */
static error_t
p9_stream_ensure (size_t n)
{
  size_t avail = (size_t) (p9_recv_fill - p9_recv_pos);

  if (avail >= n)
    return 0;

  /* Compact: move the unconsumed tail to the start.  */
  if (avail > 0 && p9_recv_pos != p9_recv_stream.buffer)
    memmove (p9_recv_stream.buffer, p9_recv_pos, avail);
  p9_recv_pos = p9_recv_stream.buffer;
  p9_recv_fill = p9_recv_stream.buffer + avail;

  /* Invariant: buffered bytes can never exceed the buffer.  A
     violation here means pos/fill accounting desynchronized (a
     programming error, not a server condition); fail the read
     instead of growing without bound on corrupt state.  */
  assert_backtrace (avail <= p9_recv_stream.size);

  if (p9_recv_stream.size < avail + n
      || p9_recv_stream.size < P9_RECV_CHUNK_SIZE)
    {
      size_t want = avail + n;
      unsigned char *grown;

      /* Growth is driven by a single field's need (n is a small
         field via p9_take, or the 7-byte header).  Clamp the
         result to a sane bound so a corrupt avail cannot force
         unbounded allocation; fields larger than the clamp are
         blobs and go through readn, not ensure.  */
      if (want < P9_RECV_CHUNK_SIZE)
        want = P9_RECV_CHUNK_SIZE;
      else if (want > P9_RECV_CHUNK_SIZE * 16)
        want = P9_RECV_CHUNK_SIZE * 16;
      grown = realloc (p9_recv_stream.buffer, want);
      if (!grown)
        return ENOMEM;
      p9_recv_pos = grown;
      p9_recv_fill = grown + avail;
      p9_recv_stream.buffer = grown;
      p9_recv_stream.size = want;
    }

  while (avail < n)
    {
      ssize_t nread;

      nread = read (p9_conn_in_fd, p9_recv_fill,
                    p9_recv_stream.size - avail);
      if (nread < 0)
        {
          if (errno == EINTR)
            continue;
          return errno;
        }
      if (nread == 0)
        /* The connection ended mid-message.  */
        return EIO;
      p9_recv_fill += nread;
      avail += (size_t) nread;
    }
  return 0;
}

/* Read exactly N bytes from the connection into BUF.  Buffered
   pushback bytes are served first; any remainder is read straight
   into BUF, so large payloads (Tread bodies) never stage through
   a scratch buffer.  The fd read is capped at the remaining
   count, so it can never consume bytes of the next message.
   Only the reading-token holder may call this.  */
static error_t
readn (void *buf, size_t n)
{
  unsigned char *p = buf;
  size_t avail = (size_t) (p9_recv_fill - p9_recv_pos);

  if (avail > 0)
    {
      size_t take = avail < n ? avail : n;
      memcpy (p, p9_recv_pos, take);
      p9_recv_pos += take;
      p += take;
      n -= take;
    }

  while (n > 0)
    {
      ssize_t nread = read (p9_conn_in_fd, p, n);

      if (nread < 0)
        {
          if (errno == EINTR)
            continue;
          return errno;
        }
      if (nread == 0)
        return EIO;
      p += nread;
      n -= (size_t) nread;
    }
  return 0;
}

/* Read one 7-byte message header into HEADER through the stream
   buffer: ensure fills the buffer (header plus as much body as one
   connection read delivers), so the common small reply costs a
   single connection read instead of a separate header read.  On a
   socket transport this also over-reads into the following reply,
   which stays buffered as pushback.  Only the reading-token holder
   may call this.  */
static error_t
p9_read_header (struct p9_header *header)
{
  error_t err;

  err = p9_stream_ensure (sizeof *header);
  if (err)
    return err;
  memcpy (header, p9_recv_pos, sizeof *header);
  p9_recv_pos += sizeof *header;
  return 0;
}

/* Write exactly N bytes from BUF to FD, looping over partial writes.
   Return 0 on success, or an error code on failure.  */
static error_t
writen (int fd, const void *buf, size_t n)
{
  const unsigned char *p = buf;

  while (n > 0)
    {
      ssize_t nwritten = write (fd, p, n);
      if (nwritten < 0)
        {
          if (errno == EINTR)
            continue;
          return errno;
        }
      if (nwritten == 0)
        return EIO;
      p += nwritten;
      n -= nwritten;
    }
  return 0;
}

/* Write exactly PREFIX_LEN bytes from PREFIX followed by BORROW_LEN
   bytes from BORROW to FD with a single writev, looping over partial
   writes across both segments.  Return 0 on success, or an error code
   on failure.  */
static error_t
writev_all (int fd, const void *prefix, size_t prefix_len,
            const void *borrow, size_t borrow_len)
{
  size_t total = prefix_len + borrow_len;
  size_t done = 0;

  while (done < total)
    {
      struct iovec iov[2];
      size_t off;
      ssize_t nwritten;

      /* Lay the two segments out so the next writev resumes at DONE.
         A segment that is fully written shrinks to zero length.  */
      if (done < prefix_len)
        {
          iov[0].iov_base = (char *) prefix + done;
          iov[0].iov_len = prefix_len - done;
          iov[1].iov_base = (void *) borrow;
          iov[1].iov_len = borrow_len;
        }
      else
        {
          off = done - prefix_len;
          iov[0].iov_base = NULL;
          iov[0].iov_len = 0;
          iov[1].iov_base = (char *) borrow + off;
          iov[1].iov_len = borrow_len - off;
        }

      nwritten = writev (fd, iov, 2);
      if (nwritten < 0)
        {
          if (errno == EINTR)
            continue;
          return errno;
        }
      if (nwritten == 0)
        return EIO;
      done += nwritten;
    }
  return 0;
}

/* Make sure BUF can hold a message of NEED bytes, growing it to at
   least the minimum buffer size.  The caller holds the lock that
   guards BUF.  */
static error_t
p9_grow_buffer (struct p9_buffer *buf, size_t need)
{
  unsigned char *buffer;

  if (need < P9_MIN_BUFFER_SIZE)
    need = P9_MIN_BUFFER_SIZE;
  if (need <= buf->size)
    return 0;

  buffer = realloc (buf->buffer, need);
  if (!buffer)
    return errno;
  buf->buffer = buffer;
  buf->size = need;
  return 0;
}

/* Decode a message header into its fields, converting from
   little-endian.  */
static void
p9_decode_header (const struct p9_header *header,
                  uint32_t *size, unsigned char *type, uint16_t *tag)
{
  *size = le32toh (header->size);
  *type = header->type;
  *tag = le16toh (header->tag);
}

static error_t
wait_for_header (struct p9_response_interest *interest)
{
  error_t err;
  struct p9_response_interest *other_interest;
  struct p9_header header;

  uint32_t size;
  unsigned char type;
  uint16_t tag;

  pthread_mutex_lock (&mutex);

 again:
  if (interest->size)
    {
      /* Somebody has read our message header; now it's up to us
         to read the body of the message.  The some_thread_is_reading
         token has been passed to us by whoever has read our header.  */
      assert_backtrace (some_thread_is_reading);
 read_our_header:
      hurd_ihash_locp_remove (&interest_table, interest->locp);
      pthread_mutex_unlock (&mutex);
      return 0;
    }

  if (some_thread_is_reading)
    {
      /* Wait for that thread to wake us up.  */
      err = pthread_hurd_cond_wait_np (&interest->cond, &mutex);
      if (err)
        {
          pthread_mutex_unlock (&mutex);
          // TODO: remove from ihash?
          return err;
        }
      goto again;
    }

  /* Noone else is reading, so we'll do it.  */
  some_thread_is_reading = 1;
  pthread_mutex_unlock (&mutex);

  /* Read a message header through the stream buffer, converting
     it from little-endian to native endianness.  Over-read stays
     buffered for the body parse that follows. */
  err = p9_read_header (&header);
  if (err)
    goto out;

  p9_decode_header (&header, &size, &type, &tag);

  pthread_mutex_lock (&mutex);

  /* See if we read the message we wanted.  */
  if (tag == interest->tag)
    {
      interest->size = size;
      interest->type = type;
      goto read_our_header;
    }

  other_interest = hurd_ihash_find (&interest_table, tag);
  if (!other_interest)
    {
      // TODO: unexpected message, but we still have to read it.
      assert_backtrace (0);
    }
  assert_backtrace (other_interest->tag == tag);
  if (other_interest->background)
    {
      /* No thread waits on this reply, so signalling it would be
         lost.  We hold the reading token, so consume the message
         right here, then go back to waiting for our own header.  */
      other_interest->size = size;
      other_interest->type = type;
      hurd_ihash_locp_remove (&interest_table, other_interest->locp);
      pthread_mutex_unlock (&mutex);
      p9_collect_bg_reply (other_interest);
      pthread_mutex_lock (&mutex);
      goto again;
    }
  /* Fill in the other interest with the header we've read.  */
  other_interest->size = size;
  other_interest->type = type;
  /* Wake it up, and wait for it to figure everything out.
     We pass it the some_thread_is_reading token.  */
  pthread_cond_signal (&other_interest->cond);
  goto again;

 out:
  pthread_mutex_lock (&mutex);
  some_thread_is_reading = 0;
  pthread_mutex_unlock (&mutex);
  return err;
}


static uint32_t
p9_vserialized_size (const char *format, va_list ap)
{
  uint32_t total_size = 0;
  const char *f, *ptr, * const *arr;
  uint32_t size;

  for (f = format; *f; f++)
    switch (*f)
      {
      case '1':
        va_arg (ap, unsigned);
        total_size += 1;
        break;

      case '2':
        va_arg (ap, unsigned);
        total_size += 2;
        break;

      case '4':
        va_arg (ap, uint32_t);
        total_size += 4;
        break;

      case '8':
        va_arg (ap, uint64_t);
        total_size += 8;
        break;

      case 'd':
      case 'D':
        size = va_arg (ap, uint32_t);
        total_size += 4;
        va_arg (ap, const char *);
        total_size += size;
        break;

      case 's':
        ptr = va_arg (ap, const char *);
        total_size += 2;
        total_size += strlen (ptr);
        break;

      case 'S':
        arr = va_arg (ap, const char * const *);
        while (*arr)
          {
            total_size += 2;
            total_size += strchrnul (*arr, '/') - *arr;
            arr++;
          }
        break;

      default:
        assert_backtrace (!"unimplemented format specifier");
      }

  return total_size;
}

uint32_t
p9_serialized_size (const char *format, ...)
{
  va_list ap;
  uint32_t size;

  va_start (ap, format);
  size = p9_vserialized_size (format, ap);
  va_end (ap);

  return size;
}

/* Serialize the message body described by FORMAT and *AP into BUF and
   return the position just past the last serialized byte.  The caller
   has sized BUF to hold the whole body.  A 'D' field is not copied
   into BUF: it is recorded in *BORROW for the caller to write out
   after the serialized prefix, so the returned position stops before
   the borrowed blob.  */
static unsigned char *
p9_do_vsend (const char *format, va_list *ap, unsigned char *buf,
             struct p9_send_borrow *borrow)
{
  const char *f, *ptr, * const *arr;
  unsigned char *p = buf;
  unsigned char n1;
  uint16_t n2;
  uint32_t n4;
  uint64_t n8;
  size_t size;

  for (f = format; *f; f++)
    switch (*f)
      {
      case '1':
        n1 = va_arg (*ap, unsigned);
        if (p9_dump_exchanges)
          fprintf (stderr, " %" PRIu8, n1);
        memcpy (p, &n1, 1);
        p += 1;
        break;

      case '2':
        n2 = va_arg (*ap, unsigned);
        if (p9_dump_exchanges)
          fprintf (stderr, " %" PRIu16, n2);
        n2 = htole16 (n2);
        memcpy (p, &n2, 2);
        p += 2;
        break;

      case '4':
        n4 = va_arg (*ap, uint32_t);
        if (p9_dump_exchanges)
          fprintf (stderr, " %" PRIu32, n4);
        n4 = htole32 (n4);
        memcpy (p, &n4, 4);
        p += 4;
        break;

      case '8':
        n8 = va_arg (*ap, uint64_t);
        if (p9_dump_exchanges)
          fprintf (stderr, " %" PRIu64, n8);
        n8 = htole64 (n8);
        memcpy (p, &n8, 8);
        p += 8;
        break;

      case 'd':
        size = va_arg (*ap, uint32_t);
        ptr = va_arg (*ap, const char *);
        if (p9_dump_exchanges)
          fprintf (stderr, " %" PRIu32 " <data>", (uint32_t) size);
        n4 = htole32 (size);
        memcpy (p, &n4, 4);
        p += 4;
        memcpy (p, ptr, size);
        p += size;
        break;

      case 'D':
        size = va_arg (*ap, uint32_t);
        ptr = va_arg (*ap, const char *);
        if (p9_dump_exchanges)
          fprintf (stderr, " %" PRIu32 " <data>", (uint32_t) size);
        n4 = htole32 (size);
        memcpy (p, &n4, 4);
        p += 4;
        /* The blob goes out with writev, not through the buffer, so
           no field may follow it in the message.  */
        assert_backtrace (f[1] == '\0');
        borrow->ptr = ptr;
        borrow->len = size;
        break;

      case 's':
        ptr = va_arg (*ap, const char *);
        size = strlen (ptr);
        assert_backtrace (size <= UINT16_MAX);
        if (p9_dump_exchanges)
          fprintf (stderr, " %" PRIu32 " \"%s\"", (uint32_t) size, ptr);
        n2 = htole16 (size);
        memcpy (p, &n2, 2);
        p += 2;
        memcpy (p, ptr, size);
        p += size;
        break;

      case 'S':
        arr = va_arg (*ap, const char * const *);
        while (*arr)
          {
            size = strchrnul (*arr, '/') - *arr;
            assert_backtrace (size <= UINT16_MAX);
            if (p9_dump_exchanges)
              fprintf (stderr, " %" PRIu32 " \"%.*s\"", (uint32_t) size,
                       (int) size, *arr);
            n2 = htole16 (size);
            memcpy (p, &n2, 2);
            p += 2;
            memcpy (p, *arr, size);
            p += size;
            arr++;
          }
        break;

      default:
        assert_backtrace (!"unimplemented format specifier");
      }

  return p;
}

static error_t
p9_vsend (unsigned char type, uint16_t tag,
          const char *format, va_list *ap)
{
  error_t err;
  uint32_t size;
  struct p9_header *hdr;
  unsigned char *end;
  va_list aq;
  struct p9_send_borrow borrow = { NULL, 0 };

  /* Count the number of bytes we will need.  */
  va_copy (aq, *ap);
  size = sizeof (struct p9_header) + p9_vserialized_size (format, aq);
  va_end (aq);

  if (p9_dump_exchanges)
    fprintf (stderr, "-> %" PRIu32 " %" PRIu8 " %" PRIu16,
             size, type, tag);

  pthread_mutex_lock (&write_mutex);

  err = p9_grow_buffer (&p9_send_buffer, size);
  if (err)
    goto out;

  /* Serialize the message, header first, into the send buffer.  A
     borrowed blob is left out of the buffer and written straight from
     the caller's memory, so the message goes out as one writev over
     the prefix and the blob, in one syscall with no payload copy.
     Either way the send buffer is kept at full message size, which
     keeps the sizing and the dump checks uniform.  */
  hdr = (struct p9_header *) p9_send_buffer.buffer;
  hdr->size = htole32 (size);
  hdr->type = type;
  hdr->tag = htole16 (tag);

  end = p9_do_vsend (format, ap, p9_send_buffer.buffer + sizeof *hdr,
                     &borrow);

  if (borrow.ptr != NULL)
    {
      assert_backtrace (end - p9_send_buffer.buffer + borrow.len == size);
      err = writev_all (p9_conn_out_fd, p9_send_buffer.buffer,
                        end - p9_send_buffer.buffer, borrow.ptr, borrow.len);
    }
  else
    {
      assert_backtrace (end - p9_send_buffer.buffer == size);
      err = writen (p9_conn_out_fd, p9_send_buffer.buffer, size);
    }

 out:
  pthread_mutex_unlock (&write_mutex);

  if (p9_dump_exchanges)
    fprintf (stderr, "\n");

  return err;
}

error_t
p9_send (enum p9_message_type type,
         uint16_t tag, const char *fmt, ...)
{
  error_t err;
  va_list ap;
  va_start (ap, fmt);

  err = p9_vsend (type, tag, fmt, &ap);

  va_end (ap);

  return err;
}

/* Remaining unparsed bytes of the message currently being parsed.
   Set by p9_do_vrecv from the header size; decremented as fields
   are consumed.  Global (not per-interest) state: safe only
   because the reading token (some_thread_is_reading) serializes
   all parsing — background collection and foreground receive both
   run under the token.  Never parse outside the token without
   making this per-message state first.  */
static uint32_t p9_parse_remaining;

/* Return a pointer to the next N bytes of the message body being
   parsed, ensuring they are buffered in the receive stream, and
   advance the stream position past them.  Return NULL if the
   message ends before that many bytes, or the connection fails
   (the caller cannot distinguish; both mean the reply is unusable
   and the stream take has already advanced, matching the old
   behaviour of failing the parse).  Small fields (ints, sizes,
   string payloads) go through here: they are small, and serving
   them from the stream buffer means one connection read typically
   covers the whole small reply.  Blob fields ('d') do NOT use
   this: they are read straight into their destination by readn.
   Only the thread holding the reading token may call this.  */
static unsigned char *
p9_take (size_t n, error_t *err_out)
{
  unsigned char *field;
  error_t err;

  *err_out = 0;
  if (n > p9_parse_remaining)
    return NULL;
  err = p9_stream_ensure (n);
  if (err)
    {
      *err_out = err;
      return NULL;
    }
  field = p9_recv_pos;
  p9_recv_pos += n;
  p9_parse_remaining -= (uint32_t) n;
  return field;
}

/* Discard the unparsed remainder of the current message so the
   stream stays framed on the next header.  The old scratch-buffer
   design got this for free by reading whole bodies up front; a
   stream parser must drain explicitly on every early-exit path
   (EOVERFLOW, allocation failure, unexpected reply type, short
   format), or leftover body bytes are mistaken for the next
   message header and every later RPC fails.  Only the
   reading-token holder may call this.  A drain read failure means
   the connection is dead; report it only when the parse itself
   succeeded, since the parse error is the more useful diagnosis.  */
static error_t
p9_drain_message_body (error_t parse_err)
{
  char scratch[256];
  error_t err = 0;

  while (p9_parse_remaining > 0)
    {
      size_t chunk = p9_parse_remaining < sizeof scratch
        ? p9_parse_remaining : sizeof scratch;

      err = readn (scratch, chunk);
      if (err)
        break;
      p9_parse_remaining -= (uint32_t) chunk;
    }
  if (err && !parse_err)
    return err;
  return parse_err;
}

/* Wrap up a message whose body has been fully read from the connection.
   Complain when BYTES_READ, which counts the seven header bytes, falls
   short of the message size, drain any unparsed remainder (see
   p9_drain_message_body), then hand the reading token back and wake
   up another waiter.  Pass the message size as BYTES_READ to skip the
   complaint.  */
static error_t
p9_finish_message (struct p9_response_interest *interest,
                   uint32_t bytes_read, error_t err)
{
  if (bytes_read < interest->size)
    {
      /* Hmm, we've read less than the whole message; weird.  */
      error (0, 0, "When reading message of type %" PRIu8 ", read only %"
             PRIu32 " of %" PRIu32 " bytes in the message",
             interest->type, bytes_read, interest->size);
    }

  err = p9_drain_message_body (err);

  if (p9_dump_exchanges)
    fprintf (stderr, "\n");

  pthread_mutex_lock (&mutex);
  some_thread_is_reading = 0;
  /* Let the background reader recheck whether it should be reading.
     Waking it with nothing outstanding is harmless, it goes back to
     sleep.  */
  if (bg.outstanding)
    pthread_cond_signal (&bg.work_cond);
  /* If there are threads waiting, wake somebody up.  */
  HURD_IHASH_ITERATE (&interest_table, value)
    {
      struct p9_response_interest *interest = value;
      pthread_cond_signal (&interest->cond);
      break;
    }
  pthread_mutex_unlock (&mutex);

  return err;
}

/* Parse the fields of the message currently being received from the
   stream, following FORMAT.  Only the thread holding the reading
   token may call this.  */
static error_t
p9_do_vparse (struct p9_response_interest *interest,
              enum p9_message_type request_type,
              const char *format, va_list ap)
{
  error_t err = 0;
  const char *f;
  char *ptr, **dptr;
  uint32_t bytes_read = sizeof (struct p9_header);
  uint32_t size;
  uint16_t string_size;
  unsigned char *field;

  unsigned char *n1p;
  uint16_t *n2p;
  uint32_t *n4p;
  uint64_t *n8p;
  int *intp;
  struct p9_qid *qptr, **qbuf;

  assert_backtrace (interest->type == request_type + 1);

  if (p9_dump_exchanges)
    fprintf (stderr, "<- %" PRIu32 " %" PRIu8 " %" PRIu16,
             interest->size, interest->type, interest->tag);

  for (f = format; *f; f++)
    {
      if (*f != '?' && bytes_read >= interest->size)
        {
          error (0, 0, "Already read %" PRIu32 " bytes of %" PRIu32
                 " bytes in a message of type %" PRIu8 ", and still"
                 " expecting more", bytes_read, interest->size,
                 interest->type);
          err = EIO;
          goto out;
        }
      switch (*f)
        {
        case '?':
          intp = va_arg (ap, int *);
          /* Do we have more data in the message?  */
          *intp = bytes_read < interest->size;
          if (!*intp)
            goto out;
          break;

        case '1':
          n1p = va_arg (ap, unsigned char *);
          field = p9_take (1, &err);
          if (!field)
            goto truncated_or_err;
          memcpy (n1p, field, 1);
          bytes_read++;
          if (p9_dump_exchanges)
            fprintf (stderr, " %" PRIu8, *n1p);
          break;

        case '2':
          n2p = va_arg (ap, uint16_t *);
          field = p9_take (2, &err);
          if (!field)
            goto truncated_or_err;
          memcpy (n2p, field, 2);
          bytes_read += 2;
          *n2p = le16toh (*n2p);
          if (p9_dump_exchanges)
            fprintf (stderr, " %" PRIu16, *n2p);
          break;

        case '4':
          n4p = va_arg (ap, uint32_t *);
          field = p9_take (4, &err);
          if (!field)
            goto truncated_or_err;
          memcpy (n4p, field, 4);
          bytes_read += 4;
          *n4p = le32toh (*n4p);
          if (p9_dump_exchanges)
            fprintf (stderr, " %" PRIu32, *n4p);
          break;

        case '8':
          n8p = va_arg (ap, uint64_t *);
          field = p9_take (8, &err);
          if (!field)
            goto truncated_or_err;
          memcpy (n8p, field, 8);
          bytes_read += 8;
          *n8p = le64toh (*n8p);
          if (p9_dump_exchanges)
            fprintf (stderr, " %" PRIu64, *n8p);
          break;

        case 'd':
          n4p = va_arg (ap, uint32_t *);
          size = *n4p;
          field = p9_take (4, &err);
          if (!field)
            goto truncated_or_err;
          memcpy (n4p, field, 4);
          bytes_read += 4;
          *n4p = le32toh (*n4p);
          if (p9_dump_exchanges)
            fprintf (stderr, " %" PRIu32 " <data>", *n4p);
          if (*n4p > size)
            {
              err = EOVERFLOW;
              goto out;
            }
          ptr = va_arg (ap, char *);
          /* Read the blob straight into its destination: buffered
             pushback first, then fd reads capped at the blob size
             so the next message is never consumed.  This removes
             the old scratch-buffer staging copy for Tread bodies. */
          if (*n4p > p9_parse_remaining)
            goto truncated_or_err;
          err = readn (ptr, *n4p);
          if (err)
            goto out;
          p9_parse_remaining -= *n4p;
          bytes_read += *n4p;
          break;

        case 's':
          dptr = va_arg (ap, char **);
          field = p9_take (2, &err);
          if (!field)
            goto truncated_or_err;
          memcpy (&string_size, field, 2);
          bytes_read += 2;
          string_size = le16toh (string_size);
          field = p9_take (string_size, &err);
          if (!field)
            goto truncated_or_err;
          *dptr = malloc (string_size + 1);
          if (!*dptr)
            {
              err = errno;
              goto out;
            }
          memcpy (*dptr, field, string_size);
          bytes_read += string_size;
          (*dptr)[string_size] = 0;
          if (p9_dump_exchanges)
            fprintf (stderr, " %" PRIu16 " \"%s\"",
                     string_size, *dptr);
          break;

        case 'Q':
          n2p = va_arg (ap, uint16_t *);
          qbuf = va_arg (ap, struct p9_qid **);
          field = p9_take (2, &err);
          if (!field)
            goto truncated_or_err;
          memcpy (n2p, field, 2);
          bytes_read += 2;
          *n2p = le16toh (*n2p);
          if (p9_dump_exchanges)
            fprintf (stderr, " %" PRIu16, *n2p);
          *qbuf = calloc (*n2p, sizeof (struct p9_qid));
          if (!*qbuf)
            {
              err = errno;
              goto out;
            }
          for (qptr = *qbuf; qptr < *qbuf + *n2p; qptr++)
            {
              field = p9_take (1, &err);
              if (!field)
                goto truncated_or_err;
              memcpy (&qptr->type, field, 1);
              bytes_read++;
              if (p9_dump_exchanges)
                fprintf (stderr, " %" PRIu8, qptr->type);

              field = p9_take (4, &err);
              if (!field)
                goto truncated_or_err;
              memcpy (&qptr->version, field, 4);
              bytes_read += 4;
              qptr->version = le32toh (qptr->version);
              if (p9_dump_exchanges)
                fprintf (stderr, " %" PRIu32, qptr->version);

              field = p9_take (8, &err);
              if (!field)
                goto truncated_or_err;
              memcpy (&qptr->path, field, 8);
              bytes_read += 8;
              qptr->path = le64toh (qptr->path);
              if (p9_dump_exchanges)
                fprintf (stderr, " %" PRIu64, qptr->path);
            }
          break;

        default:
          assert_backtrace (!"unimplemented format specifier");
        }
    }

 out:
  return p9_finish_message (interest, bytes_read, err);

 truncated_or_err:
  /* The message ended in the middle of a field, or the stream
     read failed (ENOMEM/EIO from p9_take).  Preserve the real
     error when p9_take reported one; truncation alone is EIO.  */
  if (!err)
    err = EIO;
  goto out;
}

/* Parse the fields of the message currently being received.
   Used for recursively decoding error replies.  */
static error_t
p9_do_recv (struct p9_response_interest *interest,
            enum p9_message_type request_type,
            const char *fmt, ...)
{
  error_t err;
  va_list ap;

  va_start (ap, fmt);
  err = p9_do_vparse (interest, request_type, fmt, ap);
  va_end (ap);

  return err;
}

/* Receive the body of the message this interest has been woken up for
   and dispatch on its type.  The body is parsed directly from the
   receive stream (p9_take / readn), so small replies cost a single
   buffered connection read and blob payloads land in their final
   destination.  We hold the reading token on entry.  */
static error_t
p9_do_vrecv (struct p9_response_interest *interest,
             enum p9_message_type request_type,
             const char *format, va_list ap)
{
  error_t err;

  if (interest->size < sizeof (struct p9_header)
      || interest->size > p9_max_message_size)
    {
      error (0, 0, "Server sent a bogus message size of %" PRIu32
             ", the limit is %" PRIu32,
             interest->size, p9_max_message_size);
      return p9_finish_message (interest, interest->size, EIO);
    }

  p9_parse_remaining = interest->size - sizeof (struct p9_header);

  if (interest->type == request_type + 1)
    /* All good: go parse the fields.  */
    return p9_do_vparse (interest, request_type, format, ap);

  if (interest->type == P9_LERROR_RESPONSE)
    {
      uint32_t p9_2000l_error;
      err = p9_do_recv (interest, P9_LERROR_REQUEST,
                        "4", &p9_2000l_error);
      if (err)
        return err;
      return p9_lerror_to_err (p9_2000l_error);
    }

  if (interest->type == P9_ERROR_RESPONSE)
    {
      char *error_string = NULL;
      uint32_t unix_errno;

      if (p9_version >= P9_VERSION_2000_U)
        err = p9_do_recv (interest, P9_ERROR_REQUEST,
                          "s4", &error_string, &unix_errno);
      else
        err = p9_do_recv (interest, P9_ERROR_REQUEST,
                          "s", &error_string);
      if (err)
        return err;
      err = p9_error_to_err (error_string);
      free (error_string);
      return err;
    }

  /* Other than in error replies,
     we only expect matching types.  Route through
     p9_finish_message so the unread body is drained and the
     stream stays framed for the next reply.  */
  return p9_finish_message (interest, interest->size, EIEIO);
}

static error_t
p9_vrecv (struct p9_response_interest *interest,
          enum p9_message_type request_type,
          const char *fmt, va_list ap)
{
  error_t err;

  err = wait_for_header (interest);
  if (err)
    return err;

  /* We own the some_thread_is_reading token now.  */

  return p9_do_vrecv (interest, request_type, fmt, ap);
}

error_t
p9_recv (struct p9_response_interest *interest,
          enum p9_message_type request_type,
          const char *fmt, ...)
{
  error_t err;
  va_list ap;

  va_start (ap, fmt);
  err = p9_vrecv (interest, request_type, fmt, ap);
  va_end (ap);

  return err;
}

error_t
p9_rpc (enum p9_message_type request_type,
        const char *request_format, ...)
{
  error_t err;
  va_list ap;
  const char *response_format;
  struct p9_response_interest interest = { 0 };

  pthread_cond_init (&interest.cond, NULL);

  err = p9_register_interest (&interest);
  if (err)
    return err;

  va_start (ap, request_format);

  err = p9_vsend (request_type, interest.tag,
                  request_format, &ap);
  if (err)
    {
      /* Nothing was sent, so no reply will arrive.  Unregister
         before the stack interest dies: leaving the entry behind
         dangles a pointer that a wrapped tag would later
         dispatch a reply to.  Same discipline as the noreply
         send-failure path. */
      pthread_mutex_lock (&mutex);
      hurd_ihash_locp_remove (&interest_table, interest.locp);
      pthread_mutex_unlock (&mutex);
      pthread_cond_destroy (&interest.cond);
      goto out;
    }

  response_format = va_arg (ap, const char *);

  err = p9_vrecv (&interest, request_type,
                  response_format, ap);
  pthread_cond_destroy (&interest.cond);
 out:
  va_end (ap);
  return err;
}

/* Like p9_recv, but for a message whose header has already been
   read.  Used to consume collected background replies.  */
static error_t
p9_recv_collected (struct p9_response_interest *interest,
                   enum p9_message_type request_type,
                   const char *fmt, ...)
{
  error_t err;
  va_list ap;

  va_start (ap, fmt);
  err = p9_do_vrecv (interest, request_type, fmt, ap);
  va_end (ap);

  return err;
}

/* Collect the reply to a fire-and-forget request.  The interest is
   already unregistered and its header fields are filled in.  The
   caller holds the reading token.  Reading the body releases the
   token again.  Errors are logged, never reported to the client,
   since the caller was already told the request succeeded.  */
static void
p9_collect_bg_reply (struct p9_response_interest *interest)
{
  error_t err;

  switch (interest->bg_request_type)
    {
    case P9_WRITE_REQUEST:
      {
        uint32_t count = 0;
        err = p9_recv_collected (interest, P9_WRITE_REQUEST, "4", &count);
        break;
      }
    case P9_CLUNK_REQUEST:
      /* Rclunk carries no body; consume the header-only message. */
      err = p9_recv_collected (interest, P9_CLUNK_REQUEST, "");
      break;
    default:
      /* Fire-and-forget is only ever used for writes and clunks.
         Anything else is a programming error; still consume the
         reply through the generic path so the token is released
         and the body drained by p9_finish_message, instead of
         aborting the translator on assert_backtrace.  The reply
         type check inside will fail (unexpected type), which is
         the graceful EIO outcome.  */
      error (0, 0, "unexpected background request type %d",
             interest->bg_request_type);
      err = p9_recv_collected (interest, interest->bg_request_type, "");
      break;
    }
  if (err)
    error (0, err, "background reply failed");

  pthread_cond_destroy (&interest->cond);
  free (interest);

  pthread_mutex_lock (&mutex);
  assert_backtrace (bg.outstanding > 0);
  bg.outstanding--;
  pthread_cond_broadcast (&bg.drain_cond);
  pthread_mutex_unlock (&mutex);
}

/* The background reader thread.  It exists so that replies to
   fire-and-forget requests are collected even when no foreground
   request is in flight.  It runs the same receive discipline as the
   foreground path: take the reading token, read a header, then either
   consume a background reply itself, or hand a foreground reply to
   its waiter and pass the token along.  */
static void *
p9_bg_reader (void *unused)
{
  error_t err = 0;
  struct p9_header header;
  uint32_t size;
  unsigned char type;
  uint16_t tag;
  struct p9_response_interest *interest;

  (void) unused;

  pthread_mutex_lock (&mutex);

  while (1)
    {
      if (some_thread_is_reading || bg.outstanding == 0)
        {
          err = pthread_hurd_cond_wait_np (&bg.work_cond, &mutex);
          if (err)
            {
              pthread_mutex_unlock (&mutex);
              goto dead_notoken;
            }
          continue;
        }

      /* Nobody else is reading, so we will.  */
      some_thread_is_reading = 1;
      pthread_mutex_unlock (&mutex);

      err = p9_read_header (&header);
      if (err)
        goto dead;

      p9_decode_header (&header, &size, &type, &tag);

      pthread_mutex_lock (&mutex);
      interest = hurd_ihash_find (&interest_table, tag);
      if (!interest)
        {
          /* Same reaction as the foreground path.  */
          assert_backtrace (0);
        }
      assert_backtrace (interest->tag == tag);
      if (interest->background)
        {
          /* This reply belongs to us.  Consume it, then keep the
             token and read on.  */
          interest->size = size;
          interest->type = type;
          hurd_ihash_locp_remove (&interest_table, interest->locp);
          pthread_mutex_unlock (&mutex);
          p9_collect_bg_reply (interest);
          pthread_mutex_lock (&mutex);
          continue;
        }
      /* A foreground reply.  Fill in the header, wake its waiter,
         and pass the token to it, like wait_for_header does.  */
      interest->size = size;
      interest->type = type;
      pthread_cond_signal (&interest->cond);
      /* The token stays taken, so the loop goes back to sleep.  */
    }

 dead:
  /* We held the reading token when the connection failed, so give it
     back first.  */
  pthread_mutex_lock (&mutex);
  some_thread_is_reading = 0;
  pthread_mutex_unlock (&mutex);
 dead_notoken:
  /* Outstanding background requests will never be answered, so stop
     counting them and let sync callers through.  Foreground requests
     fail on their own from here on.  Their interests stay registered
     in the table.  The connection is dead either way.  */
  pthread_mutex_lock (&mutex);
  atomic_store_explicit (&bg.dead, 1, memory_order_release);
  bg.outstanding = 0;
  pthread_cond_broadcast (&bg.drain_cond);
  pthread_cond_broadcast (&bg.work_cond);
  pthread_mutex_unlock (&mutex);

  error (0, err, "9P background reader");

  return NULL;
}

void
p9_start_bg_reader (void)
{
  error_t err;
  pthread_t thread;
  int expected = 0;

  /* The first caller wins the start.  The flag is only given back
     when thread creation fails, see below.  */
  if (!atomic_compare_exchange_strong_explicit (&bg.reader_started, &expected, 1,
                                                memory_order_acq_rel,
                                                memory_order_acquire))
    return;

  err = pthread_create (&thread, NULL, p9_bg_reader, NULL);
  if (err)
    {
      error (0, err, "pthread_create of the background reader failed,"
             " fire-and-forget stays synchronous");
      /* Mark the machinery dead so writes take the synchronous path,
         then give the flag back so a later call can retry.  The
         order matters: the retry acquires the flag, so it has to
         find the mark already in place.  */
      atomic_store_explicit (&bg.dead, 1, memory_order_release);
      atomic_store_explicit (&bg.reader_started, 0, memory_order_release);
      return;
    }
  pthread_detach (thread);

  /* A retry gets here with the machinery still marked dead by the
     failed attempt.  The mark kept p9_rpc_noreply out, so nothing is
     outstanding and the new reader is asleep.  Now that the reader
     exists, writes can use it.  */
  atomic_store_explicit (&bg.dead, 0, memory_order_release);
}

int
p9_bg_writes_usable (void)
{
  /* Lock free: this is called on every write, the release store from
   * the dying reader pairs with the acquire load here.  */
  return !atomic_load_explicit (&bg.dead, memory_order_acquire);
}

/* Wait until fewer than MAX fire-and-forget requests are outstanding,
   or until the connection is known to be dead.  */
void
p9_wait_bg_requests_outstanding (uint32_t max)
{
  pthread_mutex_lock (&mutex);
  /* bg.outstanding belongs to the mutex, bg.dead is atomic on its
     own, also inside the lock.  */
  while (bg.outstanding >= max
         && !atomic_load_explicit (&bg.dead, memory_order_acquire))
    pthread_hurd_cond_wait_np (&bg.drain_cond, &mutex);
  pthread_mutex_unlock (&mutex);
}

void
p9_wait_bg_writes (void)
{
  p9_wait_bg_requests_outstanding (1);
}

/* Send a request and return without waiting for its reply.  The
   reply is collected and freed by the background machinery whenever
   it arrives.  Used for writes whose errors the caller has chosen
   not to report (see S_io_write) and for clunks, whose errors are
   likewise unreportable at release time.  */
static error_t
p9_vrpc_noreply (enum p9_message_type request_type,
                 const char *request_format, va_list *ap,
                 int try_only)
{
  error_t err;
  struct p9_response_interest *interest;

  interest = calloc (1, sizeof (*interest));
  if (!interest)
    return errno;

  pthread_cond_init (&interest->cond, NULL);
  interest->background = 1;
  interest->bg_request_type = request_type;

  if (atomic_load_explicit (&bg.dead, memory_order_acquire))
    {
      err = EIO;
      goto out_free;
    }
  if (!try_only)
    p9_wait_bg_requests_outstanding (P9_BG_MAX_OUTSTANDING);
  if (atomic_load_explicit (&bg.dead, memory_order_acquire))
    {
      err = EIO;
      goto out_free;
    }

  err = p9_register_interest (interest);
  if (err)
    goto out_free;

  /* Count the request before sending it.  This way the reader can
     never collect a reply while the count is still zero.  The
     try-only cap check lives here, under the same lock as the
     increment: checking earlier and incrementing later would let
     concurrent submitters all pass the check and overshoot the
     cap, after which the blocking submit path waits forever for
     drain slots that try-only callers keep ... they do not wait,
     but the interest table the cap exists to bound would grow
     without limit under burst load.  */
  pthread_mutex_lock (&mutex);
  if (atomic_load_explicit (&bg.dead, memory_order_acquire))
    {
      /* The connection died while we registered the interest, so
         take it back out under the same lock before freeing it.  */
      hurd_ihash_locp_remove (&interest_table, interest->locp);
      pthread_mutex_unlock (&mutex);
      err = EIO;
      goto out_free;
    }
  if (try_only && bg.outstanding >= P9_BG_MAX_OUTSTANDING)
    {
      hurd_ihash_locp_remove (&interest_table, interest->locp);
      pthread_mutex_unlock (&mutex);
      err = EAGAIN;
      goto out_free;
    }
  bg.outstanding++;
  pthread_cond_signal (&bg.work_cond);
  pthread_mutex_unlock (&mutex);

  err = p9_vsend (request_type, interest->tag,
                  request_format, ap);

  if (err)
    {
      /* Nothing was sent, so no reply will ever arrive.  */
      pthread_mutex_lock (&mutex);
      assert_backtrace (bg.outstanding > 0);
      bg.outstanding--;
      pthread_cond_broadcast (&bg.drain_cond);
      hurd_ihash_locp_remove (&interest_table, interest->locp);
      pthread_mutex_unlock (&mutex);
      goto out_free;
    }

  /* The reply is now the background machinery's problem.  */
  return 0;

 out_free:
  pthread_cond_destroy (&interest->cond);
  free (interest);
  return err;
}

error_t
p9_rpc_noreply (enum p9_message_type request_type,
                const char *request_format, ...)
{
  error_t err;
  va_list ap;

  va_start (ap, request_format);
  err = p9_vrpc_noreply (request_type, request_format, &ap, 0);
  va_end (ap);
  return err;
}

error_t
p9_rpc_noreply_try (enum p9_message_type request_type,
                    const char *request_format, ...)
{
  error_t err;
  va_list ap;

  va_start (ap, request_format);
  err = p9_vrpc_noreply (request_type, request_format, &ap, 1);
  va_end (ap);
  return err;
}
