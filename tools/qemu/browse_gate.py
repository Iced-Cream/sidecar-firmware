#!/usr/bin/env python3
"""browse_gate.py: the S8 gap 3 QEMU gate - card browse (0D ask, 0E answer) asked by two boxes at once on one emulated Pi
(generic engine).

sidecar-emu's raspi4b with usb-rytm (slot 0, the host link, no hello) and usb-a4 (hello 3, slot 1) behind the board hub,
a fresh FAT32 card with /Samples/Big (NBIG files: a listing of many card steps and messages), /Samples/Small (3 files) and
/Samples/r.wav, and a scripted link for each box (the oblink stub protocol of sidecar-emu's tools/stublink.py, as
code_gate.py). Each box's link collects its own 0E messages. The timetable (t 0: box 1's link up):

  t 12  box 0: the root               -> Big's and Small's folder numbers (read from its listing)
  t 14  box 0: Big; box 1: Big, 1 ms later              (box 1 asks while box 0's listing is being read)
  t 18  box 1: Big; box 0: Small, 1 ms later            (the same, slot 1 first)
  t 22  box 0: Big, box 1: Small, box 0: Small, box 1: Big, 2 ms apart  (each box's newer ask drops its own older one)
  t 26  box 1: Small, box 0: Big, box 1: Big, box 0: Small, 2 ms apart  (the same, slot 1 first)

Judged (PASS / FAIL lines, summary.json): both boxes attached in slots 0 / 1; for each round, the last listing that
started on each box's link is whole (first 0 .. total, no gap) and is of the folder that box asked for last; nothing on a
link outside the rounds' asks of its own box; /status browse counts every ask; no panic / assert. Before gap 3 the
first box of each round got no answer (the other box's ask took over).

  tools/qemu/browse_gate.py KERNEL OUTDIR
Environment: EMU (the sidecar-emu checkout, default ../sidecar-emu beside this repo), QEMU (default
$EMU/build/qemu-system-aarch64), HTTP_PORT, NBIG (default 300), WORDS (default "sdport=0 display=0 bench=0").
Needs mtools and sfdisk / mkfs.vfat (sidecar-emu tools/mkcard.sh).
"""
import json, os, re, signal, socket, struct, subprocess, sys, tempfile, threading, time, urllib.request

KERNEL, OUT = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.abspath(os.environ.get("EMU", os.path.join(HERE, "..", "..", "..", "sidecar-emu")))
WORDS = os.environ.get("WORDS", "sdport=0 display=0 bench=0")
NBIG = int(os.environ.get("NBIG", "300"))
os.makedirs(OUT, exist_ok=True)
LOG = open(os.path.join(OUT, "run.log"), "w")
RESULTS = []
GO = [None]   # the timetable's 0: box 1's link up
FOLDERS = {}  # name -> number, from box 0's root listing


def log(*a):
    s = " ".join(str(x) for x in a)
    print(s, flush=True)
    LOG.write(s + "\n"); LOG.flush()


def check(name, ok, detail=""):
    RESULTS.append(dict(name=name, ok=bool(ok), detail=detail))
    log(("PASS " if ok else "FAIL ") + name + ((" " + detail) if detail and not ok else ""))


def ask(f):
    return bytes([0xF0, 0x7D, 0x52, 0x54, 0x0D, (f >> 7) & 0x7F, f & 0x7F, 0xF7])


def listings(msgs):
    """0E messages -> listings: [dict(folder, total, names, whole, t)], a new one at each first == 0."""
    out = []
    for t, m in msgs:
        if len(m) < 14 or m[4] != 0x0E: continue
        folder, first, total = m[5] << 7 | m[6], m[9] << 7 | m[10], m[11] << 7 | m[12]
        if first == 0 or not out:
            out.append(dict(folder=folder, total=total, names=[], gap=first != 0, t=t))
        l = out[-1]
        if l["folder"] != folder or l["total"] != total or first != len(l["names"]): l["gap"] = True
        p = 13
        while p + 8 <= len(m) - 1:
            n = m[p + 7]
            l["names"].append((m[p], m[p + 1] << 7 | m[p + 2], bytes(m[p + 8:p + 8 + n]).decode(errors="replace")))
            p += 8 + n
    for l in out: l["whole"] = not l["gap"] and len(l["names"]) == l["total"]
    return out


class Box:
    def __init__(self, name, sock, hello):
        self.name, self.sock, self.hello = name, sock, hello
        self.got = []
        self.connects = 0
        self.lock = threading.Lock()
        self.queue = []   # (t, bytes) to send at t
        srv = socket.socket(socket.AF_UNIX)
        if os.path.exists(sock): os.unlink(sock)
        srv.bind(sock); srv.listen(1)
        self.srv = srv
        threading.Thread(target=self.serve, daemon=True).start()

    def msgs(self, t0=None, t1=None):
        with self.lock:
            return [(t, m) for t, m in self.got if (t0 is None or t >= t0) and (t1 is None or t < t1)]

    def reader(self, c):
        buf, mb = b"", b""

        def need(n):
            nonlocal buf
            while len(buf) < n:
                d = c.recv(65536)
                if not d: raise EOFError
                buf += d
            r, buf = buf[:n], buf[n:]
            return r
        try:
            while True:
                k = need(1)
                if k == b"H":
                    h = need(2); c.sendall(b"H\x01" + bytes([h[1] & 1]))
                elif k == b"A":
                    n = struct.unpack("<I", need(4))[0]; need(n * 48)
                elif k == b"M":
                    n = struct.unpack("<H", need(2))[0]; mb += need(n)
                    while True:
                        s = mb.find(b"\xf0")
                        e = mb.find(b"\xf7", s + 1) if s >= 0 else -1
                        if s < 0: mb = b""; break
                        if e < 0: mb = mb[s:]; break
                        m = mb[s:e + 1]; mb = mb[e + 1:]
                        with self.lock: self.got.append((time.time() - (GO[0] or self.t0), m))
                else:
                    log(self.name, "bad link byte", k); return
        except (EOFError, OSError):
            pass

    def send(self, c, data):
        c.sendall(b"M" + struct.pack("<H", len(data)) + data)

    def serve(self):
        while True:
            c, _ = self.srv.accept()
            self.connects += 1
            self.t0 = time.time()
            if self.hello: GO[0] = self.t0
            log(self.name, "link up (the box attached)")
            threading.Thread(target=self.reader, args=(c,), daemon=True).start()
            try:
                self.run(c)
            except OSError:
                log(self.name, "link down")

    def run(self, c):
        c.sendall(b"N" + struct.pack("<I", 512))
        t0, sent, done = self.t0, 0, set()
        while True:
            time.sleep(0.0005)
            due = int((time.time() - t0) * 48000) - sent
            t = time.time() - GO[0] if GO[0] else -1.0
            if due > 0:
                c.sendall(b"R" + struct.pack("<I", due) + b"\0" * (48 * due) + b"N" + struct.pack("<I", due)); sent += due
            if self.hello and "hello" not in done and t >= 6:
                done.add("hello")
                self.send(c, bytes([0xF0, 0x7D, 0x52, 0x54, 0x4F, 0x01, self.hello >> 7, self.hello & 0x7F, 0x01, 0xF7]))
            with self.lock:
                now = [x for x in self.queue if GO[0] and t >= x[0]]
                self.queue = [x for x in self.queue if x not in now]
            for _, m in now:
                self.send(c, m)


def status(port):
    r = urllib.request.Request(f"http://127.0.0.1:{port}/status", headers={"Host": "10.0.2.15", "Origin": "http://10.0.2.15"})
    return json.loads(urllib.request.urlopen(r, timeout=5).read())


def browse_of(st):   # /status browse (top level, or inside generic)
    return st.get("browse") or (st.get("generic") or {}).get("browse") or {}


def free_port():
    s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p


def make_card(card):
    subprocess.run(["bash", os.path.join(EMU, "sidecar/tools/mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
    src = tempfile.mkdtemp(prefix="browsegate-card-")
    os.makedirs(os.path.join(src, "Big")); os.makedirs(os.path.join(src, "Small"))
    for i in range(NBIG):
        open(os.path.join(src, "Big", "f%03d.wav" % i), "wb").write(b"\0" * (i + 1))
    for i in range(3):
        open(os.path.join(src, "Small", "s%d.wav" % i), "wb").write(b"\0" * 10)
    open(os.path.join(src, "r.wav"), "wb").write(b"\0" * 10)
    img = card + "@@1M"
    subprocess.run(["mmd", "-i", img, "::/Samples"], check=True)
    subprocess.run(["mcopy", "-s", "-i", img, os.path.join(src, "Big"), os.path.join(src, "Small"), os.path.join(src, "r.wav"),
                    "::/Samples/"], check=True)


def main():
    card = os.path.join(OUT, "card.img")
    make_card(card)
    tmp = tempfile.mkdtemp(prefix="browsegate-")
    box0 = Box("box0", os.path.join(tmp, "rytm.sock"), 0)
    a4_sock = os.path.join(tmp, "a4.sock")
    port = int(os.environ.get("HTTP_PORT") or free_port())
    env = dict(os.environ, QEMU=os.environ.get("QEMU", os.path.join(EMU, "build/qemu-system-aarch64")), HTTP_PORT=str(port),
               LINK="unix:" + box0.sock, A4_LINK="unix:" + a4_sock, GADGET_PORT="", CARD=card, UART=os.path.join(OUT, "uart.log"))
    log("kernel", KERNEL, "web port", port, "Big", NBIG, "files")
    q = subprocess.Popen(["bash", os.path.join(EMU, "sidecar/run-sidecar.sh"), KERNEL, WORDS], env=env, start_new_session=True,
                         stdout=open(os.path.join(OUT, "qemu.out"), "w"), stderr=subprocess.STDOUT)
    box1 = None
    rounds = []   # (name, t0, t1, {box: last folder asked}, [asks])
    try:
        t_end = time.time() + 600
        st = None
        while time.time() < t_end:
            try:
                st = status(port)
                if box1 is None:
                    log("web answers; the A4's link starts")
                    box1 = Box("box1", a4_sock, 3)
                if box0.connects and box1.connects: break
            except Exception:
                pass
            time.sleep(2)
        check("/status answers and both boxes' links are up", st is not None and box0.connects and box1 is not None and box1.connects)
        if st is None or box1 is None or not box1.connects: return
        check("/status says engine generic", st.get("engine") == "generic", f"commit {st.get('commit')} dirty {st.get('dirty')}")
        log("kernel commit", st.get("commit"), "dirty", st.get("dirty"))
        boxes = (box0, box1)

        def wait_t(t):
            while not GO[0] or time.time() - GO[0] < t: time.sleep(0.05)

        # the root from box 0: the folder numbers
        wait_t(11)
        with box0.lock: box0.queue.append((12, ask(0)))
        wait_t(13.5)
        root = [l for l in listings(box0.msgs(11.5)) if l["folder"] == 0]
        check("box0: the root listed whole (Big, Small, r.wav)", root and root[-1]["whole"] and
              [n[2] for n in root[-1]["names"]] == ["Big", "Small", "r.wav"], json.dumps(root[-1]["names"] if root else None))
        if not root: return
        for kind, fid, name in root[-1]["names"]:
            if kind == 1: FOLDERS[name] = fid
        big, small = FOLDERS.get("Big", -1), FOLDERS.get("Small", -1)
        log("folders: Big", big, "Small", small)
        stats0 = browse_of(status(port))

        plan = [
            ("t14 box0 Big, box1 Big", 14, [(0, big, 0.000), (1, big, 0.001)]),
            ("t18 box1 Big, box0 Small", 18, [(1, big, 0.000), (0, small, 0.001)]),
            ("t22 box0 Big/Small, box1 Small/Big", 22, [(0, big, 0), (1, small, 0.002), (0, small, 0.004), (1, big, 0.006)]),
            ("t26 box1 Small/Big, box0 Big/Small", 26, [(1, small, 0), (0, big, 0.002), (1, big, 0.004), (0, small, 0.006)]),
        ]
        for name, at, asks in plan:
            for b, f, dt in asks:
                with boxes[b].lock: boxes[b].queue.append((at + dt, ask(f)))
            last = {}
            for b, f, _ in asks: last[b] = f
            rounds.append((name, at - 0.5, at + 3.5, last, asks))
        wait_t(30)
        st30 = status(port)
        with open(os.path.join(OUT, "status-30.json"), "w") as f: json.dump(st30, f, indent=1)
    finally:
        os.killpg(q.pid, signal.SIGTERM)
        try: q.wait(10)
        except subprocess.TimeoutExpired: os.killpg(q.pid, signal.SIGKILL)
    for b in (box0, box1) if box1 else (box0,):
        with open(os.path.join(OUT, b.name + "-answers.txt"), "w") as f:
            for t, m in b.got: f.write("%.4f %s\n" % (t, m.hex(" ")))
    if not rounds:
        return
    want = {big: NBIG, small: 3}
    for name, t0, t1, last, asks in rounds:
        for b in (0, 1):
            ls = listings(boxes[b].msgs(t0, t1))
            f = last[b]
            ok = bool(ls) and ls[-1]["whole"] and ls[-1]["folder"] == f and ls[-1]["total"] == want[f]
            detail = json.dumps([(l["folder"], l["total"], len(l["names"]), l["whole"], round(l["t"], 3)) for l in ls])
            check(f"{name}: box{b} gets its last ask's listing whole (folder {f}, {want[f]} entries)", ok, detail)
            # a listing on this link is only ever of a folder this box asked for in this round
            mine = {ff for bb, ff, _ in asks if bb == b}
            check(f"{name}: box{b}'s link carries only its own folders", all(l["folder"] in mine for l in ls), detail)
    stray = [(b.name, t) for b in boxes for t, m in b.msgs() if len(m) > 4 and m[4] == 0x0E and
             not any(t0 <= t < t1 for _, t0, t1, _, _ in rounds) and not (11.5 <= t < 13.5)]
    check("no 0E outside the asks' windows", not stray, json.dumps(stray[:5]))
    b30 = browse_of(st30)
    n_asks = sum(len(a) for _, _, _, _, a in rounds)
    check(f"/status browse: {n_asks} asks counted", b30.get("asks", 0) - stats0.get("asks", 0) == n_asks, json.dumps([stats0, b30]))
    uart = open(os.path.join(OUT, "uart.log"), errors="replace").read()
    bad = [l for l in uart.splitlines() if re.search(r"panic|assert", l, re.I)]
    check("no panic/assert in the UART log", not bad, bad[0][:200] if bad else "")


try:
    main()
except Exception as e:   # a gate that stops early fails
    check("the gate ran to its end", False, repr(e))
    raise
finally:
    ok = RESULTS and all(r["ok"] for r in RESULTS)
    json.dump(dict(ok=bool(ok), results=RESULTS), open(os.path.join(OUT, "summary.json"), "w"), indent=1)
    log("GATE", "PASS" if ok else "FAIL", f"({sum(r['ok'] for r in RESULTS)}/{len(RESULTS)})")
    sys.exit(0 if ok else 1)
