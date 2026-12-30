# ringdev: a blocking ring-buffer character device for Linux

`ringdev` is a loadable Linux kernel module that creates `/dev/ringdev0`,
`/dev/ringdev1`, … Each device is a FIFO byte buffer that several processes
can open at once: `write()` appends bytes and `read()` consumes them in
order. It works much like a named pipe whose buffer lives in a driver. One
difference: `read()` never returns end-of-file. An empty device blocks, so
`cat /dev/ringdev0` waits for more data instead of exiting.

It is a small driver, but it uses the pieces most character drivers need:

| Piece | Where |
|---|---|
| Char device registration (`alloc_chrdev_region`, `cdev_alloc`/`cdev_add`, `class_create`, `device_create` → udev/devtmpfs node) | `ringdev_init`, `ringdev_register` |
| Safe user-memory access (`copy_to_user` / `copy_from_user` / `get_user`, partial-fault handling) | `ringdev_read`, `ringdev_write`, `ringdev_ioctl` |
| Sleeping and waking (`wait_event_interruptible`, two wait queues, `-ERESTARTSYS`) | `ringdev_lock_when` |
| Non-blocking I/O (`O_NONBLOCK` → `EAGAIN`) and `poll`/`select`/`epoll` | `ringdev_lock_when`, `ringdev_poll` |
| `ioctl` ABI with `_IOR`/`_IOW` numbers and a 32/64-bit-safe struct | `include/ringdev_ioctl.h` |
| Module parameters, error unwinding in init, module pinning while open | `ringdev_init`, `ringdev_cleanup`, `.owner` |

## Quick start

```sh
make -C driver                         # build against the running kernel
sudo insmod driver/ringdev.ko buffer_size=4096 ndevices=2
echo hello | sudo tee /dev/ringdev0
sudo dd if=/dev/ringdev0 bs=64 count=1 2>/dev/null     # -> hello
sudo rmmod ringdev
```

Module parameters (read-only in `/sys/module/ringdev/parameters/`):

| Parameter | Default | Allowed |
|---|---|---|
| `buffer_size` | 4096 | power of two, 16 … 1048576 bytes |
| `ndevices` | 2 | 1 … 8 |

Invalid values make `insmod` fail with `EINVAL`.

## Behaviour

| Call | Empty buffer | Full buffer | Otherwise |
|---|---|---|---|
| `read(fd, buf, n)` | sleeps; `EAGAIN` if `O_NONBLOCK` | – | returns `min(n, used)` bytes |
| `write(fd, buf, n)` | – | sleeps; `EAGAIN` if `O_NONBLOCK` | stores `min(n, free)` bytes (short write) |
| `poll` | `POLLOUT` | `POLLIN` | `POLLIN \| POLLOUT` |

- **Short writes, like sockets.** A blocking `write()` returns as soon as it
  has stored at least one byte. Callers loop, as with any stream.
- **Signals.** A blocked reader or writer interrupted by a signal returns
  `-ERESTARTSYS` inside the kernel. The kernel restarts the call if the
  handler was installed with `SA_RESTART`; otherwise user space sees `EINTR`.
  Both paths are tested.
- **Bad pointers lose nothing.** If `copy_to_user` faults partway through, the
  driver returns the bytes it did deliver and leaves the rest in the buffer.
  `write()` publishes only the bytes it fully copied. If nothing was copied,
  the call fails with `EFAULT`.
- **Not seekable.** The device is a stream (`stream_open`), so `lseek` and
  `pread` fail with `ESPIPE`.

### ioctl interface (`include/ringdev_ioctl.h`)

| Command | Argument | Effect |
|---|---|---|
| `RINGDEV_IOC_GET_INFO` | `struct ringdev_info *` (out) | capacity, bytes buffered, total bytes written/read, number of open file descriptions |
| `RINGDEV_IOC_CLEAR` | none | discard buffered data, reset counters, wake writers |
| `RINGDEV_IOC_RESIZE` | `__u32 *` (in) | switch to a new buffer size, keeping buffered data; `EINVAL` for a bad size, `EBUSY` if the data would not fit |

`CLEAR` and `RESIZE` destroy or move data, so they need a file opened for
writing; on a read-only descriptor they fail with `EBADF`. Unknown commands
return `ENOTTY`. The magic number `0xBC` is unassigned in the kernel's
`Documentation/userspace-api/ioctl/ioctl-number.rst` (checked against
6.18); the first choice, `0xB7`, turned out to be taken by nsfs and
remoteproc.

The info struct uses only fixed-width fields with explicit padding, so
32-bit programs on a 64-bit kernel use the same layout (`compat_ptr_ioctl`). The kernel zeroes it before filling it in,
so no stack bytes leak through the padding.

## Design

```
 writer ──write()──► copy_from_user ─► [ ring buffer ] ─► copy_to_user ──read()──► reader
                         ▲                  │   ▲                │
        sleeps on writeq │   wake readq ◄───┘   └──► wake writeq │ sleeps on readq
                         └────────── one mutex per device ───────┘
```

**Ring buffer (`driver/ring.h`).** The capacity is a power of two, so
`index & mask` replaces `index % size`. `head` and `tail` are free-running
32-bit counters that simply overflow; `used = head - tail` stays correct
because unsigned arithmetic wraps modulo 2³². The ring never copies data
itself. It hands out at most two contiguous segments (before and after the
wrap point), the caller copies into or out of them, and then commits only
the bytes actually copied. That split is what makes partial `EFAULT`
handling possible. The header compiles in user space too, so the index
arithmetic is unit-tested before it runs in the kernel.

**Locking.** One mutex per device protects the ring and the counters. A
mutex, not a spinlock, because `copy_to_user`/`copy_from_user` can fault and
sleep. A reader that finds the buffer empty drops the mutex, sleeps on
`readq` until `used != 0`, then takes the mutex again and **re-checks**,
because another reader may have consumed the data first. Writers do the
same on `writeq`. `poll` and the `wait_event` conditions read the counters
without the lock (`READ_ONCE`). Those reads can be stale. With several
readers and writers, the separate loads of `head` and `tail` can even be
mutually inconsistent. Either way the result is a retry or a spurious
"ready", never a lost wake-up: the waiter queues itself before testing, and
the waker updates the counters before calling `wake_up`. Wake-ups pass an
event mask (`wake_up_interruptible_poll`), so epoll waiters are woken only
for the direction they wait on.

**Resize without tearing.** `RINGDEV_IOC_RESIZE` allocates the new buffer
*before* taking the lock, because `kvzalloc` may sleep for a long time. Under
the lock it copies each buffered byte to position `counter & new_mask`.
`head` and `tail` therefore never change, so a resize cannot make a
lockless reader see a nonsense count. The old buffer is freed after
unlocking. `CLEAR` likewise moves only `tail` (to `head`) rather than
resetting both counters. The new buffer is allocated with
`GFP_KERNEL_ACCOUNT`, so the memory is charged to the caller's cgroup.

**Lifetime.** `fops.owner = THIS_MODULE` makes the VFS take a module
reference for every open file, so `rmmod` fails while the device is in use.
Each `struct cdev` is allocated on its own (`cdev_alloc`), not embedded in
the per-device struct. A cdev contains a kobject, whose release can run
after `cdev_del` returns (and does, with `CONFIG_DEBUG_KOBJECT_RELEASE`), so
it must not live in memory the module frees at unload. `init` allocates
every buffer before registering any device, and `ringdev_cleanup` undoes
any partial `init`: nodes first, then cdevs, then memory. The same function
serves `module_exit`.

### Trade-offs and limitations

- The copy to or from user space happens with the device mutex held. That is
  simple and correct, but a user buffer that is slow to fault in (for
  example on `userfaultfd` or a network file system) stalls other users of
  the same device. They wait interruptibly. `O_NONBLOCK` callers wait too,
  because `O_NONBLOCK` covers an empty or full buffer, not the mutex. Linux
  pipes behave the same way. A bounce buffer would avoid the stall, at the
  cost of an extra copy.
- If `init` fails after an earlier device was registered (`cdev_add` or
  `device_create` failing for a later one), a process that opened the
  earlier device in that window would keep a file to freed memory. Doing all
  allocations first makes this unlikely, but it is not impossible.
- No atomicity guarantee for small writes (pipes guarantee `PIPE_BUF`).
  Concurrent writers' bytes can interleave.
- Device nodes are created root-only (`0600`). Add a udev rule to open them
  to other users.
- Only x86-64 has been tested.

## Testing

Everything runs in a QEMU virtual machine booted from a real kernel, so a
driver bug cannot take down the host.

```sh
make unit                 # ring.h logic under AddressSanitizer + UBSan
scripts/vmtest.sh         # build module + tests, boot kernel in QEMU, run all
```

`scripts/vmtest.sh` builds the module with `W=1` (and `sparse` with
`SPARSE=1`) and fails on any compiler, sparse or modpost warning. It then
builds the test program as a static 64-bit binary and, when `gcc-multilib`
is installed, as a 32-bit one. It packs them with busybox into an
initramfs and boots the kernel with `scripts/vm-init.sh` as PID 1. Inside
the VM:

1. `insmod` must reject five invalid parameter combinations with the
   driver's own error message.
2. `tests/test_ringdev.c` runs 23 tests, once as a 64-bit and once as a
   32-bit program; the 32-bit run exercises `compat_ioctl`. They cover:
   - round trip and statistics, zero-length I/O, wrap-around at every start
     offset, short writes, `EAGAIN`;
   - blocking read and write wake-ups, `poll` waking readers and writers,
     `CLEAR` and `RESIZE` waking a blocked writer, and four blocking readers
     racing for one writer's data;
   - resize (grow, shrink, `EBUSY`, `EINVAL`), `EBADF` for `CLEAR`/`RESIZE`
     on a read-only descriptor, bad ioctls;
   - `EFAULT` with partial faults at a page boundary, `EINTR` vs
     `SA_RESTART` for blocked readers and writers, `ESPIPE`, device
     independence, open counting;
   - two stress tests:
     - 8 MiB through a 256-byte ring with one writer and one reader, with
       every byte checked in order;
     - 4 writers and 4 readers (poll + non-blocking reads) moving 8 MiB,
       with byte-count and checksum equality.

   The wake-up tests are deterministic: the helper thread waits until
   `/proc/self/task/<tid>/stat` shows the main thread asleep (blocked in the
   call under test) before it acts. Otherwise a slow machine could run the
   helper first, and the test would pass without exercising a wake-up.
3. A shell round trip (`echo > /dev/ringdev1`, `dd <`).
4. `rmmod` must fail while a file is open and remove the nodes afterwards.
5. 25 load/unload cycles with 8 devices × 1 MiB.
6. On debug kernels, kmemleak must report no new leaks.
7. Checked last, after everything above:
   - the kernel log must contain no `BUG:`, `WARNING:`, `Oops`, lockdep,
     UBSAN, hung-task or RCU-stall report, and no KCSAN report that
     involves ringdev;
   - `/proc/sys/kernel/tainted` must gain no flag other than "out-of-tree"
     and "unsigned module".

`tests/test_ring.c` checks `ring.h` in user space with directed cases,
counter overflow past 2³², and one million random operations compared
against a reference queue.

### Results

Last full run (x86-64, QEMU with KVM, 4 vCPUs). Every row: `insmod` and
parameter checks, 23/23 tests as a 64-bit and as a 32-bit program, shell
round trip, `rmmod` pinning, 25 load/unload cycles each filling a 1 MiB
buffer, a clean kernel log and no new taint.

| Kernel | Detectors | Result |
|---|---|---|
| Ubuntu 6.8.0-163-generic | — (distribution kernel) | PASS |
| 6.18.71 LTS, `scripts/build-debug-kernel.sh kasan` | KASAN (incl. vmalloc), lockdep (`PROVE_LOCKING`), `DEBUG_ATOMIC_SLEEP`, kmemleak, UBSAN, debug objects, `DEBUG_KOBJECT_RELEASE`, pattern-initialised stack | PASS, kmemleak: no leaks |
| 6.18.71 LTS, `scripts/build-debug-kernel.sh kcsan` | KCSAN, lockdep | PASS, no KCSAN reports |

The module also builds with no warnings under `W=1` and `sparse` (`C=2`)
against both kernel trees. `make unit` passes under ASan and UBSan.

**A bug the debug kernel confirmed.** The first version embedded
`struct cdev` in the per-device array and freed the array at unload right
after `cdev_del()`. On the Ubuntu kernel every test passed. On the debug
kernel, `CONFIG_DEBUG_KOBJECT_RELEASE` delays the cdev kobject's release,
and unload produced `ODEBUG: free active object … kobject_delayed_cleanup`
plus a kernel WARNING. The memory freed still held a live timer. The fix
(`cdev_alloc()`, lookup by minor number) is in the current code, and the
same run is now clean.

### Do the tests catch bugs?

A test suite that passes on correct code proves little unless it fails on
broken code. `scripts/mutation-test.py` plants one realistic bug at a time
in a copy of the driver, then runs the whole VM suite on it. The unmodified
driver runs first and must pass. A mutant counts as caught only if a test
fails, a VM check fails, or the kernel reports a problem.

| Planted bug | Ubuntu 6.8 | 6.18 KASAN | Caught by |
|---|---|---|---|
| `read()` consumes bytes `copy_to_user` did not deliver | caught | | `efault_keeps_data` |
| `write()` publishes bytes `copy_from_user` did not fill | caught | | `efault_keeps_data` |
| `read()` never wakes blocked writers | caught | | watchdog: blocked writer hangs |
| `write()` never wakes blocked readers | caught | | watchdog: blocked reader hangs |
| `poll` not registered on the reader queue | caught | | `poll_wakes_reader` (timing bound) |
| `poll` not registered on the writer queue | caught | | `poll_wakes_writer` (timing bound) |
| no re-check after waking (`if` instead of `while`) | caught (3/3 runs) | | `blocking_readers_race` |
| `O_NONBLOCK` ignored | caught | | watchdog: non-blocking call sleeps |
| `-EINTR` instead of `-ERESTARTSYS` | caught | | `signals_eintr_and_restart` (`SA_RESTART` case) |
| resize copies data to the wrong offsets | caught | | `resize` |
| resize allowed below the buffered size | caught | | VM hang (kernel memory corrupted) |
| resize does not wake writers | caught | | watchdog |
| `CLEAR` does not wake writers | caught | | watchdog |
| read-only fd allowed to `CLEAR` | caught | | `readonly_cannot_clear_or_resize` |
| module not pinned by open files | caught | | VM hang (module freed under an open file) |
| second (wrapped) segment dropped | caught | | `short_write_and_full` |
| `release()` forgets the open count | caught | | `open_count` |
| `GET_INFO` leaks stack padding (no `memset`) | missed | caught | `info_initial`, once the stack is pattern-initialised |
| resize frees the new buffer (use-after-free) | caught | caught | Ubuntu: `resize` sees corrupted data; KASAN: `slab-use-after-free in _copy_from_user` |
| buffer one byte short (heap overflow) | missed | caught | KASAN: `slab-out-of-bounds in _copy_from_user` |

**Result: 20 of 20 caught.** The stock kernel catches 18; the two it misses
are exactly the memory-safety bugs a debug kernel exists to catch. On
Ubuntu's kernel, 4095 bytes still land in a 4096-byte slab object, and the
default zero-initialised stack hides the padding leak.

The first mutation run exposed three weaknesses in the tests:
1. Both `poll` mutants survived. When `poll()` times out, the kernel checks
   the device one last time before returning, so a `poll` that was never
   woken still returned 1, just 5 s late. The tests now require the call to
   return well within the timeout.
2. Wake-up tests used a fixed delay. On a loaded host the helper thread
   could act before the main thread was blocked, so a test could pass
   without exercising a wake-up. The helper now waits until the main thread
   is asleep.
3. The heap-overflow mutant survived even under KASAN. Every test that filled
   the buffer to its last byte ran after a resize had already replaced the
   buffer allocated at load time. A full-buffer test now runs first, and the
   reload loop fills each new 1 MiB buffer.

The table above is from the final version of the tests.

## Layout

```
driver/ringdev.c          the module
driver/ring.h             ring-buffer logic (kernel + user space)
include/ringdev_ioctl.h   ioctl numbers and struct, shared with user space
tests/test_ring.c         unit tests for ring.h (ASan/UBSan)
tests/test_ringdev.c      integration tests against the loaded module
scripts/vmtest.sh         build + boot QEMU + run everything
scripts/vm-init.sh        PID 1 inside the test VM
scripts/build-debug-kernel.sh   KASAN/lockdep/kmemleak and KCSAN kernels
scripts/mutation-test.py  plants bugs to check the tests notice them
```

## License

Dual MIT/GPL-2.0 (`SPDX-License-Identifier: GPL-2.0 OR MIT`).
