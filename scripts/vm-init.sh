#!/bin/busybox sh
# PID 1 inside the test VM (packed into the initramfs as /init).
# Loads the module, runs every check, prints one RESULT line, powers off.

/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null

fail=0
pass() { echo "vm: ok   - $*"; }
bad()  { echo "vm: FAIL - $*"; fail=1; }
skip() { echo "vm: skip - $*"; }

echo "vm: kernel $(uname -r), $(nproc) CPUs"
# Only messages caused by the tests count: start the log check from here.
dmesg -c > /tmp/boot.log
taint_before=$(cat /proc/sys/kernel/tainted)

# kmemleak (debug kernels): stop the background scanner and forget objects
# allocated during boot, so only leaks created by the tests are reported.
KML=/sys/kernel/debug/kmemleak
if [ -e $KML ]; then
	echo scan=off > $KML
	echo scan > $KML
	echo clear > $KML
fi

# 1. Invalid module parameters must be refused by the driver's own check.
for args in "buffer_size=1000" "buffer_size=8" "buffer_size=2097152" \
	    "ndevices=0" "ndevices=9"; do
	before=$(dmesg | wc -l)
	if insmod /root/ringdev.ko $args 2>/dev/null; then
		bad "insmod accepted $args"
		rmmod ringdev
	elif dmesg | tail -n +$((before + 1)) | grep -q "ringdev: .* must be"; then
		pass "insmod rejects $args"
	else
		bad "insmod $args failed, but not with the driver's message"
	fi
done

# 2. Load and check the device nodes and sysfs parameters.
if insmod /root/ringdev.ko buffer_size=4096 ndevices=2; then
	pass "insmod buffer_size=4096 ndevices=2"
else
	bad "insmod"
fi
[ -c /dev/ringdev0 ] && [ -c /dev/ringdev1 ] && [ ! -e /dev/ringdev2 ] \
	&& pass "/dev/ringdev0 and /dev/ringdev1 created" \
	|| bad "device nodes: $(ls /dev | grep ringdev)"
[ "$(cat /sys/module/ringdev/parameters/buffer_size)" = 4096 ] \
	&& pass "sysfs parameter buffer_size=4096" || bad "sysfs parameter"

# 3. The C test suite, 64-bit and (if built) 32-bit via compat_ioctl.
for t in test_ringdev test_ringdev32; do
	[ -x /root/$t ] || { skip "$t not built"; continue; }
	if /root/$t /dev/ringdev0 /dev/ringdev1; then
		pass "$t"
	else
		bad "$t (exit $?)"
	fi
done

# 4. Shell-level smoke test, the way a user would try it.
echo "hello from the shell" > /dev/ringdev1
line=$(dd if=/dev/ringdev1 bs=64 count=1 2>/dev/null)
[ "$line" = "hello from the shell" ] && pass "echo > dev; dd < dev" \
	|| bad "shell round trip got '$line'"

# 5. An open file pins the module: rmmod must fail until it is closed.
exec 3</dev/ringdev0
if rmmod ringdev 2>/dev/null; then bad "rmmod succeeded while open"; else
	pass "rmmod refused while /dev/ringdev0 is open"; fi
exec 3<&-

# 6. Unload removes the nodes; repeated load/unload must stay clean.
rmmod ringdev && [ ! -e /dev/ringdev0 ] && pass "rmmod removes the nodes" \
	|| bad "rmmod"
i=0
while [ $i -lt 25 ]; do
	insmod /root/ringdev.ko ndevices=8 buffer_size=1048576 || { bad "reload $i"; break; }
	# Fill a freshly allocated 1 MiB buffer to its last byte and drain it.
	# busybox dd reports "1+0 records out" for one full 1 MiB write and
	# "0+1" for a short one.
	n=$(dd if=/dev/zero of=/dev/ringdev7 bs=1048576 count=1 2>&1 | grep -c "^1+0 records out")
	[ "$n" = 1 ] || { bad "1 MiB fill after reload $i"; break; }
	dd if=/dev/ringdev7 of=/dev/null bs=1048576 count=1 2>/dev/null || { bad "drain $i"; break; }
	rmmod ringdev || { bad "unload $i"; break; }
	i=$((i + 1))
done
[ $i -eq 25 ] && pass "25 load/unload cycles with 8 x 1 MiB devices, each filled once"

# Give deferred work (delayed kobject release, RCU frees) time to run.
sleep 5

# 7. Memory leaks (debug kernels only).
if [ -e $KML ]; then
	echo scan > $KML
	sleep 6
	echo scan > $KML
	leaks=$(grep -c "unreferenced object" $KML)
	if [ "$leaks" = 0 ]; then pass "kmemleak: no leaks"; else
		bad "kmemleak: $leaks leaks"; cat $KML; fi
else
	skip "kmemleak not in this kernel"
fi

# 8. Kernel log and taint, checked last so nothing above escapes them.
log=$(dmesg)
if echo "$log" | grep -E "BUG:|WARNING:|Oops|Call Trace|general protection|UBSAN|possible circular|possible recursive|INFO: task .* blocked|rcu: INFO|kmemleak: .* new suspected"; then
	bad "kernel log has errors (see above)"
else
	pass "kernel log clean"
fi
# KCSAN reports races anywhere in the kernel; fail only on ringdev's own.
if echo "$log" | grep -q "BUG: KCSAN"; then
	if echo "$log" | grep -A 12 "BUG: KCSAN" | grep -q "ringdev"; then
		bad "KCSAN data race in ringdev"
	else
		skip "KCSAN reports outside ringdev only (not counted)"
	fi
fi
# Taint flags 4096 (O, out-of-tree) and 8192 (E, unsigned) are expected for
# a test module; any other new flag (W warning, D oops, B bad page, ...) fails.
taint_after=$(cat /proc/sys/kernel/tainted)
new_taint=$(( (taint_after & ~taint_before) & ~(4096 | 8192) ))
if [ "$new_taint" = 0 ]; then pass "kernel not tainted by a warning or oops"; else
	bad "new kernel taint flags: $new_taint"; fi

if [ $fail != 0 ]; then
	echo "---- kernel log since the tests started ----"
	echo "$log"
fi
dmesg | grep -i ringdev | tail -n 3

if [ $fail = 0 ]; then echo "RINGDEV RESULT: PASS"; else echo "RINGDEV RESULT: FAIL"; fi
sync
poweroff -f
