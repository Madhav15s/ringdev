// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * test_ringdev.c - integration tests for the ringdev module.
 *
 * Runs against the real driver (inside the QEMU VM started by
 * scripts/vmtest.sh, or on any machine with the module loaded).
 *
 *   usage: test_ringdev [/dev/ringdev0 [/dev/ringdev1]]
 *
 * Output is TAP-like ("ok 3 - name"); the exit status is the number of
 * failed tests.  A watchdog alarm kills the run if a test hangs.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "../include/ringdev_ioctl.h"

static const char *dev0 = "/dev/ringdev0";
static const char *dev1 = "/dev/ringdev1";
static int test_failed;

#define CHECK(cond) do {						\
	if (!(cond)) {							\
		printf("#   %s:%d: CHECK failed: %s (errno %d: %s)\n",	\
		       __FILE__, __LINE__, #cond, errno, strerror(errno));\
		test_failed = 1;					\
	}								\
} while (0)

/* ---------- helpers ---------- */

static int open_dev(const char *path, int flags)
{
	int fd = open(path, flags);

	if (fd < 0) {
		printf("#   open %s: %s\n", path, strerror(errno));
		exit(100);
	}
	return fd;
}

static struct ringdev_info info_of(int fd)
{
	struct ringdev_info in;

	memset(&in, 0xAA, sizeof(in));
	if (ioctl(fd, RINGDEV_IOC_GET_INFO, &in) != 0) {
		printf("#   GET_INFO: %s\n", strerror(errno));
		test_failed = 1;
	}
	return in;
}

static void clear(int fd)
{
	CHECK(ioctl(fd, RINGDEV_IOC_CLEAR) == 0);
}

static unsigned int capacity_of(int fd)
{
	return info_of(fd).capacity;
}

/* Loop over short writes, as callers of this device must. */
static void write_all(int fd, const void *buf, size_t n)
{
	const char *p = buf;

	while (n) {
		ssize_t w = write(fd, p, n);

		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0) {
			printf("#   write_all: %s\n", strerror(errno));
			test_failed = 1;
			return;
		}
		p += w;
		n -= (size_t)w;
	}
}

static void read_exact(int fd, void *buf, size_t n)
{
	char *p = buf;

	while (n) {
		ssize_t r = read(fd, p, n);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			printf("#   read_exact: %s\n", strerror(errno));
			test_failed = 1;
			return;
		}
		p += r;
		n -= (size_t)r;
	}
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void sleep_ms(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

/*
 * An address that is never mapped (the first page).  Built through a
 * volatile so the compiler cannot see the value and warn about it.
 */
static void *bad_ptr(void)
{
	static volatile uintptr_t addr = 8;

	return (void *)addr;
}

static void fill(unsigned char *p, size_t n, unsigned int seed)
{
	for (size_t i = 0; i < n; i++)
		p[i] = (unsigned char)((i + seed) * 131u + (i >> 8));
}

static pid_t my_tid(void)
{
	return (pid_t)syscall(SYS_gettid);
}

/*
 * Wait until thread @tid of this process is asleep (state S in
 * /proc/self/task/<tid>/stat), i.e. really blocked inside the call under
 * test.  Without this, a helper that acts "after 100 ms" can act before
 * the main thread has even entered read()/poll() on a slow machine, and a
 * wake-up test would pass without testing any wake-up.
 */
static int wait_until_sleeping(pid_t tid)
{
	char path[64], buf[512];

	snprintf(path, sizeof(path), "/proc/self/task/%d/stat", (int)tid);
	for (int i = 0; i < 10000; i++) {	/* up to ~10 s */
		FILE *f = fopen(path, "r");
		size_t n = f ? fread(buf, 1, sizeof(buf) - 1, f) : 0;

		if (f)
			fclose(f);
		buf[n] = 0;
		char *rp = strrchr(buf, ')');	/* comm may contain spaces */

		if (rp && rp[1] == ' ' && rp[2] == 'S')
			return 1;
		sleep_ms(1);
	}
	printf("#   thread %d never went to sleep\n", (int)tid);
	test_failed = 1;
	return 0;
}

/* A helper thread: once @target sleeps, wait a bit more, then act on fd. */
struct delayed {
	int fd;
	pid_t target;
	int delay_ms;
	int action;		/* 0 write 1 byte, 1 read 1 byte, 2 CLEAR, 3 RESIZE */
	__u32 arg;
	ssize_t result;
};

static void *delayed_fn(void *arg)
{
	struct delayed *d = arg;
	char c = 'x';

	wait_until_sleeping(d->target);
	sleep_ms(d->delay_ms);
	if (d->action == 0)
		d->result = write(d->fd, &c, 1);
	else if (d->action == 1)
		d->result = read(d->fd, &c, 1);
	else if (d->action == 2)
		d->result = ioctl(d->fd, RINGDEV_IOC_CLEAR);
	else
		d->result = ioctl(d->fd, RINGDEV_IOC_RESIZE, &d->arg);
	return NULL;
}

/* ---------- tests ---------- */

static void t_info_initial(void)
{
	int fd = open_dev(dev0, O_RDWR);

	clear(fd);
	struct ringdev_info in = info_of(fd);

	CHECK(in.capacity >= 16 && (in.capacity & (in.capacity - 1)) == 0);
	CHECK(in.used == 0 && in.bytes_written == 0 && in.bytes_read == 0);
	CHECK(in.open_count >= 1);
	CHECK(in.__pad == 0);		/* kernel zeroed the padding */
	close(fd);
}

static void t_roundtrip_and_stats(void)
{
	int fd = open_dev(dev0, O_RDWR);
	char out[16] = { 0 };

	clear(fd);
	CHECK(write(fd, "hello", 5) == 5);
	CHECK(info_of(fd).used == 5);
	CHECK(read(fd, out, sizeof(out)) == 5);	/* short read: only 5 there */
	CHECK(memcmp(out, "hello", 5) == 0);
	struct ringdev_info in = info_of(fd);

	CHECK(in.used == 0 && in.bytes_written == 5 && in.bytes_read == 5);
	close(fd);
}

static void t_zero_length(void)
{
	int fd = open_dev(dev0, O_RDWR | O_NONBLOCK);
	char c;

	clear(fd);
	CHECK(read(fd, &c, 0) == 0);	/* not EAGAIN: nothing was asked for */
	CHECK(write(fd, &c, 0) == 0);
	CHECK(info_of(fd).used == 0);
	close(fd);
}

static void t_wraparound_every_offset(void)
{
	int fd = open_dev(dev0, O_RDWR);
	unsigned int orig = capacity_of(fd);
	unsigned char a[32], b[32];
	__u32 sz = 16;

	clear(fd);
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);
	/*
	 * CLEAR does not reset the indices, so walk them explicitly: for each
	 * start offset k, fill the whole 16-byte ring (it wraps for k > 0) and
	 * read it back.
	 */
	for (unsigned int k = 0; k < 16; k++) {
		fill(a, 16, k);
		write_all(fd, a, 16);
		CHECK(info_of(fd).used == 16);
		read_exact(fd, b, 16);
		CHECK(memcmp(a, b, 16) == 0);
		write_all(fd, a, 1);	/* advance both indices by one */
		read_exact(fd, b, 1);
	}
	sz = orig;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);
	close(fd);
}

static void t_short_write_and_full(void)
{
	int fd = open_dev(dev0, O_RDWR | O_NONBLOCK);
	unsigned int cap = capacity_of(fd);
	unsigned char *a = malloc(cap + 10);

	clear(fd);
	fill(a, cap + 10, 3);
	CHECK(write(fd, a, cap - 4) == (ssize_t)(cap - 4));
	CHECK(write(fd, a, 10) == 4);		/* only 4 bytes of room */
	errno = 0;
	CHECK(write(fd, a, 1) == -1 && errno == EAGAIN);
	struct pollfd p = { .fd = fd, .events = POLLIN | POLLOUT };

	CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN);	/* full */
	free(a);
	close(fd);
}

static void t_nonblock_read_empty(void)
{
	int fd = open_dev(dev0, O_RDWR | O_NONBLOCK);
	char c;

	clear(fd);
	errno = 0;
	CHECK(read(fd, &c, 1) == -1 && errno == EAGAIN);
	struct pollfd p = { .fd = fd, .events = POLLIN | POLLOUT };

	CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLOUT);	/* empty */
	CHECK(write(fd, "z", 1) == 1);
	CHECK(poll(&p, 1, 0) == 1 && p.revents == (POLLIN | POLLOUT));
	close(fd);
}

static void t_blocking_read_wakes(void)
{
	int fd = open_dev(dev0, O_RDWR);
	struct delayed d = { .fd = fd, .target = my_tid(), .delay_ms = 200, .action = 0 };
	pthread_t th;
	char c = 0;

	clear(fd);
	double t0 = now_ms();

	pthread_create(&th, NULL, delayed_fn, &d);
	CHECK(read(fd, &c, 1) == 1 && c == 'x');
	double waited = now_ms() - t0;

	pthread_join(th, NULL);
	CHECK(d.result == 1);
	CHECK(waited >= 150);	/* it really slept until the write */
	printf("#   reader slept %.0f ms until the writer arrived\n", waited);
	close(fd);
}

static void t_blocking_write_wakes(void)
{
	int fd = open_dev(dev0, O_RDWR);
	unsigned int cap = capacity_of(fd);
	unsigned char *a = malloc(cap);
	struct delayed d = { .fd = fd, .target = my_tid(), .delay_ms = 200, .action = 1 };
	pthread_t th;

	clear(fd);
	fill(a, cap, 4);
	write_all(fd, a, cap);
	double t0 = now_ms();

	pthread_create(&th, NULL, delayed_fn, &d);
	CHECK(write(fd, "w", 1) == 1);	/* blocks until the read frees a byte */
	double waited = now_ms() - t0;

	pthread_join(th, NULL);
	CHECK(d.result == 1);
	CHECK(waited >= 150);
	free(a);
	close(fd);
}

#define POLL_TIMEOUT_MS		10000
#define POLL_WAKE_BOUND_MS	3000	/* helper acts ~50 ms after we sleep */

static void t_poll_wakes(void)
{
	int fd = open_dev(dev0, O_RDWR);
	struct delayed d = { .fd = fd, .target = my_tid(), .delay_ms = 50, .action = 0 };
	struct pollfd p = { .fd = fd, .events = POLLIN };
	pthread_t th;

	clear(fd);
	double t0 = now_ms();

	pthread_create(&th, NULL, delayed_fn, &d);
	CHECK(poll(&p, 1, POLL_TIMEOUT_MS) == 1 && (p.revents & POLLIN));
	/*
	 * Check the time too: when poll() times out, the kernel polls the
	 * device one last time, so without a wake-up it would still return 1,
	 * just POLL_TIMEOUT_MS later.  Only a prompt return proves the wake-up.
	 */
	CHECK(now_ms() - t0 < POLL_WAKE_BOUND_MS);
	pthread_join(th, NULL);
	close(fd);
}

static void t_clear_wakes_writer(void)
{
	int fd = open_dev(dev0, O_RDWR);
	unsigned int cap = capacity_of(fd);
	unsigned char *a = malloc(cap);
	struct delayed d = { .fd = fd, .target = my_tid(), .delay_ms = 50, .action = 2 };
	pthread_t th;

	clear(fd);
	fill(a, cap, 5);
	write_all(fd, a, cap);
	pthread_create(&th, NULL, delayed_fn, &d);
	CHECK(write(fd, "c", 1) == 1);	/* woken by CLEAR making room */
	pthread_join(th, NULL);
	CHECK(d.result == 0);
	CHECK(info_of(fd).used == 1);
	free(a);
	close(fd);
}

static void t_poll_wakes_writer(void)
{
	int fd = open_dev(dev0, O_RDWR);
	unsigned int cap = capacity_of(fd);
	unsigned char *a = malloc(cap);
	struct delayed d = { .fd = fd, .target = my_tid(), .delay_ms = 50, .action = 1 };
	struct pollfd p = { .fd = fd, .events = POLLOUT };
	pthread_t th;

	clear(fd);
	fill(a, cap, 8);
	write_all(fd, a, cap);
	double t0 = now_ms();

	pthread_create(&th, NULL, delayed_fn, &d);
	CHECK(poll(&p, 1, POLL_TIMEOUT_MS) == 1 && (p.revents & POLLOUT));
	CHECK(now_ms() - t0 < POLL_WAKE_BOUND_MS);	/* see t_poll_wakes */
	pthread_join(th, NULL);
	CHECK(d.result == 1);
	free(a);
	close(fd);
}

static void t_resize_wakes_writer(void)
{
	int fd = open_dev(dev0, O_RDWR);
	unsigned int cap = capacity_of(fd);
	unsigned char *a = malloc(cap);
	struct delayed d = { .fd = fd, .target = my_tid(), .delay_ms = 50,
			     .action = 3, .arg = 2 * cap };
	pthread_t th;
	__u32 sz = cap;

	clear(fd);
	fill(a, cap, 9);
	write_all(fd, a, cap);
	pthread_create(&th, NULL, delayed_fn, &d);
	CHECK(write(fd, "g", 1) == 1);	/* woken by RESIZE making room */
	pthread_join(th, NULL);
	CHECK(d.result == 0);
	CHECK(info_of(fd).used == cap + 1);
	clear(fd);
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);
	free(a);
	close(fd);
}

static void t_resize(void)
{
	int fd = open_dev(dev0, O_RDWR);
	unsigned int orig = capacity_of(fd);
	unsigned char a[100], b[100];
	__u32 sz;

	clear(fd);
	fill(a, sizeof(a), 6);
	write_all(fd, a, 60);
	read_exact(fd, b, 50);		/* leave 10 bytes, indices not at 0 */
	write_all(fd, a + 60, 40);	/* 50 bytes buffered */

	sz = 8192;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);
	CHECK(capacity_of(fd) == 8192 && info_of(fd).used == 50);
	sz = 64;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);	/* shrink, 50 fits */
	sz = 32;
	errno = 0;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == -1 && errno == EBUSY);
	sz = 100;
	errno = 0;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == -1 && errno == EINVAL);
	sz = 8;
	errno = 0;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == -1 && errno == EINVAL);
	sz = 1u << 21;
	errno = 0;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == -1 && errno == EINVAL);

	read_exact(fd, b, 50);		/* data survived two migrations */
	CHECK(memcmp(b, a + 50, 50) == 0);

	sz = orig;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);
	CHECK(capacity_of(fd) == orig);
	close(fd);
}

static void t_readonly_cannot_destroy(void)
{
	int rw = open_dev(dev0, O_RDWR);
	int ro = open_dev(dev0, O_RDONLY);
	__u32 sz = 8192;

	clear(rw);
	CHECK(write(rw, "keep", 4) == 4);
	errno = 0;
	CHECK(ioctl(ro, RINGDEV_IOC_CLEAR) == -1 && errno == EBADF);
	errno = 0;
	CHECK(ioctl(ro, RINGDEV_IOC_RESIZE, &sz) == -1 && errno == EBADF);
	CHECK(info_of(ro).used == 4);	/* GET_INFO is fine read-only */
	clear(rw);
	close(ro);
	close(rw);
}

static void t_bad_ioctls(void)
{
	int fd = open_dev(dev0, O_RDWR);

	errno = 0;
	CHECK(ioctl(fd, _IO('x', 1)) == -1 && errno == ENOTTY);
	errno = 0;
	CHECK(ioctl(fd, _IO(RINGDEV_IOC_MAGIC, 99)) == -1 && errno == ENOTTY);
	errno = 0;
	CHECK(ioctl(fd, RINGDEV_IOC_GET_INFO, bad_ptr()) == -1 && errno == EFAULT);
	errno = 0;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, bad_ptr()) == -1 && errno == EFAULT);
	close(fd);
}

static void t_efault_keeps_data(void)
{
	int fd = open_dev(dev0, O_RDWR | O_NONBLOCK);
	long pg = sysconf(_SC_PAGESIZE);
	unsigned char *map, a[10], b[10];

	clear(fd);
	fill(a, sizeof(a), 7);
	write_all(fd, a, 10);

	/* Completely bad pointers: nothing moves. */
	errno = 0;
	CHECK(read(fd, bad_ptr(), 10) == -1 && errno == EFAULT);
	errno = 0;
	CHECK(write(fd, bad_ptr(), 10) == -1 && errno == EFAULT);
	CHECK(info_of(fd).used == 10);

	/* A buffer that runs into an unmapped page: partial copy. */
	map = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(map != MAP_FAILED);
	if (map == MAP_FAILED) {
		close(fd);
		return;
	}
	CHECK(munmap(map + pg, pg) == 0);
	unsigned char *edge = map + pg - 4;	/* 4 valid bytes, then a hole */

	ssize_t r = read(fd, edge, 10);

	CHECK((r == -1 && errno == EFAULT) || (r >= 1 && r <= 4));
	size_t got = r > 0 ? (size_t)r : 0;

	CHECK(memcmp(edge, a, got) == 0);
	/* The invariant: whatever was not delivered is still in the buffer. */
	CHECK(info_of(fd).used == 10 - got);
	read_exact(fd, b, 10 - got);
	CHECK(memcmp(b, a + got, 10 - got) == 0);

	memcpy(edge, "WXYZ", 4);
	r = write(fd, edge, 10);
	CHECK((r == -1 && errno == EFAULT) || (r >= 1 && r <= 4));
	got = r > 0 ? (size_t)r : 0;
	CHECK(info_of(fd).used == got);	/* nothing half-copied was published */
	if (got) {
		read_exact(fd, b, got);
		CHECK(memcmp(b, "WXYZ", got) == 0);
	}
	munmap(map, pg);
	close(fd);
}

static volatile sig_atomic_t got_signal;

static void on_usr1(int sig)
{
	(void)sig;
	got_signal = 1;
}

struct kicker {
	pthread_t target;
	pid_t target_tid;
	int fd;
	int write_after;	/* also write a byte after signalling */
};

static void *kick_fn(void *arg)
{
	struct kicker *k = arg;

	wait_until_sleeping(k->target_tid);	/* blocked in read()/write() */
	sleep_ms(20);
	pthread_kill(k->target, SIGUSR1);
	if (k->write_after) {
		sleep_ms(150);
		CHECK(write(k->fd, "r", 1) == 1);
	}
	return NULL;
}

static void t_signals(void)
{
	int fd = open_dev(dev0, O_RDWR);
	struct sigaction sa = { .sa_handler = on_usr1 };
	struct kicker k = { .target = pthread_self(), .target_tid = my_tid(), .fd = fd };
	pthread_t th;
	char c;

	clear(fd);
	/* Without SA_RESTART: the blocked read returns EINTR. */
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, NULL);
	got_signal = 0;
	pthread_create(&th, NULL, kick_fn, &k);
	errno = 0;
	CHECK(read(fd, &c, 1) == -1 && errno == EINTR);
	CHECK(got_signal);
	pthread_join(th, NULL);

	/* With SA_RESTART: -ERESTARTSYS restarts the read; it gets the byte. */
	sa.sa_flags = SA_RESTART;
	sigaction(SIGUSR1, &sa, NULL);
	got_signal = 0;
	k.write_after = 1;
	pthread_create(&th, NULL, kick_fn, &k);
	CHECK(read(fd, &c, 1) == 1 && c == 'r');
	CHECK(got_signal);
	pthread_join(th, NULL);

	/* A writer blocked on a full buffer is interrupted the same way. */
	unsigned int cap = capacity_of(fd);
	unsigned char *a = malloc(cap);

	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, NULL);
	k.write_after = 0;
	clear(fd);
	fill(a, cap, 10);
	write_all(fd, a, cap);
	pthread_create(&th, NULL, kick_fn, &k);
	errno = 0;
	CHECK(write(fd, "w", 1) == -1 && errno == EINTR);
	pthread_join(th, NULL);
	CHECK(info_of(fd).used == cap);	/* nothing half-written */
	clear(fd);
	free(a);

	signal(SIGUSR1, SIG_DFL);
	close(fd);
}

/* ---- several readers blocked at once, woken by one writer ---- */

#define BR_READERS	4
#define BR_TOTAL	(1u << 20)

static atomic_int br_stop;
static atomic_ullong br_bytes, br_sum;

static void *br_reader(void *arg)
{
	int fd = *(int *)arg;
	unsigned char buf[97];
	unsigned long long sum = 0;

	while (!atomic_load(&br_stop)) {
		ssize_t r = read(fd, buf, sizeof(buf));	/* blocking */

		if (r < 0 && errno == EINTR)
			continue;		/* woken to check br_stop */
		if (r <= 0) {
			CHECK(r > 0);
			break;
		}
		for (ssize_t i = 0; i < r; i++)
			sum += buf[i];
		atomic_fetch_add(&br_bytes, (unsigned long long)r);
	}
	atomic_fetch_add(&br_sum, sum);
	return NULL;
}

static void t_blocking_readers(void)
{
	int fd = open_dev(dev0, O_RDWR);
	unsigned int orig = capacity_of(fd);
	struct sigaction sa = { .sa_handler = on_usr1 };	/* no SA_RESTART */
	pthread_t th[BR_READERS];
	unsigned char chunk[300];
	unsigned long long sum_in = 0;
	uint32_t x = 4242;
	__u32 sz = 64;

	clear(fd);
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);
	sigemptyset(&sa.sa_mask);
	sigaction(SIGUSR1, &sa, NULL);
	atomic_store(&br_stop, 0);
	atomic_store(&br_bytes, 0);
	atomic_store(&br_sum, 0);
	for (int i = 0; i < BR_READERS; i++)
		pthread_create(&th[i], NULL, br_reader, &fd);

	for (size_t sent = 0; sent < BR_TOTAL;) {
		x = x * 1103515245u + 12345u;
		size_t n = 1 + (x >> 16) % sizeof(chunk);

		if (n > BR_TOTAL - sent)
			n = BR_TOTAL - sent;
		for (size_t i = 0; i < n; i++) {
			chunk[i] = (unsigned char)(x >> (i % 24));
			sum_in += chunk[i];
		}
		write_all(fd, chunk, n);
		sent += n;
	}
	for (int i = 0; i < 10000 && atomic_load(&br_bytes) < BR_TOTAL; i++)
		sleep_ms(1);

	/* Release readers still blocked on the now-empty buffer. */
	atomic_store(&br_stop, 1);
	for (int i = 0; i < BR_READERS; i++) {
		for (int tries = 0; tries < 1000; tries++) {
			pthread_kill(th[i], SIGUSR1);
			if (pthread_tryjoin_np(th[i], NULL) == 0)
				break;
			sleep_ms(5);
		}
	}
	signal(SIGUSR1, SIG_DFL);

	CHECK(atomic_load(&br_bytes) == BR_TOTAL);
	CHECK(atomic_load(&br_sum) == sum_in);
	CHECK(info_of(fd).used == 0);
	sz = orig;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);
	close(fd);
}

static void t_not_seekable(void)
{
	int fd = open_dev(dev0, O_RDWR);
	char c;

	errno = 0;
	CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE);
	errno = 0;
	CHECK(pread(fd, &c, 1, 0) == -1 && errno == ESPIPE);
	close(fd);
}

static void t_devices_independent(void)
{
	int a = open_dev(dev0, O_RDWR | O_NONBLOCK);
	int b = open_dev(dev1, O_RDWR | O_NONBLOCK);
	char c;

	clear(a);
	clear(b);
	CHECK(write(a, "A", 1) == 1);
	errno = 0;
	CHECK(read(b, &c, 1) == -1 && errno == EAGAIN);
	CHECK(read(a, &c, 1) == 1 && c == 'A');
	close(a);
	close(b);
}

static void t_open_count(void)
{
	int a = open_dev(dev0, O_RDONLY);
	unsigned int base = info_of(a).open_count;
	int b = open_dev(dev0, O_WRONLY), c = open_dev(dev0, O_RDWR);

	CHECK(info_of(a).open_count == base + 2);
	close(b);
	close(c);
	CHECK(info_of(a).open_count == base);
	close(a);
}

/* ---- stress: one producer, one consumer, exact byte order ---- */

#define SPSC_TOTAL (8u << 20)

static void *spsc_producer(void *arg)
{
	int fd = *(int *)arg;
	unsigned char chunk[1500];
	uint32_t x = 12345;
	size_t sent = 0;

	while (sent < SPSC_TOTAL) {
		x = x * 1103515245u + 12345u;
		size_t n = 1 + (x >> 16) % sizeof(chunk);

		if (n > SPSC_TOTAL - sent)
			n = SPSC_TOTAL - sent;
		for (size_t i = 0; i < n; i++)
			chunk[i] = (unsigned char)((sent + i) % 251);
		write_all(fd, chunk, n);
		sent += n;
	}
	return NULL;
}

static void t_stress_spsc(void)
{
	int fd = open_dev(dev0, O_RDWR);
	unsigned char chunk[2000];
	size_t got = 0, bad = 0;
	uint32_t x = 999;
	pthread_t th;
	__u32 sz = 256;		/* small buffer: lots of blocking and wrapping */

	clear(fd);
	unsigned int orig = capacity_of(fd);

	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);
	double t0 = now_ms();

	pthread_create(&th, NULL, spsc_producer, &fd);
	while (got < SPSC_TOTAL) {
		x = x * 1103515245u + 12345u;
		size_t want = 1 + (x >> 16) % sizeof(chunk);
		ssize_t r = read(fd, chunk, want);

		if (r <= 0) {
			CHECK(r > 0);
			break;
		}
		for (ssize_t i = 0; i < r; i++)
			bad += chunk[i] != (unsigned char)((got + i) % 251);
		got += r;
	}
	pthread_join(th, NULL);
	double ms = now_ms() - t0;

	CHECK(got == SPSC_TOTAL);
	CHECK(bad == 0);
	struct ringdev_info in = info_of(fd);

	CHECK(in.used == 0 && in.bytes_written == SPSC_TOTAL &&
	      in.bytes_read == SPSC_TOTAL);
	printf("#   %u MiB through a 256-byte ring in order, %.0f ms\n",
	       SPSC_TOTAL >> 20, ms);
	sz = orig;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);
	close(fd);
}

/* ---- stress: 4 producers, 4 consumers, nothing lost or duplicated ---- */

#define MP_THREADS	4
#define MP_PER_PRODUCER	(2u << 20)

static atomic_ullong mp_sum_in, mp_sum_out, mp_sq_in, mp_sq_out;
static atomic_ullong mp_bytes_out;

static void *mp_producer(void *arg)
{
	int fd = open_dev(dev0, O_WRONLY);
	uint32_t x = (uint32_t)(uintptr_t)arg * 7919u + 1;
	unsigned char chunk[700];
	unsigned long long sum = 0, sq = 0;
	size_t sent = 0;

	while (sent < MP_PER_PRODUCER) {
		size_t n = 1 + (x % sizeof(chunk));

		if (n > MP_PER_PRODUCER - sent)
			n = MP_PER_PRODUCER - sent;
		for (size_t i = 0; i < n; i++) {
			x ^= x << 13;
			x ^= x >> 17;
			x ^= x << 5;
			chunk[i] = (unsigned char)x;
			sum += chunk[i];
			sq += (unsigned long long)chunk[i] * chunk[i];
		}
		write_all(fd, chunk, n);
		sent += n;
	}
	atomic_fetch_add(&mp_sum_in, sum);
	atomic_fetch_add(&mp_sq_in, sq);
	close(fd);
	return NULL;
}

static void *mp_consumer(void *arg)
{
	/* Non-blocking + poll, so consumers can notice the end and exit. */
	int fd = open_dev(dev0, O_RDONLY | O_NONBLOCK);
	const unsigned long long total = (unsigned long long)MP_THREADS * MP_PER_PRODUCER;
	unsigned char chunk[900];
	unsigned long long sum = 0, sq = 0;

	(void)arg;
	while (atomic_load(&mp_bytes_out) < total) {
		struct pollfd p = { .fd = fd, .events = POLLIN };

		if (poll(&p, 1, 50) <= 0)
			continue;
		ssize_t r = read(fd, chunk, sizeof(chunk));

		if (r < 0 && errno == EAGAIN)
			continue;	/* another consumer took it first */
		if (r <= 0) {
			CHECK(r > 0);
			break;
		}
		for (ssize_t i = 0; i < r; i++) {
			sum += chunk[i];
			sq += (unsigned long long)chunk[i] * chunk[i];
		}
		atomic_fetch_add(&mp_bytes_out, (unsigned long long)r);
	}
	atomic_fetch_add(&mp_sum_out, sum);
	atomic_fetch_add(&mp_sq_out, sq);
	close(fd);
	return NULL;
}

static void t_stress_mpmc(void)
{
	int fd = open_dev(dev0, O_RDWR);
	pthread_t prod[MP_THREADS], cons[MP_THREADS];
	const unsigned long long total = (unsigned long long)MP_THREADS * MP_PER_PRODUCER;
	__u32 sz = 1024;

	clear(fd);
	unsigned int orig = capacity_of(fd);

	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);
	double t0 = now_ms();

	for (uintptr_t i = 0; i < MP_THREADS; i++) {
		pthread_create(&cons[i], NULL, mp_consumer, NULL);
		pthread_create(&prod[i], NULL, mp_producer, (void *)(i + 1));
	}
	for (int i = 0; i < MP_THREADS; i++)
		pthread_join(prod[i], NULL);
	for (int i = 0; i < MP_THREADS; i++)
		pthread_join(cons[i], NULL);
	double ms = now_ms() - t0;

	CHECK(atomic_load(&mp_bytes_out) == total);
	CHECK(atomic_load(&mp_sum_in) == atomic_load(&mp_sum_out));
	CHECK(atomic_load(&mp_sq_in) == atomic_load(&mp_sq_out));
	struct ringdev_info in = info_of(fd);

	CHECK(in.used == 0 && in.bytes_written == total && in.bytes_read == total);
	printf("#   %d writers + %d readers moved %llu MiB, checksums match, %.0f ms\n",
	       MP_THREADS, MP_THREADS, total >> 20, ms);
	sz = orig;
	CHECK(ioctl(fd, RINGDEV_IOC_RESIZE, &sz) == 0);
	close(fd);
}

/* ---------- runner ---------- */

struct test {
	const char *name;
	void (*fn)(void);
};

static const struct test tests[] = {
	{ "info_initial", t_info_initial },
	/* Early on purpose: fills the buffer allocated at module load to its
	 * last byte, before any RESIZE replaces it. */
	{ "short_write_and_full", t_short_write_and_full },
	{ "roundtrip_and_stats", t_roundtrip_and_stats },
	{ "zero_length", t_zero_length },
	{ "wraparound_every_offset", t_wraparound_every_offset },
	{ "nonblock_read_empty", t_nonblock_read_empty },
	{ "blocking_read_wakes", t_blocking_read_wakes },
	{ "blocking_write_wakes", t_blocking_write_wakes },
	{ "poll_wakes_reader", t_poll_wakes },
	{ "poll_wakes_writer", t_poll_wakes_writer },
	{ "clear_wakes_writer", t_clear_wakes_writer },
	{ "resize", t_resize },
	{ "resize_wakes_writer", t_resize_wakes_writer },
	{ "readonly_cannot_clear_or_resize", t_readonly_cannot_destroy },
	{ "bad_ioctls", t_bad_ioctls },
	{ "efault_keeps_data", t_efault_keeps_data },
	{ "signals_eintr_and_restart", t_signals },
	{ "blocking_readers_race", t_blocking_readers },
	{ "not_seekable", t_not_seekable },
	{ "devices_independent", t_devices_independent },
	{ "open_count", t_open_count },
	{ "stress_spsc_order", t_stress_spsc },
	{ "stress_mpmc_checksum", t_stress_mpmc },
};

int main(int argc, char **argv)
{
	const int n = (int)(sizeof(tests) / sizeof(tests[0]));
	int failed = 0;

	if (argc > 1)
		dev0 = argv[1];
	if (argc > 2)
		dev1 = argv[2];
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("1..%d\n", n);
	for (int i = 0; i < n; i++) {
		test_failed = 0;
		alarm(180);		/* watchdog: a hung test kills the run */
		tests[i].fn();
		alarm(0);
		printf("%s %d - %s\n", test_failed ? "not ok" : "ok", i + 1,
		       tests[i].name);
		failed += test_failed;
	}
	printf("# %d/%d passed\n", n - failed, n);
	return failed;
}
