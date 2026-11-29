#!/usr/bin/env python3
"""s8j_gate.py: the QEMU gate of port step S8j (mods' web bundles per box): each box's mod ships its web page and the
browser fetches it over HTTP.

sidecar-emu (main) boots KERNEL on raspi4b with two boxes behind the board hub, each on a companion_stub.py link, on a
fresh FAT32 card: the Rytm at boot (LINK, mod SCOPE, owner 5) and the A4 (A4_LINK, hello id 3, mod KEYS, owner 5: the same
owner byte on both boxes, two owners). Once both are in their slots each companion opens its store session and offers its
bundle (51 26 WEB OFFER); the Pi lacks it (7C WEB SEND), the companion uploads it over BULK kind 2 (both at once: BULK
takes one transfer a Pi, so one box may get 6F 3 busy and open again, as a mod does). Judged:
  - each box: 7C, then BULK 6E DONE 0, then 7B WEB READY, all on its own link, none on the other's;
  - HTTP: /next/mods/scope/ and /next/mods/keys/ give each bundle's index.html, a nested file its bytes; an unknown
    mod, a hidden name and a ".." are 404;
  - /status webmods: slot 0 lists SCOPE, slot 1 KEYS, the card two bundles;
  - /ws: /ws/mods/scope upgrades (101), its sub to status, mods@0 and mods@1 gets mods@0 only (status and mods@1 denied),
    its first mods@0 push names SCOPE, a cmd is refused; /ws/mods/nope is 404; the plain /ws gets both mods@S;
  - the A4 unplugged and plugged again: its HELLO emptied its list; its offer again is listed at once (7B, no 7C: the
    card's fast path), the Rytm's list untouched;
  - the card after QEMU stops: /.sidecar/www-mods/scope/, keys/ and their .bundle files and index.txt;
  - no panic/assert in the UART log.
  tools/emu/s8j_gate.py KERNEL OUTDIR [--emu PATH/TO/sidecar-emu]
Environment: CPUS (taskset list for QEMU), HTTP_PORT (default 18138), WEB_WAIT (default 300).
"""
import argparse, base64, json, os, re, signal, socket, struct, subprocess, sys, tempfile, time, urllib.error, urllib.request

P = argparse.ArgumentParser()
P.add_argument("kernel"); P.add_argument("outdir")
P.add_argument("--emu", default=os.environ.get("SIDECAR_EMU", os.path.expanduser("~/src/sidecar-emu")))
A = P.parse_args()
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "sim"))
import protocol as PR  # noqa: E402

EMU = os.path.join(A.emu, "sidecar")
HTTP = int(os.environ.get("HTTP_PORT", "18138"))
WEB_WAIT = float(os.environ.get("WEB_WAIT", "300"))
os.makedirs(A.outdir, exist_ok=True)
SOCKS = tempfile.mkdtemp(prefix="s8j-")
T0 = time.time()
LOG = open(os.path.join(A.outdir, "run.log"), "w")
fails = []
HDRS = {"Host": "10.0.2.15", "Origin": "http://10.0.2.15"}


def log(*a):
    s = f"{time.time() - T0:7.1f} " + " ".join(str(x) for x in a)
    print(s, flush=True); LOG.write(s + "\n"); LOG.flush()


def check(what, ok, detail=""):
    log(("PASS " if ok else "FAIL ") + what, detail)
    if not ok:
        fails.append(f"{what} {detail}")


SCOPE_FILES = [("index.html", b"<!doctype html><title>scope</title><h1>SCOPE from the Rytm</h1>"),
               ("assets/app.js", b"console.log('scope page');\n" * 40)]   # > 112 bytes: several CHUNKs
KEYS_FILES = [("index.html", b"<!doctype html><title>keys</title><h1>KEYS from the A4</h1>"), ("k.css", b"h1{color:red}")]
first = dict(key="a", env="LINK", hello=0, rytm35=True, project="00000101", name="BEATS", record="RYT",
             web="SCOPE", files=SCOPE_FILES)
second = dict(key="b", env="A4_LINK", hello=3, rytm35=False, project="0000002a", name="PADS", record="A4!",
              web="KEYS", files=KEYS_FILES)
BOXES = [first, second]
for b in BOXES:
    b["sock"] = os.path.join(SOCKS, b["key"] + ".sock"); b["go"] = b["sock"] + ".go"
    b["log"] = os.path.join(A.outdir, f"stub-{b['key']}.log")
    b["bundle"] = PR.web_bundle(b["files"])
    b["file"] = os.path.join(A.outdir, f"{b['web'].lower()}.scwb")
    open(b["file"], "wb").write(b["bundle"])
stubs = {}


def plug(b, blk0):
    f = open(b["log"], "a")
    cmd = [sys.executable, os.path.join(HERE, "companion_stub.py"), "unix:" + b["sock"], "--go", b["go"],
           "--hello", str(b["hello"]), "--project", b["project"], "--name", b["name"], "--record", b["record"],
           "--blk0", str(blk0), "--web", b["web"], "--web-file", b["file"], "--web-owner", "5"] + \
          (["--rytm35"] if b["rytm35"] else [])
    stubs[b["key"]] = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, start_new_session=True)
    log("plug", b["key"], b["env"])


def unplug(b):
    p = stubs.pop(b["key"])
    os.killpg(p.pid, signal.SIGTERM); p.wait(timeout=10)
    log("unplug", b["key"])


def get(path):
    r = urllib.request.Request(f"http://127.0.0.1:{HTTP}{path}", headers=HDRS)
    try:
        with urllib.request.urlopen(r, timeout=10) as f:
            return f.status, f.read()
    except urllib.error.HTTPError as e:
        return e.code, b""


def status():
    c, d = get("/status")
    return json.loads(d) if c == 200 else None


def rx(b):
    return [bytes.fromhex(l.split()[1]) for l in open(b["log"], errors="replace") if l.startswith("RX ")]


def ops(b, since=0):   # the 51 ops the Pi sent this box, in order
    return [m[6] for m in rx(b)[since:] if len(m) > 7 and m[4] == 0x51]


# ---- a minimal WebSocket client (RFC 6455: masked text frames out, unmasked in)
class WS:
    def __init__(self, path):
        self.s = socket.create_connection(("127.0.0.1", HTTP), timeout=10)
        key = base64.b64encode(os.urandom(16)).decode()
        req = (f"GET {path} HTTP/1.1\r\nHost: 10.0.2.15\r\nOrigin: http://10.0.2.15\r\nUpgrade: websocket\r\n"
               f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n")
        self.s.sendall(req.encode())
        self.buf = b""
        while b"\r\n\r\n" not in self.buf:
            d = self.s.recv(4096)
            if not d:
                break
            self.buf += d
        head, _, self.buf = self.buf.partition(b"\r\n\r\n")
        self.code = int(head.split(b" ")[1]) if head.startswith(b"HTTP/1.1 ") else 0

    def send(self, obj):
        d = json.dumps(obj).encode()
        m = os.urandom(4)
        h = bytes([0x81]) + (bytes([0x80 | len(d)]) if len(d) < 126 else bytes([0x80 | 126]) + struct.pack(">H", len(d)))
        self.s.sendall(h + m + bytes(c ^ m[i % 4] for i, c in enumerate(d)))

    def _need(self, n):
        while len(self.buf) < n:
            d = self.s.recv(65536)
            if not d:
                raise EOFError
            self.buf += d
        r, self.buf = self.buf[:n], self.buf[n:]
        return r

    def recv(self):
        b0, b1 = self._need(2)
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack(">H", self._need(2))[0]
        elif n == 127:
            n = struct.unpack(">Q", self._need(8))[0]
        d = self._need(n)
        if b0 & 0x0F == 8:
            raise EOFError
        return json.loads(d) if b0 & 0x0F == 1 else None

    def until(self, pred, secs=10):
        end = time.time() + secs
        self.s.settimeout(2)
        while time.time() < end:
            try:
                m = self.recv()
            except socket.timeout:
                continue
            if m is not None:
                if m.get("type") == "pub":
                    self.send({"type": "ack", "seq": m.get("seq")})
                if pred(m):
                    return m
        return None

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


card = os.path.join(A.outdir, "card.img")
subprocess.run([os.path.join(EMU, "tools", "mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
env = dict(os.environ, CARD=card, UART=os.path.join(A.outdir, "uart.log"), GADGET_PORT="", WATCHDOG="off",
           HTTP_PORT=str(HTTP), LINK="unix:" + first["sock"], A4_LINK="unix:" + second["sock"], DT_LINK="", RYTM2_LINK="")
plug(first, 0)
qemu = subprocess.Popen([os.path.join(EMU, "run-sidecar.sh"), A.kernel, "sdport=0 display=0 bench=0 paircode=0"], env=env,
                        stdout=open(os.path.join(A.outdir, "qemu.out"), "w"), stderr=subprocess.STDOUT, start_new_session=True)
log("qemu started, web on", HTTP)
st = None
end = time.time() + WEB_WAIT
while time.time() < end and qemu.poll() is None:
    try:
        st = status()
        if st:
            break
    except Exception:
        time.sleep(2)
check("/status answers (web up)", st is not None)
check("/status says engine generic", bool(st) and st.get("engine") == "generic", f"(engine {st and st.get('engine')})")
time.sleep(10)
plug(second, 1 << 20)


def both_held():
    end, st = time.time() + 120, None
    while time.time() < end:
        try:
            st = status()
            if st and all(st.get("slots", [{}] * 2)[i].get("box") and st["slots"][i].get("hello") for i in (0, 1)):
                return st
        except Exception:
            pass
        time.sleep(2)
    return st


st = both_held()
log("slots:", st and json.dumps(st.get("slots")))
check("both boxes in their slots (Rytm 0, A4 1)", bool(st) and all(st["slots"][i].get("box") for i in (0, 1)))
for b in BOXES:
    open(b["go"], "w").close()
log("companions go")
time.sleep(30)

# ---- each box: 7C, DONE 0, 7B on its own link
for b, other in ((first, second), (second, first)):
    o = ops(b)
    msgs = [m for m in rx(b) if len(m) > 7 and m[4] == 0x51]
    done = [m for m in msgs if m[6] == 0x6E]
    ready = [m for m in msgs if m[6] == PR.WEB_READY]
    check(f"box {b['key']}: 7C WEB SEND on its own link", PR.WEB_SEND in o, str([hex(x) for x in o]))
    check(f"box {b['key']}: BULK DONE 0", bool(done) and done[-1][9] == 0, done and done[-1].hex())
    check(f"box {b['key']}: 7B WEB READY {b['web']} after DONE", bool(ready) and bytes(ready[-1][9:9 + len(b['web'])]) == b["web"].encode()
          and o.index(0x6E) < o.index(PR.WEB_READY), ready and ready[-1].hex())
    check(f"box {b['key']}: no 7D refused", PR.WEB_REFUSED not in o)
    check(f"box {b['key']}: its owner 5 as sent", bool(ready) and ready[-1][8] == 5)

busy = [b["key"] for b in BOXES if "web open refused" in open(b["log"], errors="replace").read()]
log("BULK busy (one transfer a Pi; the box opens again):", busy or "none")

# ---- HTTP
for b in BOXES:
    d = b["web"].lower()
    for path, body in b["files"]:
        c, got = get(f"/next/mods/{d}/{path}")
        check(f"GET /next/mods/{d}/{path}", c == 200 and got == body, f"({c}, {len(got)} bytes)")
    c, got = get(f"/next/mods/{d}/")
    check(f"GET /next/mods/{d}/ is its index.html", c == 200 and got == b["files"][0][1], f"({c})")
for bad in ("/next/mods/nope/", "/next/mods/scope/.x", "/next/mods/scope/../keys/index.html", "/next/mods/scope.bundle",
            "/next/mods/SCOPE/"):
    c, _ = get(bad)
    check(f"GET {bad} is 404", c == 404, f"({c})")

# ---- /status webmods
st = status()
json.dump(st, open(os.path.join(A.outdir, "status-shipped.json"), "w"), indent=1)
wm = (st or {}).get("webmods", {})
log("webmods:", json.dumps(wm))
bx = wm.get("boxes", [{}, {}])
names = [[m.get("name") for m in bx[i].get("mods", [])] for i in (0, 1)]
check("/status webmods: slot 0 SCOPE, slot 1 KEYS", names == [["SCOPE"], ["KEYS"]], str(names))
check("/status webmods: two bundles on the card", wm.get("card", {}).get("bundles") == 2, json.dumps(wm.get("card")))

# ---- /ws scope
w = WS("/ws/mods/scope")
check("/ws/mods/scope upgrades (101)", w.code == 101, f"({w.code})")
if w.code == 101:
    h = w.until(lambda m: m.get("type") == "hello")
    check("/ws/mods/scope: hello lists mods@0, mods@1", bool(h) and "mods@0" in h["payload"]["topics"], h and json.dumps(h)[:300])
    w.send({"type": "auth", "id": 1, "payload": {"token": "0" * 32}})
    w.until(lambda m: m.get("id") == 1)
    w.send({"type": "sub", "id": 2, "payload": {"topics": ["status", "mods@0", "mods@1", "log"]}})
    r = w.until(lambda m: m.get("id") == 2)
    p = (r or {}).get("payload", {})
    log("scoped sub:", json.dumps(r))
    check("/ws/mods/scope: sub gets mods@0 only", p.get("topics") == ["mods@0"], json.dumps(p))
    check("/ws/mods/scope: status, mods@1, log denied", sorted(p.get("denied", [])) == ["log", "mods@1", "status"], json.dumps(p))
    pub = w.until(lambda m: m.get("type") == "pub" and m.get("topic") == "mods@0")
    check("/ws/mods/scope: mods@0 push names SCOPE", bool(pub) and [x.get("name") for x in pub["payload"].get("mods", [])] == ["SCOPE"],
          pub and json.dumps(pub)[:300])
    w.send({"type": "cmd", "id": 3, "payload": {"c": "clock"}})
    r = w.until(lambda m: m.get("id") == 3)
    check("/ws/mods/scope: cmd refused", bool(r) and r.get("ok") is False, json.dumps(r))
    w.close()
w = WS("/ws/mods/nope")
check("/ws/mods/nope is 404", w.code == 404, f"({w.code})")
w.close()
w = WS("/ws")
if w.code == 101:
    w.until(lambda m: m.get("type") == "hello")
    w.send({"type": "auth", "id": 1, "payload": {"token": "0" * 32}})
    w.until(lambda m: m.get("id") == 1)
    w.send({"type": "sub", "id": 2, "payload": {"topics": ["mods"]}})
    r = w.until(lambda m: m.get("id") == 2)
    check("plain /ws: sub mods gets mods@0 and mods@1", bool(r) and r["payload"].get("topics") == ["mods@0", "mods@1"], json.dumps(r))
    pub = w.until(lambda m: m.get("type") == "pub" and m.get("topic") == "mods@1")
    check("plain /ws: mods@1 names KEYS", bool(pub) and [x.get("name") for x in pub["payload"].get("mods", [])] == ["KEYS"],
          pub and json.dumps(pub)[:300])
else:
    check("plain /ws upgrades", False, f"({w.code})")
w.close()

# ---- the A4 again: its HELLO empties its list; the offer again is the fast path
os.unlink(second["go"])
unplug(second)
time.sleep(15)
n_before = len(rx(second))
plug(second, 2 << 20)
st = both_held()
check("A4 back in slot 1", bool(st) and st["slots"][1].get("box"))
open(second["go"], "w").close()
time.sleep(20)
o = ops(second, n_before)
check("A4 again: 7B READY without 7C (the card's fast path)", PR.WEB_READY in o and PR.WEB_SEND not in o, str([hex(x) for x in o]))
st = status()
json.dump(st, open(os.path.join(A.outdir, "status-again.json"), "w"), indent=1)
names = [[m.get("name") for m in st["webmods"]["boxes"][i].get("mods", [])] for i in (0, 1)] if st else None
check("/status webmods after the A4 came back: SCOPE, KEYS", names == [["SCOPE"], ["KEYS"]], str(names))
c, got = get("/next/mods/keys/k.css")
check("GET /next/mods/keys/k.css still", c == 200 and got == KEYS_FILES[1][1], f"({c})")

# ---- stop, then the card
os.killpg(qemu.pid, signal.SIGTERM)
try:
    qemu.wait(timeout=20)
except subprocess.TimeoutExpired:
    os.killpg(qemu.pid, signal.SIGKILL); qemu.wait()
for b in BOXES:
    if b["key"] in stubs:
        unplug(b)
menv = dict(os.environ, MTOOLS_SKIP_CHECK="1")


def ls(d):
    r = subprocess.run(["mdir", "-a", "-b", "-i", card + "@@1M", "::" + d], capture_output=True, text=True, env=menv)
    return sorted(os.path.basename(x.rstrip("/")) for x in r.stdout.split()) if r.returncode == 0 else None


top = ls("/.sidecar/www-mods")
log("card /.sidecar/www-mods:", top, ls("/.sidecar/www-mods/scope"), ls("/.sidecar/www-mods/scope/assets"), ls("/.sidecar/www-mods/keys"))
check("card: www-mods holds scope/, keys/, their .bundle files, index.txt",
      bool(top) and all(x in top for x in ("scope", "keys", "scope.bundle", "keys.bundle", "index.txt")), str(top))
r = subprocess.run(["mtype", "-i", card + "@@1M", "::/.sidecar/www-mods/scope/assets/app.js"], capture_output=True, env=menv)
check("card: scope/assets/app.js is the bundle's", r.stdout == SCOPE_FILES[1][1], f"({len(r.stdout)} bytes)")
uart = open(os.path.join(A.outdir, "uart.log"), errors="replace").read() if os.path.exists(os.path.join(A.outdir, "uart.log")) else ""
bad = [l for l in uart.splitlines() if re.search(r"panic|assert", l, re.I)]
check("no panic/assert in the UART log", not bad, bad[0][:200] if bad else "")
open(os.path.join(A.outdir, "uart-picked.log"), "w").write(
    "\n".join(l for l in uart.splitlines() if re.search(r"webmods|ws: |device: |slot", l, re.I)) + "\n")
log("RESULT", "PASS" if not fails else "FAIL", f"({len(fails)} failed)")
for f in fails:
    log("  failed:", f)
sys.exit(1 if fails else 0)
