#!/usr/bin/env python3
"""Three editors, three forge-net daemons on loopback, one co-editing session.

Needs: tmux, ./forge and net/target/release/forge-net built.
Each user gets their own HOME in a temporary directory. ann hosts; bob and cy
never trust each other, only ann (the host-relay model).

Run:  python3 tests/e2e_guild3.py
"""
import json, os, shutil, socket, struct, subprocess, sys, tempfile, time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FORGE = os.path.join(REPO, "forge")
NET = os.path.join(REPO, "net", "target", "release", "forge-net")
ROOT = tempfile.mkdtemp(prefix="forge-e2e3-")
USERS = {"ann": 9101, "bob": 9102, "cy": 9103}
COLORS = {"ann": "cyan", "bob": "#e5862d", "cy": "#8d63d9"}
SOCK = "forge-e2e3"
procs = []


def home(u):
    return f"{ROOT}/{u}"


def reap():
    """Stop every forge-net whose HOME is under ROOT (editors start their own)."""
    for pid in [d for d in os.listdir("/proc") if d.isdigit()]:
        try:
            comm = open(f"/proc/{pid}/comm").read().strip()
            env = open(f"/proc/{pid}/environ", "rb").read().split(b"\0")
        except OSError:
            continue
        if comm == "forge-net" and any(e.startswith(b"HOME=" + ROOT.encode()) for e in env):
            try:
                os.kill(int(pid), 15)
            except OSError:
                pass


def setup():
    for u, port in USERS.items():
        os.makedirs(f"{home(u)}/.config/forge", exist_ok=True)
        open(f"{home(u)}/.config/forge/profile.toml", "w").write(
            f'handle = "{u}"\nguild = "e2e"\ncolor = "{COLORS[u]}"\nport = {port}\n')
        # cy goes "away" after 6 s without a key, so the test can see it
        away = "away_after = 6\n" if u == "cy" else ""
        open(f"{home(u)}/.config/forge/config.toml", "w").write(f'[guild]\nhandle = "{u}"\n{away}')
    os.makedirs(f"{ROOT}/work", exist_ok=True)
    open(f"{ROOT}/work/doc.txt", "w").write("héllo wörld\nsecond line\nthird line\n")


def env(u):
    e = dict(os.environ)
    e["HOME"] = home(u)
    e.pop("XDG_CONFIG_HOME", None)
    return e


def start_daemons():
    for u in USERS:
        log = open(f"{ROOT}/{u}.net.log", "w")
        procs.append(subprocess.Popen([NET], env=env(u), stdout=log, stderr=log))
    time.sleep(1.5)


class Ipc:
    def __init__(self, u):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(f"{home(u)}/.config/forge/net/forge-net.sock")
        self.s.settimeout(5)

    def send(self, obj):
        b = json.dumps(obj).encode()
        self.s.sendall(struct.pack(">I", len(b)) + b)

    def recv(self):
        h = b""
        while len(h) < 4:
            h += self.s.recv(4 - len(h))
        n = struct.unpack(">I", h)[0]
        d = b""
        while len(d) < n:
            d += self.s.recv(n - len(d))
        return json.loads(d)

    def until(self, typ):
        for _ in range(50):
            m = self.recv()
            if m.get("type") == typ:
                return m
        raise RuntimeError("no " + typ)


def trust(a, b):
    """a trusts b (a accepts b's invite code)."""
    ib = Ipc(b)
    ib.recv()
    ib.send({"type": "INVITE_CREATE", "addr": f"127.0.0.1:{USERS[b]}"})
    code = ib.until("INVITE_CREATED")["code"]
    ia = Ipc(a)
    ia.recv()
    ia.send({"type": "INVITE_ACCEPT", "code": code})
    assert ia.until("INVITE_ACCEPTED")["handle"] == b


def tm(*a):
    return subprocess.run(["tmux", "-L", SOCK] + list(a), capture_output=True, text=True).stdout


def keys(u, *k):
    tm("send-keys", "-t", u, *k)


def screen(u, esc=False):
    return tm("capture-pane", "-p", *(["-e"] if esc else []), "-t", u)


def wait_for(u, text, t=8):
    end = time.time() + t
    while time.time() < end:
        if text in screen(u):
            return True
        time.sleep(0.2)
    print(f"--- {u} never showed {text!r}:\n{screen(u)}")
    return False


def cmd(u, text):
    keys(u, "C-p")
    time.sleep(0.3)
    keys(u, "-l", text)
    time.sleep(0.3)
    keys(u, "Enter")
    time.sleep(0.4)


failures = []


def check(ok, what):
    print(("PASS " if ok else "FAIL ") + what)
    if not ok:
        failures.append(what)


def rows(text):
    return [l.split(None, 1)[1] for l in text.splitlines()[:8]
            if l[:4].strip().isdigit() and len(l.split(None, 1)) > 1]


def main():
    setup()
    start_daemons()
    for a, b in [("ann", "bob"), ("bob", "ann"), ("ann", "cy"), ("cy", "ann")]:
        trust(a, b)
    check(True, "trust set up over IPC (ann<->bob, ann<->cy; bob and cy never meet)")
    tm("kill-server")
    for u in USERS:
        tm("new-session", "-d", "-s", u, "-x", "110", "-y", "16", "-c", f"{ROOT}/work",
           f"env -u XDG_CONFIG_HOME HOME={home(u)} {FORGE}" + (" doc.txt" if u == "ann" else "")
           + f" 2>{ROOT}/{u}.forge.err")
        tm("set-option", "-t", u, "remain-on-exit", "on")   # keep a dead pane readable
    time.sleep(5)   # let presence settle

    # ann pings only bob from line 2; bob jumps there with Alt+Enter
    keys("ann", "Down")
    cmd("ann", ":ping bob")
    check(wait_for("bob", "ann pinged you") and "[Jump]" in screen("bob"),
          "bob gets ann's ping in a box")
    check("second line" in screen("bob") and "> " in screen("bob"),
          "the ping box shows the lines around ann's cursor")
    check("pinged you" not in screen("cy"), "a ping to bob does not reach cy")
    check("[Jump]" not in screen("ann"), "ann does not get her own ping back")
    keys("bob", "M-Enter")
    time.sleep(1)
    check("[Jump]" not in screen("bob") and "doc.txt" in screen("bob"),
          "Jump opens the pinged file in bob's editor")
    keys("ann", "Up")

    # ann shares doc.txt; bob sees it in the Guild panel and grabs it with Enter
    cmd("ann", ":share")
    time.sleep(1)
    keys("bob", "C-g")
    check(wait_for("bob", "Shared files") and "@ann" in screen("bob"),
          "bob's Guild panel lists the file ann shared")
    keys("bob", "F6")
    time.sleep(0.3)
    keys("bob", "Enter")
    check(wait_for("bob", "Grabbed: doc.txt from ann"), "Enter in the panel grabs the shared file")
    keys("bob", "Escape")
    time.sleep(0.3)   # Esc straight followed by Ctrl+G would read as one Alt sequence
    keys("bob", "C-g")
    time.sleep(0.3)

    cmd("ann", ":collab bob")
    check(wait_for("bob", "ann invites you"), "bob sees ann's invitation")
    cmd("bob", ":collab_accept")
    check(wait_for("bob", "second line"), "bob's tab opens with ann's text")
    check(wait_for("ann", "invites more") or wait_for("ann", "COLLAB ACTIVE"), "ann's session starts")

    cmd("ann", ":collab cy")
    check(wait_for("cy", "ann invites you"), "cy is invited to the running session")
    cmd("cy", ":collab_accept")
    check(wait_for("cy", "third line"), "cy (late joiner) gets the current document")
    time.sleep(1)

    # everybody types at the top of the document at the same moment
    keys("ann", "C-Home")
    keys("ann", "-l", "A>")
    keys("bob", "-l", "B>")
    keys("cy", "-l", "<C")
    time.sleep(2.5)
    shown = {u: screen(u) for u in USERS}
    for u in USERS:
        print(u, rows(shown[u]))
    check(rows(shown["ann"]) == rows(shown["bob"]) == rows(shown["cy"]),
          "all three copies show the same text after concurrent typing")
    check(all(x in "".join(rows(shown[u])) for u in USERS for x in ("A>", "B>", "<C")),
          "everyone's edits are in every copy")

    keys("cy", "C-g")
    time.sleep(1)
    check("In this session" in screen("cy") and "ann" in screen("cy"),
          "the Guild panel lists the session's people")
    keys("cy", "C-g")
    time.sleep(0.3)
    esc = screen("ann", esc=True)
    check("48;2;229;134;45" in esc or "48;2;141;99;217" in esc,
          "ann sees a coloured cursor for another person")

    cmd("bob", ":collab_end")
    time.sleep(1.5)
    keys("cy", "-l", "Z")
    time.sleep(2)
    check("Z" in screen("ann"), "after bob leaves, ann and cy still co-edit")

    cmd("ann", ":collab_end")
    time.sleep(1.5)
    keys("cy", "-l", "Q")
    time.sleep(1)
    check("Q" not in screen("ann"), "after the host ends it, cy's typing no longer reaches ann")

    # cy has not pressed a key for a while: ann's Guild panel shows cy as away
    time.sleep(9)
    keys("ann", "C-g")
    check(wait_for("ann", "@cy away", t=12), "ann sees cy as away after cy's idle time")
    keys("cy", "-l", "x")
    # (within cy's 6 s, before cy is idle long enough to be away again)
    check(wait_for("ann", "\u25cf @cy", t=5), "cy pressing a key brings cy back")


def diagnostics():
    """Everything needed to see why an editor or daemon misbehaved (CI has no tty)."""
    print("=== diagnostics ===")
    for u in USERS:
        st = tm("display-message", "-p", "-t", u,
                "pane_dead=#{pane_dead} status=#{pane_dead_status} signal=#{pane_dead_signal}").strip()
        print(f"--- {u}: {st or 'tmux session gone'}")
        print(screen(u))
        for name in (f"{u}.forge.err", f"{u}.net.log"):
            try:
                print(f"--- {name}:\n" + open(f"{ROOT}/{name}", errors="replace").read()[-1500:])
            except OSError:
                pass


try:
    main()
    if failures:
        diagnostics()
finally:
    tm("kill-server")
    time.sleep(0.5)
    for p in procs:
        p.terminate()
    reap()
    shutil.rmtree(ROOT, ignore_errors=True)

print("FAILED:" if failures else "ALL PASSED", failures)
sys.exit(1 if failures else 0)
