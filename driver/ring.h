/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/*
 * ring.h - byte ring buffer used by the ringdev driver.
 *
 * The same header compiles in the kernel and in user space, so the index
 * arithmetic is unit-tested (with ASan/UBSan) before it ever runs in ring 0.
 *
 * Design:
 *   - capacity is a power of two, so "index & mask" replaces "index % size";
 *   - head and tail are free-running unsigned counters: they are never
 *     reset to 0 on wrap, they simply overflow.  used = head - tail is
 *     still correct after overflow because unsigned arithmetic is modulo
 *     2^32, and capacity <= 2^30 keeps used unambiguous;
 *   - the ring never copies data itself.  It hands out at most two
 *     contiguous segments (before and after the wrap point); the caller
 *     copies into/out of them (copy_from_user / copy_to_user in the
 *     kernel, memcpy in tests) and then commits only the bytes that were
 *     actually copied.  That is what lets the driver return a short count
 *     instead of losing data when a user pointer faults halfway.
 *
 * Locking: none here.  The driver serialises all mutations with a mutex.
 * Lockless readers (poll, wait_event conditions) may call ring_used() and
 * ring_free(); the counters are read and written with RING_READ_ONCE /
 * RING_WRITE_ONCE so each load sees a whole value.  head and tail are two
 * separate loads, so with several readers and writers the pair can be
 * inconsistent (e.g. tail read after it passed the head that was read).
 * That only yields a spurious "ready" hint: every decision that matters is
 * re-checked under the mutex.
 */
#ifndef RINGDEV_RING_H
#define RINGDEV_RING_H

#ifdef __KERNEL__
#include <linux/compiler.h>
#include <linux/string.h>
#include <linux/types.h>
#define RING_READ_ONCE(x)	READ_ONCE(x)
#define RING_WRITE_ONCE(x, v)	WRITE_ONCE(x, v)
#else
#include <stddef.h>
#include <string.h>
#define RING_READ_ONCE(x)	(*(const volatile __typeof__(x) *)&(x))
#define RING_WRITE_ONCE(x, v)	(*(volatile __typeof__(x) *)&(x) = (v))
#endif
#define RING_MEMCPY(d, s, n)	memcpy(d, s, n)

#define RING_MAX_CAPACITY	(1u << 30)

struct ring {
	unsigned char *buf;
	unsigned int mask;	/* capacity - 1 */
	unsigned int head;	/* total bytes ever written (free-running) */
	unsigned int tail;	/* total bytes ever read (free-running) */
};

/* A contiguous piece of the buffer: at most two per operation. */
struct ring_seg {
	unsigned char *ptr;
	size_t len;
};

static inline int ring_is_pow2(unsigned int n)
{
	return n != 0 && (n & (n - 1)) == 0;
}

/* Returns 0, or -1 if capacity is not a power of two in [1, 2^30]. */
static inline int ring_init(struct ring *r, unsigned char *buf,
			    unsigned int capacity)
{
	if (!ring_is_pow2(capacity) || capacity > RING_MAX_CAPACITY)
		return -1;
	r->buf = buf;
	r->mask = capacity - 1;
	r->head = 0;
	r->tail = 0;
	return 0;
}

static inline unsigned int ring_capacity(const struct ring *r)
{
	return RING_READ_ONCE(r->mask) + 1;
}

static inline unsigned int ring_used(const struct ring *r)
{
	return RING_READ_ONCE(r->head) - RING_READ_ONCE(r->tail);
}

static inline unsigned int ring_free(const struct ring *r)
{
	return ring_capacity(r) - ring_used(r);
}

/*
 * Fill seg[0..1] with up to n bytes of data starting at index @start.
 * Returns how many bytes the two segments cover (<= n).
 */
static inline size_t ring__segs(const struct ring *r, unsigned int start,
				size_t n, struct ring_seg seg[2])
{
	unsigned int off = start & r->mask;
	size_t first = ring_capacity(r) - off;

	if (first > n)
		first = n;
	seg[0].ptr = r->buf + off;
	seg[0].len = first;
	seg[1].ptr = r->buf;
	seg[1].len = n - first;
	return n;
}

/* Segments where up to n new bytes may be written. Caller must hold the lock. */
static inline size_t ring_write_segs(const struct ring *r, size_t n,
				     struct ring_seg seg[2])
{
	unsigned int space = ring_free(r);

	if (n > space)
		n = space;
	return ring__segs(r, r->head, n, seg);
}

/* Segments holding up to n of the oldest bytes. Caller must hold the lock. */
static inline size_t ring_read_segs(const struct ring *r, size_t n,
				    struct ring_seg seg[2])
{
	unsigned int avail = ring_used(r);

	if (n > avail)
		n = avail;
	return ring__segs(r, r->tail, n, seg);
}

/* Publish n bytes that were copied into the write segments. */
static inline void ring_commit_write(struct ring *r, size_t n)
{
	RING_WRITE_ONCE(r->head, r->head + (unsigned int)n);
}

/* Release n bytes that were copied out of the read segments. */
static inline void ring_commit_read(struct ring *r, size_t n)
{
	RING_WRITE_ONCE(r->tail, r->tail + (unsigned int)n);
}

/*
 * Drop all buffered data.  Only tail moves (to head), so a lockless
 * reader of head/tail sees either the old or the new used count, never
 * a nonsense value from a half-done reset of both counters.
 */
static inline void ring_discard(struct ring *r)
{
	RING_WRITE_ONCE(r->tail, r->head);
}

/*
 * Move the buffered bytes into @newbuf of @newcap bytes and switch to it.
 * Requires ring_is_pow2(newcap) and ring_used(r) <= newcap (the caller
 * checks both and holds the lock).  head and tail keep their values: each
 * byte is placed at (its counter & new mask), so used/free stay valid for
 * lockless readers throughout.  Returns the old buffer for the caller to free.
 */
static inline unsigned char *ring_migrate(struct ring *r,
					  unsigned char *newbuf,
					  unsigned int newcap)
{
	unsigned char *old = r->buf;
	unsigned int newmask = newcap - 1;
	unsigned int pos = r->tail;
	struct ring_seg src[2];
	int i;

	ring__segs(r, r->tail, ring_used(r), src);
	for (i = 0; i < 2; i++) {
		size_t done = 0;

		while (done < src[i].len) {
			unsigned int off = pos & newmask;
			size_t chunk = newcap - off;

			if (chunk > src[i].len - done)
				chunk = src[i].len - done;
			RING_MEMCPY(newbuf + off, src[i].ptr + done, chunk);
			done += chunk;
			pos += (unsigned int)chunk;
		}
	}
	r->buf = newbuf;
	RING_WRITE_ONCE(r->mask, newmask);
	return old;
}

#endif /* RINGDEV_RING_H */
