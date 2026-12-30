#!/usr/bin/env bash
# Build the module and tests, boot a real kernel in QEMU, run everything.
#
#   scripts/vmtest.sh                 # newest kernel in /lib/modules with headers
#   KVER=6.8.0-90-generic scripts/vmtest.sh
#   KDIR=~/kernel/build-kasan VMLINUZ=~/kernel/build-kasan/arch/x86/boot/bzImage scripts/vmtest.sh
#
# Needs: gcc, make, the kernel's build tree (linux-headers-*), a bootable
# kernel image, qemu-system-x86_64, busybox (static), cpio.  Optional:
# gcc-multilib (adds a 32-bit test run through compat_ioctl), sparse.
# Root is needed for mknod of /dev/console in the initramfs.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=${OUT:-$ROOT/build}
case "$OUT" in
"" | / | "$HOME" | "$ROOT") echo "refusing to use OUT=$OUT" >&2; exit 2 ;;
esac

if [ -z "${KDIR:-}" ]; then
	if [ -z "${KVER:-}" ]; then
		KVER=$(for d in /lib/modules/*/build; do
			[ -e "$d/Makefile" ] && basename "$(dirname "$d")" || :
		done | sort -V | tail -n 1)
	fi
	[ -n "$KVER" ] || { echo "no kernel headers found under /lib/modules" >&2; exit 2; }
	KDIR=/lib/modules/$KVER/build
	VMLINUZ=${VMLINUZ:-/boot/vmlinuz-$KVER}
fi
: "${VMLINUZ:?set VMLINUZ to a bootable kernel image}"
BUSYBOX=${BUSYBOX:-$(command -v busybox)}

echo "== kernel tree: $KDIR"
echo "== kernel image: $VMLINUZ"

rm -rf "$OUT"
mkdir -p "$OUT"
cp -r "$ROOT/driver" "$ROOT/include" "$ROOT/tests" "$OUT/"
rm -f "$OUT"/driver/*.o "$OUT"/driver/*.ko	# never reuse stale objects

echo "== building ringdev.ko (W=1${SPARSE:+, sparse})"
make -s -C "$KDIR" M="$OUT/driver" W=1 ${SPARSE:+C=2} modules 2>&1 | tee "$OUT/build.log"
# Kbuild's note about a different gcc patch level is not a code warning.
if grep -Ei "warning|error" "$OUT/build.log" | grep -v "the compiler differs"; then
	echo "== compiler/sparse/modpost warnings above: failing" >&2
	exit 1
fi

echo "== building static test binaries"
CFLAGS=(-std=gnu11 -O2 -g -Wall -Wextra -Werror -static -pthread)
gcc "${CFLAGS[@]}" -o "$OUT/test_ringdev" "$OUT/tests/test_ringdev.c"
if echo 'int main(void){return 0;}' | gcc -m32 -static -x c - -o /dev/null 2>/dev/null; then
	gcc -m32 "${CFLAGS[@]}" -o "$OUT/test_ringdev32" "$OUT/tests/test_ringdev.c"
else
	echo "== gcc -m32 unavailable (install gcc-multilib): skipping the 32-bit run"
fi

echo "== packing initramfs"
I=$OUT/initramfs
mkdir -p "$I"/{bin,dev,proc,sys,tmp,root}
cp "$BUSYBOX" "$I/bin/busybox"
cp "$OUT/driver/ringdev.ko" "$OUT"/test_ringdev* "$I/root/"
cp "$ROOT/scripts/vm-init.sh" "$I/init"
chmod 755 "$I/init" "$I/bin/busybox"
mknod -m 600 "$I/dev/console" c 5 1
(cd "$I" && find . | cpio -o -H newc --quiet | gzip -1) > "$OUT/initramfs.cpio.gz"

if [ -w /dev/kvm ]; then
	ACCEL=(-enable-kvm -cpu host)
else
	ACCEL=(-cpu max)	# software emulation: slower, still correct
fi

echo "== booting VM (${ACCEL[*]})"
rc=0
timeout "${VM_TIMEOUT:-900}" qemu-system-x86_64 "${ACCEL[@]}" \
	-m 2048 -smp 4 -nographic -no-reboot \
	-kernel "$VMLINUZ" -initrd "$OUT/initramfs.cpio.gz" \
	-append "console=ttyS0 panic=-1 loglevel=4 ${KERNEL_ARGS:-}" \
	< /dev/null | tee "$OUT/vm.log" || rc=$?

if [ "$rc" = 124 ]; then
	echo "== FAIL: VM timed out after ${VM_TIMEOUT:-900}s (log: $OUT/vm.log)" >&2
	exit 1
elif grep -q "RINGDEV RESULT: PASS" "$OUT/vm.log"; then
	echo "== PASS (log: $OUT/vm.log)"
else
	echo "== FAIL (qemu exit $rc, log: $OUT/vm.log)" >&2
	exit 1
fi
