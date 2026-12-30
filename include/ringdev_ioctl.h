/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/*
 * ringdev_ioctl.h - user-space ABI of the ringdev driver.
 *
 * Shared by the kernel module and user programs, so it only uses
 * fixed-width __u32/__u64 types: the struct layout is identical for
 * 32-bit and 64-bit user space (no pointers, no longs, explicit padding).
 */
#ifndef RINGDEV_IOCTL_H
#define RINGDEV_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* 0xBC is unassigned in Documentation/userspace-api/ioctl/ioctl-number.rst (6.18). */
#define RINGDEV_IOC_MAGIC	0xBC

struct ringdev_info {
	__u32 capacity;		/* buffer size in bytes (power of two) */
	__u32 used;		/* bytes waiting to be read */
	__u64 bytes_written;	/* total accepted by write() since load/clear */
	__u64 bytes_read;	/* total returned by read() since load/clear */
	__u32 open_count;	/* open file descriptions (dup/fork share one) */
	__u32 __pad;		/* keeps the size a multiple of 8 on every ABI */
};

/* Copy the current statistics to user space. */
#define RINGDEV_IOC_GET_INFO	_IOR(RINGDEV_IOC_MAGIC, 1, struct ringdev_info)
/* Discard buffered data and reset counters; wakes blocked writers.
 * CLEAR and RESIZE need a file opened for writing (else EBADF). */
#define RINGDEV_IOC_CLEAR	_IO(RINGDEV_IOC_MAGIC, 2)
/*
 * Replace the buffer with one of the given size (power of two, within the
 * module's limits).  Buffered data is preserved; fails with EBUSY if it
 * would not fit and EINVAL for a bad size.
 */
#define RINGDEV_IOC_RESIZE	_IOW(RINGDEV_IOC_MAGIC, 3, __u32)

#endif /* RINGDEV_IOCTL_H */
