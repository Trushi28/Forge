#!/usr/bin/env python3
"""Startup and typing latency of ./forge in a pseudo-terminal.

    make bench                     print the numbers
    BENCH_MAX_FIRST_MS=400 make bench   also fail if a first frame is slower

Forge is stopped with SIGTERM, never SIGKILL, so it can clean up forge-net and
swap files. Everything runs under a throw-away HOME.
"""
import fcntl, os, pty, select, shutil, signal, struct, sys, tempfile, termios, time

FORGE = os.environ.get("FORGE_BIN") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "forge")
C_BLOCK = """\
/* block comment */
static int add_{n}(int a, int b) {{
    const char *s = "text {n}"; // trailing
    for (int i = 0; i < b; i++) {{ a += add_{m}(i, 0x1f); }}
    return a + (int)sizeof(s);
}}
"""


def make_c(path, lines):
    n = 0
    with open(path, "w") as f:
        f.write("#include <stdio.h>\n")
        while n * 6 < lines:
            f.write(C_BLOCK.format(n=n, m=max(n - 1, 0)))
            n += 1


def drain(fd, seconds):
    end = time.time() + seconds
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.02)
        if r:
            try:
                os.read(fd, 65536)
            except OSError:
                return


def run(home, path, press_key):
    t0 = time.perf_counter()
    pid, fd = pty.fork()
    if pid == 0:
        env = dict(os.environ, HOME=home, XDG_CACHE_HOME=home + "/.cache",
                   XDG_CONFIG_HOME=home + "/.config", TERM="xterm-256color")
        os.execve(FORGE, ["forge", path], env)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 120, 0, 0))
    first = latency = sent_at = None
    while time.perf_counter() - t0 < 2.5:
        r, _, _ = select.select([fd], [], [], 0.001)
        now = time.perf_counter() - t0
        if r:
            try:
                data = os.read(fd, 65536)
            except OSError:
                break
            if len(data) > 1000:
                if first is None:
                    first = now
                if sent_at is not None and latency is None and now > sent_at:
                    latency = now - sent_at
        if press_key and sent_at is None and now > 1.8:
            sent_at = now
            os.write(fd, b"x")
    os.kill(pid, signal.SIGTERM)          # clean stop: let forge reap forge-net
    drain(fd, 0.5)
    try:
        os.waitpid(pid, 0)
    except ChildProcessError:
        pass
    return first, latency


def main():
    if not os.access(FORGE, os.X_OK):
        print("bench: build ./forge first (make)")
        return 2
    home = tempfile.mkdtemp(prefix="forge-bench-")
    try:
        os.makedirs(home + "/.config/forge", exist_ok=True)
        cases = [("small .c   (30 lines)", 30), ("medium .c (2,000 lines)", 2000),
                 ("large .c  (10,000 lines)", 10000)]
        worst = 0.0
        print("%-26s %14s %18s" % ("file", "first frame", "keystroke -> redraw"))
        for label, lines in cases:
            path = os.path.join(home, "bench_%d.c" % lines)
            make_c(path, lines)
            first, _ = run(home, path, False)
            _, lat = run(home, path, True)
            worst = max(worst, first or 0)
            print("%-26s %11.0f ms %15.1f ms" % (label, (first or 0) * 1000, (lat or 0) * 1000))
        limit = os.environ.get("BENCH_MAX_FIRST_MS")
        if limit and worst * 1000 > float(limit):
            print("bench: slowest first frame %.0f ms is over BENCH_MAX_FIRST_MS=%s" % (worst * 1000, limit))
            return 1
        return 0
    finally:
        shutil.rmtree(home, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
