#!/usr/bin/env python3
"""
Mutation testing: does the test suite notice real driver bugs?

Each mutation plants one realistic bug in a copy of the driver and runs
scripts/vmtest.sh on it.  A suite that passes on the real driver but also
passes on a broken one proves little.

    sudo scripts/mutation-test.py                       # Ubuntu kernel
    sudo KDIR=... VMLINUZ=... scripts/mutation-test.py   # a debug kernel
    sudo REPEAT=3 scripts/mutation-test.py no_recheck_after_wake

The unmodified driver runs first and must pass, otherwise every mutant would
"fail" for the same unrelated reason.  A mutant counts as caught only when
the log shows a failing check ("not ok", "vm: FAIL") or a kernel report;
a VM that hangs until the timeout is reported separately.
"""
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_BASE = os.environ.get("OUT_BASE", "/tmp/ringdev-mutants")
REPEAT = int(os.environ.get("REPEAT", "1"))
WAKE_WRITERS = "wake_up_interruptible_poll(&rd->writeq, EPOLLOUT | EPOLLWRNORM);"

# name -> (file, [(exact text, replacement), ...], bug description, needs)
# needs: "any" = every kernel should catch it; "debug" = only expected with
# a sanitizer kernel (KASAN / pattern-initialised stack).
MUTATIONS = {
    "read_commits_uncopied": ("driver/ringdev.c", [(
        "ring_commit_read(&rd->ring, done);",
        "ring_commit_read(&rd->ring, seg[0].len + seg[1].len);")],
        "read() consumes bytes that copy_to_user failed to deliver", "any"),
    "write_publishes_uncopied": ("driver/ringdev.c", [(
        "ring_commit_write(&rd->ring, done);",
        "ring_commit_write(&rd->ring, seg[0].len + seg[1].len);")],
        "write() publishes bytes copy_from_user never filled", "any"),
    "read_no_wake_writers": ("driver/ringdev.c", [(
        "\t\treturn -EFAULT;\n\t" + WAKE_WRITERS + "\n\treturn done;",
        "\t\treturn -EFAULT;\n\treturn done;")],
        "read() frees space but never wakes blocked writers", "any"),
    "write_no_wake_readers": ("driver/ringdev.c", [(
        "\twake_up_interruptible_poll(&rd->readq, EPOLLIN | EPOLLRDNORM);\n", "")],
        "write() adds data but never wakes blocked readers", "any"),
    "poll_skips_readq": ("driver/ringdev.c", [(
        "\tpoll_wait(filp, &rd->readq, wait);\n", "")],
        "poll() does not register on the reader wait queue", "any"),
    "poll_skips_writeq": ("driver/ringdev.c", [(
        "\tpoll_wait(filp, &rd->writeq, wait);\n", "")],
        "poll() does not register on the writer wait queue", "any"),
    "no_recheck_after_wake": ("driver/ringdev.c", [(
        "\twhile (!ready(rd)) {", "\tif (!ready(rd)) {")],
        "condition not re-checked after waking (race between readers)", "any"),
    "ignores_o_nonblock": ("driver/ringdev.c", [(
        "\t\tif (filp->f_flags & O_NONBLOCK)\n\t\t\treturn -EAGAIN;\n", "")],
        "O_NONBLOCK ignored: non-blocking callers sleep", "any"),
    "eintr_not_restartsys": ("driver/ringdev.c", [(
        "\t\tif (wait_event_interruptible(*wq, ready(rd)))\n\t\t\treturn -ERESTARTSYS;",
        "\t\tif (wait_event_interruptible(*wq, ready(rd)))\n\t\t\treturn -EINTR;")],
        "-EINTR instead of -ERESTARTSYS: SA_RESTART stops working", "any"),
    "migrate_wrong_offset": ("driver/ring.h", [(
        "\t\t\tunsigned int off = pos & newmask;",
        "\t\t\tunsigned int off = (pos - r->tail) & newmask;")],
        "resize lays data out from offset 0, ignoring tail", "any"),
    "resize_drops_data": ("driver/ringdev.c", [(
        "\tif (ring_used(&rd->ring) > size) {", "\tif (0) {")],
        "resize allowed to a size smaller than the buffered data", "any"),
    "resize_no_wake": ("driver/ringdev.c", [(
        "\tkvfree(old);\n\t/* A bigger buffer may have room for writers that were waiting. */\n\t"
        + WAKE_WRITERS + "\n",
        "\tkvfree(old);\n")],
        "growing the buffer leaves blocked writers asleep", "any"),
    "clear_no_wake": ("driver/ringdev.c", [(
        "\t\tmutex_unlock(&rd->lock);\n\t\t" + WAKE_WRITERS + "\n\t\treturn 0;",
        "\t\tmutex_unlock(&rd->lock);\n\t\treturn 0;")],
        "CLEAR frees space but leaves writers asleep", "any"),
    "clear_needs_no_write_mode": ("driver/ringdev.c", [(
        "\t\t/* Destroying data needs a file opened for writing. */\n"
        "\t\tif (!(filp->f_mode & FMODE_WRITE))\n\t\t\treturn -EBADF;\n", "")],
        "a read-only file descriptor can CLEAR the buffer", "any"),
    "module_not_pinned": ("driver/ringdev.c", [
        ("\t.owner\t\t= THIS_MODULE,\t/* pins the module while a file is open */\n", ""),
        ("\trd->cdev->owner = THIS_MODULE;\n", "")],
        "no module owner on fops or cdev: rmmod while files are open", "any"),
    "no_wrap_segment": ("driver/ring.h", [(
        "\tseg[1].len = n - first;", "\tseg[1].len = 0;")],
        "second segment dropped: transfers stop at the wrap point", "any"),
    "release_no_decrement": ("driver/ringdev.c", [(
        "\trd->open_count--;\n", "")],
        "release() forgets to drop the open count", "any"),
    "info_leaks_stack": ("driver/ringdev.c", [(
        "\t\tmemset(&info, 0, sizeof(info));\t/* no stack bytes leak via padding */\n", "")],
        "GET_INFO copies uninitialised stack padding to user space", "debug"),
    "uaf_after_resize": ("driver/ringdev.c", [(
        "\tkvfree(old);\n", "\tkvfree(newbuf);\n\t(void)old;\n")],
        "resize frees the NEW buffer and keeps using it (use-after-free)", "debug"),
    "heap_overflow": ("driver/ringdev.c", [(
        "\tunsigned char *buf = kvzalloc(buffer_size, GFP_KERNEL);",
        "\tunsigned char *buf = kvzalloc(buffer_size - 1, GFP_KERNEL);")],
        "buffer allocated one byte short (heap overflow on the last byte)", "debug"),
}

REPORT = re.compile(r"BUG: KASAN|BUG: KFENCE|UBSAN|WARNING:|possible circular|"
                    r"general protection|Oops|kernel BUG|BUG: unable|"
                    r"list_add corruption|list_del corruption|double free")


def evidence(log):
    """Which checks failed, or None if nothing in the log shows a failure."""
    found = [l.strip() for l in log.splitlines()
             if l.startswith("not ok") or "vm: FAIL" in l]
    kernel = [l.strip() for l in log.splitlines() if REPORT.search(l)]
    if kernel:
        found.append("kernel: " + kernel[0][:80])
    return found or None


def run(src_root, work):
    shutil.rmtree(work, ignore_errors=True)
    shutil.copytree(src_root, work, ignore=shutil.ignore_patterns(
        "build", ".git", "*.o", "*.ko", "*.mod*", ".*.cmd"))
    env = dict(os.environ, OUT=os.path.join(work, "build"),
               VM_TIMEOUT=os.environ.get("VM_TIMEOUT", "900"))
    proc = subprocess.run(["bash", os.path.join(work, "scripts", "vmtest.sh")],
                          env=env, stdin=subprocess.DEVNULL,
                          capture_output=True, text=True, errors="replace")
    log = proc.stdout + proc.stderr
    open(os.path.join(work, "run.log"), "w").write(log)
    return proc.returncode, log


def main():
    names = sys.argv[1:] or list(MUTATIONS)
    os.makedirs(OUT_BASE, exist_ok=True)

    t0 = time.time()
    rc, log = run(ROOT, os.path.join(OUT_BASE, "_baseline"))
    if rc != 0 or "RINGDEV RESULT: PASS" not in log:
        print("baseline (unmodified driver) FAILED: fix that first; see "
              + os.path.join(OUT_BASE, "_baseline", "run.log"))
        sys.exit(2)
    print(f"{'baseline':26} pass        {time.time() - t0:5.0f}s", flush=True)

    rows = []
    for name in names:
        path, edits, desc, needs = MUTATIONS[name]
        mutant_src = os.path.join(OUT_BASE, "_src_" + name)
        shutil.rmtree(mutant_src, ignore_errors=True)
        shutil.copytree(ROOT, mutant_src, ignore=shutil.ignore_patterns("build", ".git"))
        target = os.path.join(mutant_src, path)
        src = open(target).read()
        bad_pattern = [old for old, _ in edits if src.count(old) != 1]
        if bad_pattern:
            rows.append((name, "SETUP-ERROR", needs, desc, "pattern not unique: " + bad_pattern[0][:40]))
            print(f"{name:26} SETUP-ERROR", flush=True)
            continue
        for old, new in edits:
            src = src.replace(old, new)
        open(target, "w").write(src)

        verdicts, why = [], ""
        t0 = time.time()
        for i in range(REPEAT):
            rc, log = run(mutant_src, os.path.join(OUT_BASE, f"{name}.{i}"))
            if "== booting VM" not in log:
                verdicts.append("build-fail")
                why = "mutant did not build"
                continue
            ev = evidence(log)
            if "VM timed out" in log:
                verdicts.append("timeout")
                why = "VM hung until the timeout"
            elif rc != 0 and ev:
                verdicts.append("caught")
                why = "; ".join(ev[:3])
            elif rc != 0:
                verdicts.append("unclear")
                why = "run failed without a failing check in the log"
            else:
                verdicts.append("missed")
                why = "all checks passed"
        n_caught = sum(v in ("caught", "timeout") for v in verdicts)
        if "build-fail" in verdicts:
            verdict = "BUILD-FAIL"
        elif n_caught == REPEAT:
            verdict = "caught"
        elif n_caught:
            verdict = f"caught {n_caught}/{REPEAT}"
        else:
            verdict = "MISSED"
        rows.append((name, verdict, needs, desc, why))
        print(f"{name:26} {verdict:11} {time.time() - t0:5.0f}s  [{needs}] {why}", flush=True)

    with open(os.path.join(OUT_BASE, "mutation-results.tsv"), "w") as f:
        f.write("mutant\tverdict\texpected_on\tbug\tevidence\n")
        for row in rows:
            f.write("\t".join(row) + "\n")
    caught = sum(r[1] == "caught" for r in rows)
    print(f"\n{caught}/{len(rows)} mutants caught on every run")


if __name__ == "__main__":
    main()
