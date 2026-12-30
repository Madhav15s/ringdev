// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * test_ring.c - user-space tests for driver/ring.h.
 *
 * Build with sanitizers (see Makefile): any out-of-bounds access in the
 * segment arithmetic fails the run even if the data happens to match.
 *
 * 1. Directed cases: empty/full, wrap-around, n larger than space.
 * 2. Counter overflow: head/tail start near UINT_MAX and wrap past 0.
 * 3. Randomised model check: a million random writes, reads, discards
 *    and migrations, compared byte by byte with a simple reference queue.
 */
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../driver/ring.h"

static int failures;

#define CHECK(cond) do {						\
	if (!(cond)) {							\
		fprintf(stderr, "%s:%d: CHECK failed: %s\n",		\
			__FILE__, __LINE__, #cond);			\
		failures++;						\
	}								\
} while (0)

/* Copy src into the ring the way the driver does: segment by segment. */
static size_t put(struct ring *r, const unsigned char *src, size_t n)
{
	struct ring_seg seg[2];
	size_t got = ring_write_segs(r, n, seg), done = 0;

	for (int i = 0; i < 2; i++) {
		memcpy(seg[i].ptr, src + done, seg[i].len);
		done += seg[i].len;
	}
	CHECK(done == got);
	ring_commit_write(r, done);
	return done;
}

static size_t get(struct ring *r, unsigned char *dst, size_t n)
{
	struct ring_seg seg[2];
	size_t got = ring_read_segs(r, n, seg), done = 0;

	for (int i = 0; i < 2; i++) {
		memcpy(dst + done, seg[i].ptr, seg[i].len);
		done += seg[i].len;
	}
	CHECK(done == got);
	ring_commit_read(r, done);
	return done;
}

/* Exact-size heap buffer, so ASan catches a one-byte overrun. */
static unsigned char *xmalloc(size_t n)
{
	unsigned char *p = malloc(n);

	if (!p) {
		perror("malloc");
		exit(2);
	}
	return p;
}

static void test_init_rejects_bad_sizes(void)
{
	struct ring r;
	unsigned char b[8];

	CHECK(ring_init(&r, b, 0) == -1);
	CHECK(ring_init(&r, b, 3) == -1);
	CHECK(ring_init(&r, b, 6) == -1);
	CHECK(ring_init(&r, NULL, 1u << 31) == -1);	/* above the 2^30 cap */
	CHECK(ring_init(&r, b, 8) == 0);
	CHECK(ring_capacity(&r) == 8 && ring_used(&r) == 0 && ring_free(&r) == 8);
}

static void test_fill_drain_and_wrap(void)
{
	unsigned char *buf = xmalloc(8), out[16];
	struct ring r;

	ring_init(&r, buf, 8);
	CHECK(put(&r, (const unsigned char *)"abcdefghij", 10) == 8);	/* truncated */
	CHECK(ring_free(&r) == 0);
	CHECK(put(&r, (const unsigned char *)"x", 1) == 0);
	CHECK(get(&r, out, 5) == 5 && memcmp(out, "abcde", 5) == 0);

	/* Next write must wrap: 3 bytes at the end are used, 5 free at the start. */
	CHECK(put(&r, (const unsigned char *)"12345", 5) == 5);
	CHECK(ring_used(&r) == 8);
	CHECK(get(&r, out, 16) == 8 && memcmp(out, "fgh12345", 8) == 0);
	CHECK(get(&r, out, 1) == 0);
	free(buf);
}

static void test_counter_overflow(void)
{
	unsigned char *buf = xmalloc(16), out[16];
	struct ring r;

	ring_init(&r, buf, 16);
	/* Pretend 2^32 - 5 bytes already went through. */
	r.head = r.tail = UINT_MAX - 4;
	CHECK(put(&r, (const unsigned char *)"0123456789", 10) == 10);
	CHECK(r.head < r.tail);			/* head wrapped past zero */
	CHECK(ring_used(&r) == 10 && ring_free(&r) == 6);
	CHECK(get(&r, out, 10) == 10 && memcmp(out, "0123456789", 10) == 0);
	CHECK(ring_used(&r) == 0);
	free(buf);
}

static void test_discard_keeps_head(void)
{
	unsigned char *buf = xmalloc(8);
	struct ring r;

	ring_init(&r, buf, 8);
	put(&r, (const unsigned char *)"abc", 3);
	unsigned int head = r.head;

	ring_discard(&r);
	CHECK(r.head == head && ring_used(&r) == 0 && ring_free(&r) == 8);
	free(buf);
}

static void test_migrate_preserves_data(void)
{
	unsigned char *a = xmalloc(8), *b = xmalloc(32), *c = xmalloc(4), out[32];
	struct ring r;

	ring_init(&r, a, 8);
	put(&r, (const unsigned char *)"abcdef", 6);
	get(&r, out, 4);			/* tail = 4 */
	put(&r, (const unsigned char *)"ghijk", 5);	/* wraps; data "efghijk" */
	unsigned int head = r.head, tail = r.tail;

	CHECK(ring_migrate(&r, b, 32) == a);	/* grow */
	CHECK(r.head == head && r.tail == tail && ring_capacity(&r) == 32);
	CHECK(get(&r, out, 3) == 3 && memcmp(out, "efg", 3) == 0);

	CHECK(ring_migrate(&r, c, 4) == b);	/* shrink: 4 bytes left, fits */
	CHECK(get(&r, out, 32) == 4 && memcmp(out, "hijk", 4) == 0);
	free(a);
	free(b);
	free(c);
}

/* xorshift32: deterministic, so a failure can be replayed with the seed. */
static uint32_t rng_state;
static uint32_t rnd(void)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 17;
	rng_state ^= rng_state << 5;
	return rng_state;
}

static void test_random_against_model(uint32_t seed, int steps)
{
	enum { MAXCAP = 256 };
	unsigned char model[MAXCAP], tmp[3 * MAXCAP], out[3 * MAXCAP];
	size_t mlen = 0;		/* model: bytes model[0..mlen) in order */
	unsigned int cap = 64;
	unsigned char *buf = xmalloc(cap);
	unsigned char next = 0;
	struct ring r;

	rng_state = seed;
	ring_init(&r, buf, cap);
	r.head = r.tail = rnd();	/* arbitrary start, exercises overflow */

	for (int step = 0; step < steps && !failures; step++) {
		uint32_t op = rnd() % 100;

		if (op < 45) {				/* write */
			size_t n = rnd() % (2 * cap + 1);

			for (size_t i = 0; i < n; i++)
				tmp[i] = next++;
			size_t w = put(&r, tmp, n);
			size_t expect = n < cap - mlen ? n : cap - mlen;

			CHECK(w == expect);
			memcpy(model + mlen, tmp, w);
			mlen += w;
			next = (unsigned char)(next - (n - w));	/* unused bytes */
		} else if (op < 90) {			/* read */
			size_t n = rnd() % (2 * cap + 1);
			size_t g = get(&r, out, n);
			size_t expect = n < mlen ? n : mlen;

			CHECK(g == expect);
			CHECK(memcmp(out, model, g) == 0);
			memmove(model, model + g, mlen - g);
			mlen -= g;
		} else if (op < 93) {			/* discard */
			ring_discard(&r);
			mlen = 0;
		} else {				/* migrate to a new size */
			unsigned int newcap = 1u << (rnd() % 9);	/* 1..256 */

			if (newcap < mlen)
				continue;		/* driver returns EBUSY */
			unsigned char *nb = xmalloc(newcap);

			free(ring_migrate(&r, nb, newcap));
			cap = newcap;
		}
		CHECK(ring_used(&r) == mlen);
		CHECK(ring_free(&r) == cap - mlen);
	}
	if (failures)
		fprintf(stderr, "random test failed with seed %u\n", seed);
	free(r.buf);
}

int main(int argc, char **argv)
{
	int steps = argc > 1 ? atoi(argv[1]) : 1000000;

	test_init_rejects_bad_sizes();
	test_fill_drain_and_wrap();
	test_counter_overflow();
	test_discard_keeps_head();
	test_migrate_preserves_data();
	for (uint32_t seed = 1; seed <= 4 && !failures; seed++)
		test_random_against_model(seed * 2654435761u, steps / 4);

	if (failures) {
		printf("test_ring: FAIL (%d checks)\n", failures);
		return 1;
	}
	printf("test_ring: PASS (directed cases + %d random operations)\n", steps);
	return 0;
}
