#!/usr/bin/env bash
# Build mainline LTS kernels with runtime bug detectors, for scripts/vmtest.sh.
#
#   scripts/build-debug-kernel.sh kasan   # KASAN + lockdep + kmemleak + UBSAN + ...
#   scripts/build-debug-kernel.sh kcsan   # KCSAN data-race detector (cannot be combined with KASAN)
#
# Then:  KDIR=$WORK/build-kasan VMLINUZ=$WORK/build-kasan/arch/x86/boot/bzImage scripts/vmtest.sh
#
# Needs: build-essential flex bison bc libelf-dev libssl-dev curl xz-utils.
set -euo pipefail

FLAVOR=${1:?usage: $0 kasan|kcsan}
VERSION=${KERNEL_VERSION:-6.18.71}
WORK=${WORK:-$HOME/kernel}
SRC=$WORK/linux-$VERSION
O=$WORK/build-$FLAVOR

mkdir -p "$WORK"
cd "$WORK"
if [ ! -d "$SRC" ]; then
	major=${VERSION%%.*}
	url=https://cdn.kernel.org/pub/linux/kernel/v$major.x
	curl -fsSLO "$url/linux-$VERSION.tar.xz"
	curl -fsSL "$url/sha256sums.asc" -o sha256sums.asc
	grep " linux-$VERSION.tar.xz\$" sha256sums.asc | sha256sum -c -
	tar xf "linux-$VERSION.tar.xz"
fi

mkdir -p "$O"
make -s -C "$SRC" O="$O" defconfig

# Options shared by both flavours: lock checking, sleeping-in-atomic checks,
# list corruption checks, hardened usercopy, debugfs.
common=(
	-e DEBUG_KERNEL -e DEBUG_INFO_NONE -d DEBUG_INFO_BTF
	-e PROVE_LOCKING -e DEBUG_ATOMIC_SLEEP -e DEBUG_LIST
	-e HARDENED_USERCOPY -e DEBUG_FS -e MODULES -e MODULE_UNLOAD
	-e DEVTMPFS -e DEVTMPFS_MOUNT -e BLK_DEV_INITRD
	-d MODULE_SIG -d RANDOMIZE_BASE
)
case $FLAVOR in
kasan)
	# KASAN_VMALLOC: the 1 MiB buffers may come from vmalloc (kvzalloc).
	# DEBUG_KOBJECT_RELEASE: delays kobject release to expose lifetime bugs.
	# INIT_STACK_ALL_PATTERN: uninitialised stack reads become visible
	# (the usual ALL_ZERO default would hide an info leak).
	extra=(-e KASAN -e KASAN_GENERIC -e KASAN_INLINE -e KASAN_VMALLOC
	       -e DEBUG_KMEMLEAK -e UBSAN -e UBSAN_BOUNDS -e FORTIFY_SOURCE
	       -e DEBUG_OBJECTS -e DEBUG_OBJECTS_FREE -e DEBUG_OBJECTS_TIMERS
	       -e DEBUG_KOBJECT_RELEASE
	       -d INIT_STACK_ALL_ZERO -e INIT_STACK_ALL_PATTERN)
	;;
kcsan)
	# Default KCSAN rules (not STRICT), so unrelated kernel code stays quiet.
	extra=(-e KCSAN)
	;;
*)
	echo "unknown flavour $FLAVOR" >&2
	exit 2
	;;
esac
"$SRC/scripts/config" --file "$O/.config" "${common[@]}" "${extra[@]}"
make -s -C "$SRC" O="$O" olddefconfig

# Fail loudly if Kconfig silently dropped a detector we asked for.
want="PROVE_LOCKING DEBUG_ATOMIC_SLEEP DEBUG_LIST MODULE_UNLOAD DEVTMPFS DEBUG_FS"
if [ "$FLAVOR" = kasan ]; then
	want="$want KASAN KASAN_INLINE KASAN_VMALLOC DEBUG_KMEMLEAK UBSAN UBSAN_BOUNDS DEBUG_KOBJECT_RELEASE INIT_STACK_ALL_PATTERN"
else
	want="$want KCSAN"
fi
for opt in $want; do
	grep -q "^CONFIG_$opt=y" "$O/.config" || { echo "CONFIG_$opt did not stick" >&2; exit 1; }
done

make -s -C "$SRC" O="$O" -j"$(nproc)"	# vmlinux, bzImage, Module.symvers
echo "built $O/arch/x86/boot/bzImage"
