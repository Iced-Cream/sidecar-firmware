#!/usr/bin/env python3
"""code_gate.py: the S8 gap 4 QEMU gate - one shipped code blob shared by two boxes on one emulated Pi (generic engine).

sidecar-emu's raspi4b with usb-rytm (slot 0, the host link, no hello) and usb-a4 (hello 3, slot 1) behind the board hub,
a fresh FAT32 card, and a scripted link for each box (the oblink stub protocol of sidecar-emu's tools/stublink.py, as
voice_gate.py). Both boxes offer the same SCX blob (BLOB, default TGAIN from sidecar-core blobs/), owner byte 9 each:

  t 14  box 0: 33 OFFER           -> 73 SEND (the card is empty), then the upload over BULK kind 1: 2C OPEN with the
                                     SHA-256 -> 6C WANT 0, 2D CHUNKs, 2E COMMIT -> 6E DONE 0, then the OFFER's 74 LOADED
  t 24  box 1: 33 OFFER (same blob) -> 74 LOADED at once: no 73, no second load (one owner a box, S8 gap 4)
  t 26  both: 30 PLACE <name> slot 0 -> 70 PLACED on each box's own link; the blob runs in both boxes' slots
  t 30  box 0: 36 DROP              -> the blob stays loaded: box 1 still holds it (/status code owners -1, 137)
  t 32  box 0: 30 PLACE again       -> 71 REFUSED 9 (box 0 let go); box 1: 33 OFFER, owner 5 -> 75 12 (same box clash)
  t 34  box 0: 31 FREE all; t 36 box 1: 31 FREE all, 36 DROP -> unloaded (/status code blobs empty)

Judged (PASS / FAIL lines, summary.json): both boxes attached in slots 0 / 1; every answer above on the box's own link
(none on the other's); /status code at t 28 one blob, owners 9 and 137 (box 1's key), 2 slots, and dsp TGAIN in slot 0
of both boxes; at t 33 still loaded, owners -1 and 137; at t 40 none loaded; exactly one "code: <name> loaded" in the
UART log; no panic / assert.

  tools/qemu/code_gate.py KERNEL OUTDIR
Environment: BLOB (the .scx), BLOB_NAME (its name, default TGAIN;
not NAME: WSL sets NAME to the host name, and an OFFER under that name is refused 75 5 after its upload), EMU (the sidecar-emu checkout, default ../sidecar-emu beside
this repo), QEMU (default $EMU/build/qemu-system-aarch64), CPUS, HTTP_PORT, WORDS (default "sdport=0 display=0 bench=0").
Needs mtools and sfdisk / mkfs.vfat (sidecar-emu tools/mkcard.sh).
"""
import hashlib, json, os, re, signal, socket, struct, subprocess, sys, tempfile, threading, time, urllib.request

KERNEL, OUT = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.abspath(os.environ.get("EMU", os.path.join(HERE, "..", "..", "..", "sidecar-emu")))
BLOB = os.path.abspath(os.environ.get("BLOB", os.path.join(HERE, "..", "..", "..", "sidecar-core", "blobs", "build", "tgain.scx")))
NAME = os.environ.get("BLOB_NAME", "TGAIN")   # not $NAME: WSL exports the host name there
WORDS = os.environ.get("WORDS", "sdport=0 display=0 bench=0")
os.makedirs(OUT, exist_ok=True)
LOG = open(os.path.join(OUT, "run.log"), "w")
RESULTS = []
GO = [None]   # the timetable's 0: box 1's link up
DATA = open(BLOB, "rb").read()
SHA = hashlib.sha256(DATA).digest()
OWNER = 9
KEY1 = 0x80 | OWNER   # box 1's owner key in /status (kv::owner_key)


def log(*a):
    s = " ".join(str(x) for x in a)
    print(s, flush=True)
    LOG.write(s + "\n"); LOG.flush()


def check(name, ok, detail=""):
    RESULTS.append(dict(name=name, ok=bool(ok), detail=detail))
    log(("PASS " if ok else "FAIL ") + name + ((" " + detail) if detail and not ok else ""))


def sx(op, *body):
    return bytes([0xF0, 0x7D, 0x52, 0x54, 0x51, 0x01, op] + [b for x in body for b in (x if isinstance(x, (list, bytes)) else [x])] + [0xF7])


def p5(v):
    return [(v >> 28) & 0x0F, (v >> 21) & 0x7F, (v >> 14) & 0x7F, (v >> 7) & 0x7F, v & 0x7F]


def pack7(d):
    out = []
    for i in range(0, len(d), 7):
        g = d[i:i + 7]
        out.append(sum(((b >> 7) & 1) << k for k, b in enumerate(g)))
        out += [b & 0x7F for b in g]
    return out


def name8(s):
    b = list(s.encode())[:8]
    return b + [0] * (8 - len(b))


def offer(seq, owner):
    return sx(0x33, seq, owner, pack7(SHA), p5(len(DATA)), name8(NAME))


class Box:
    def __init__(self, name, sock, hello, project, plan):
        self.name, self.sock, self.hello, self.project, self.plan = name, sock, hello, project, plan
        self.got = []
        self.connects = 0
        self.lock = threading.Lock()
        srv = socket.socket(socket.AF_UNIX)
        if os.path.exists(sock): os.unlink(sock)
        srv.bind(sock); srv.listen(1)
        self.srv = srv
        threading.Thread(target=self.serve, daemon=True).start()

    def answers(self, op, seq=None):
        with self.lock:
            return [m for _, m in self.got if len(m) > 8 and m[4] == 0x51 and m[6] == op and (seq is None or m[7] == seq)]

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

    def upload(self, c):   # after 73: BULK OPEN up kind 1 with the hash, the chunks from WANT's offset, COMMIT
        self.send(c, sx(0x2C, 2, OWNER, 0, 1, p5(len(DATA)), name8(NAME), pack7(SHA)))
        t_end = time.time() + 10
        while time.time() < t_end and not self.answers(0x6C, 2) and not self.answers(0x6F, 2): time.sleep(0.05)
        w = self.answers(0x6C, 2)
        if not w:
            log(self.name, "no 6C WANT for the upload:", " ".join(m.hex() for m in self.answers(0x6F, 2)))
            return
        m = w[0]
        off = m[9] << 28 | m[10] << 21 | m[11] << 14 | m[12] << 7 | m[13]
        while off < len(DATA):
            d = DATA[off:off + 112]
            self.send(c, sx(0x2D, 2, OWNER, p5(off), pack7(d)))
            off += len(d)
            time.sleep(0.004)
        self.send(c, sx(0x2E, 2, OWNER))
        log(self.name, "upload sent:", len(DATA), "bytes")

    def run(self, c):
        c.sendall(b"N" + struct.pack("<I", 512))
        t0, sent, done = self.t0, 0, set()
        while True:
            time.sleep(0.005)
            due = int((time.time() - t0) * 48000) - sent
            t = time.time() - GO[0] if GO[0] else -1.0
            if due > 0:
                c.sendall(b"R" + struct.pack("<I", due) + b"\0" * (48 * due) + b"N" + struct.pack("<I", due)); sent += due
            if self.hello and "hello" not in done and t >= 6:
                done.add("hello")
                self.send(c, bytes([0xF0, 0x7D, 0x52, 0x54, 0x4F, 0x01, self.hello >> 7, self.hello & 0x7F, 0x01, 0xF7]))
            if "store" not in done and t >= 10:   # the companion's store session: HELLO (its project)
                done.add("store")
                self.send(c, sx(0x00, p5(self.project)))
            for key, at, msgs in self.plan:
                if key not in done and t >= at:
                    done.add(key)
                    if msgs == "upload":
                        self.upload(c)
                    elif msgs == "upload-on-73":
                        if self.answers(0x73, 1): self.upload(c)
                        else: log(self.name, "no 73 SEND before the upload")
                    else:
                        for m in msgs: self.send(c, m)


def status(port):
    r = urllib.request.Request(f"http://127.0.0.1:{port}/status", headers={"Host": "10.0.2.15", "Origin": "http://10.0.2.15"})
    return json.loads(urllib.request.urlopen(r, timeout=5).read())


def free_port():
    s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p


def main():
    log("blob", BLOB, NAME, len(DATA), "bytes, sha256", SHA.hex())
    card = os.path.join(OUT, "card.img")
    subprocess.run(["bash", os.path.join(EMU, "sidecar/tools/mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
    tmp = tempfile.mkdtemp(prefix="codegate-")
    nm = list(NAME.encode())
    plan0 = [
        ("offer", 14, [offer(1, OWNER)]),
        ("upload", 15, "upload-on-73"),
        ("place", 26, [sx(0x30, 3, OWNER, 0, nm)]),
        ("drop", 30, [sx(0x36, OWNER, name8(NAME))]),
        ("place2", 32, [sx(0x30, 4, OWNER, 0x7F, nm)]),
        ("free", 34, [sx(0x31, OWNER, 0x7F)]),
    ]
    plan1 = [
        ("offer", 24, [offer(1, OWNER)]),
        ("place", 26, [sx(0x30, 3, OWNER, 0, nm)]),
        ("clash", 32, [offer(5, 5)]),
        ("free", 36, [sx(0x31, OWNER, 0x7F), sx(0x36, OWNER, name8(NAME))]),
    ]
    rytm = Box("box0", os.path.join(tmp, "rytm.sock"), 0, 0x11111111, plan0)
    a4_sock = os.path.join(tmp, "a4.sock")
    port = int(os.environ.get("HTTP_PORT") or free_port())
    env = dict(os.environ, QEMU=os.environ.get("QEMU", os.path.join(EMU, "build/qemu-system-aarch64")), HTTP_PORT=str(port),
               LINK="unix:" + rytm.sock, A4_LINK="unix:" + a4_sock, GADGET_PORT="", CARD=card, UART=os.path.join(OUT, "uart.log"))
    log("kernel", KERNEL, "web port", port)
    q = subprocess.Popen(["bash", os.path.join(EMU, "sidecar/run-sidecar.sh"), KERNEL, WORDS], env=env, start_new_session=True,
                         stdout=open(os.path.join(OUT, "qemu.out"), "w"), stderr=subprocess.STDOUT)
    snaps = {}
    a4 = None
    try:
        t_end = time.time() + 600
        st = None
        while time.time() < t_end:
            try:
                st = status(port)
                if a4 is None:
                    log("web answers; the A4's link starts")
                    a4 = Box("box1", a4_sock, 3, 0x22222222, plan1)
                if rytm.connects and a4.connects: break
            except Exception:
                pass
            time.sleep(2)
        check("/status answers and both boxes' links are up", st is not None and rytm.connects and a4 is not None and a4.connects)
        if st is None or a4 is None or not a4.connects: return
        check("/status says engine generic", st.get("engine") == "generic", f"commit {st.get('commit')} dirty {st.get('dirty')}")
        log("kernel commit", st.get("commit"), "dirty", st.get("dirty"))
        base = GO[0]

        def at(t):
            while time.time() - base < t: time.sleep(0.2)
            s = status(port)
            snaps[t] = s
            with open(os.path.join(OUT, "status-%02d.json" % t), "w") as f: json.dump(s, f, indent=1)
            return s
        s12 = at(12)
        slots = s12.get("slots", [])
        check("slots: box 0 the Rytm, box 1 the A4", len(slots) == 2 and "rytm" in str(slots[0].get("box")).lower() and
              "a4" in str(slots[1].get("box")).lower(), json.dumps([(x.get("slot"), x.get("box")) for x in slots]))
        at(23); at(28); at(33); at(40)
    finally:
        os.killpg(q.pid, signal.SIGTERM)
        try: q.wait(10)
        except subprocess.TimeoutExpired: os.killpg(q.pid, signal.SIGKILL)
    for b in (rytm, a4) if a4 else (rytm,):
        with open(os.path.join(OUT, b.name + "-answers.txt"), "w") as f:
            for t, m in b.got: f.write("%.2f %s\n" % (t, m.hex(" ")))
    if 40 not in snaps:
        return
    hx = lambda ms: " ".join(m.hex() for m in ms)
    # box 0: the first offer, the upload, the load
    check("box0: 73 SEND for its OFFER (the card was empty)", len(rytm.answers(0x73, 1)) == 1, hx(rytm.answers(0x73)))
    d = rytm.answers(0x6E, 2)
    check("box0: 6E DONE 0 for the upload", len(d) == 1 and d[0][9] == 0, hx(d) + " 6F: " + hx(rytm.answers(0x6F)))
    l0 = rytm.answers(0x74, 1)
    check("box0: 74 LOADED " + NAME, len(l0) == 1 and bytes(l0[0][9:9 + len(NAME)]) == NAME.encode(), hx(l0))
    own = lambda b, i: b[i] if len(b) > i else None   # (an engine before gap 4 has no box 1 owner column)
    c23 = snaps[23].get("code", {})
    check("t23: one blob loaded, box 0's owner only", len(c23.get("blobs", [])) == 1 and c23["blobs"][0][2] == OWNER and
          own(c23["blobs"][0], 5) == -1, json.dumps(c23))
    # box 1: the same blob, shared
    l1 = a4.answers(0x74, 1)
    check("box1: 74 LOADED at once for the same blob", len(l1) == 1 and bytes(l1[0][9:9 + len(NAME)]) == NAME.encode(), hx(l1))
    check("box1: no 73 SEND, no 75 for its first OFFER", not a4.answers(0x73) and not a4.answers(0x75, 1), hx(a4.answers(0x73) + a4.answers(0x75)))
    c28 = snaps[28].get("code", {})
    bl = c28.get("blobs", [])
    check("t28: one load, owners box 0's 9 and box 1's 137, two slots", len(bl) == 1 and bl[0][2] == OWNER and own(bl[0], 5) == KEY1 and
          bl[0][3] == 2 and c28.get("loaded") == 1, json.dumps(c28))
    for k, dd in ((0, snaps[28].get("dsp", {})), (1, snaps[28].get("dsp", {}).get("slot1", {}))):
        names = [s[2] for s in dd.get("slots", [])]
        check(f"t28: dsp box {k} slot 0 runs {NAME}", NAME in names, json.dumps(dd.get("slots")))
    for b in (rytm, a4):
        pl = b.answers(0x70, 3)
        check(f"{b.name}: 70 PLACED slot 0", len(pl) == 1 and pl[0][9] == 0, hx(pl) + " 71: " + hx(b.answers(0x71, 3)))
    # box 0 lets go; box 1 keeps it
    c33 = snaps[33].get("code", {})
    bl = c33.get("blobs", [])
    check("t33: after box 0's DROP still loaded, owners -1 and 137", len(bl) == 1 and bl[0][2] == -1 and own(bl[0], 5) == KEY1, json.dumps(c33))
    r = rytm.answers(0x71, 4)
    check("box0: PLACE after its DROP refused 9 (unknown)", len(r) == 1 and r[0][9] == 9, hx(r) + " 70: " + hx(rytm.answers(0x70, 4)))
    r = a4.answers(0x75, 5)
    check("box1: another owner's OFFER on box 1 refused 75 12", len(r) == 1 and r[0][8] == 5 and r[0][9] == 12, hx(r))
    check("answers on the asking box's link only", not rytm.answers(0x75, 5) and not a4.answers(0x73) and not a4.answers(0x6E),
          hx(rytm.answers(0x75, 5)))
    c40 = snaps[40].get("code", {})
    check("t40: both let go and freed: unloaded", not c40.get("blobs") and c40.get("unloaded", 0) >= 1, json.dumps(c40))
    uart = open(os.path.join(OUT, "uart.log"), errors="replace").read()
    loads = [l for l in uart.splitlines() if re.search(r"code: %s loaded" % NAME, l)]
    check("UART: exactly one load", len(loads) == 1, " | ".join(l.strip() for l in loads))
    bad = [l for l in uart.splitlines() if re.search(r"panic|assert", l, re.I)]
    check("no panic/assert in the UART log", not bad, bad[0][:200] if bad else "")
    for l in uart.splitlines():
        if "code:" in l: log("uart:", l.strip())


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
