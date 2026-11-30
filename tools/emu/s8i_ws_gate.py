#!/usr/bin/env python3
"""s8i_ws_gate.py: the QEMU gate of port step S8i (/ws and /next per box): two boxes, each with its companion ticking, and
a /ws session that reads both boxes' topics.

sidecar-emu (main) boots KERNEL on raspi4b with two boxes behind the board hub, each on a companion_stub.py link (tools/emu,
the S8a gate's), a fresh FAT32 card holding a small web app in /.sidecar/www-next. --pair names the boxes in attach order:
rytm-a4 (the Rytm at boot, the A4 once the web answers), a4-rytm (the other way round) or rytm-rytm2 (two Rytms by UID).
Judged, each precondition before what depends on it:
  - the web is up and the engine is the generic one;
  - /ws: an upgrade from another site's Origin is refused (403); ours is taken (101), the hello says proto 2, slots 2,
    perBox [box, clock, mods], nothing later, and lists box@0, box@1, clock@0, clock@1, mods@0, mods@1, boxes, log;
  - sub ["boxes", "box", "clock", "log"]: the reply lists every instance (the bare names = both slots);
  - both boxes in their slots (/status), the companions go (each box's own 2C clock);
  - from the pushes: "boxes" holds the first box in slot 0 and the second in slot 1 (with UIDs for two Rytms); box@0 and
    box@1 each carry "box":S and their own slot's box, the same box/uid/folder as /status "boxes"[S]; clock@0 and clock@1
    are both pushed and each one's ticks rise;
  - cmd "clock" with payload.box 1, then 0: answered ok, and the log topic shows "command :box=1:clock (ws)" and
    "command :box=0:clock (ws)"; payload.box 2: a 400;
  - the second box unplugged: "boxes" slot 1 null, box@1 shows no box, clock@0 still rises (the first box kept);
  - /next: GET /next/ gives the card's index.html, /next/app.js its .gz (Content-Encoding gzip), /next/mods/x and
    /next/../x are 404;
  - no panic/assert in the UART log.
  tools/emu/s8i_ws_gate.py KERNEL OUTDIR [--pair rytm-a4|a4-rytm|rytm-rytm2] [--emu PATH/TO/sidecar-emu]
Environment: CPUS (taskset list for QEMU), HTTP_PORT (default 18138), WEB_WAIT (default 300).
"""
import argparse, base64, gzip, json, os, re, select, signal, socket, struct, subprocess, sys, tempfile, threading, time
import urllib.error, urllib.request

P = argparse.ArgumentParser()
P.add_argument("kernel"); P.add_argument("outdir")
P.add_argument("--pair", default="rytm-a4", choices=["rytm-a4", "a4-rytm", "rytm-rytm2"])
P.add_argument("--emu", default=os.environ.get("SIDECAR_EMU", os.path.expanduser("~/src/sidecar-emu")))
A = P.parse_args()
HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.join(A.emu, "sidecar")
HTTP = int(os.environ.get("HTTP_PORT", "18138"))
WEB_WAIT = float(os.environ.get("WEB_WAIT", "300"))
PI = "10.0.2.15"   # the emulated Pi's own address: the Host and Origin the strict same-origin check takes
os.makedirs(A.outdir, exist_ok=True)
SOCKS = tempfile.mkdtemp(prefix="s8i-")
T0 = time.time()
LOG = open(os.path.join(A.outdir, "run.log"), "w")
fails = []
UIDS = ("c0ffee01", "9f003fa2")


def log(*a):
    s = f"{time.time() - T0:7.1f} " + " ".join(str(x) for x in a)
    print(s, flush=True); LOG.write(s + "\n"); LOG.flush()


def check(what, ok, detail=""):
    log(("PASS " if ok else "FAIL ") + what, detail)
    if not ok:
        fails.append(f"{what} {detail}")


RYTM = dict(env="LINK", hello=0, rytm35=True, project="00000101", name="BEATS", record="RYT", box="rytm")
A4 = dict(env="A4_LINK", hello=3, rytm35=False, project="0000002a", name="PADS", record="A4!", box="a4")
RYTM2 = dict(env="RYTM2_LINK", hello=0, rytm35=True, project="00000202", name="TWIN", record="RY2", box="rytm")
first, second = {"rytm-a4": (RYTM, A4), "a4-rytm": (A4, RYTM), "rytm-rytm2": (RYTM, RYTM2)}[A.pair]
first, second = dict(first, key="a"), dict(second, key="b")
BOXES = [first, second]
for b in BOXES:
    b["sock"] = os.path.join(SOCKS, b["key"] + ".sock"); b["go"] = b["sock"] + ".go"
    b["log"] = os.path.join(A.outdir, f"stub-{b['key']}.log")
stubs = {}


def plug(b, blk0):
    f = open(b["log"], "a")
    cmd = [sys.executable, os.path.join(HERE, "companion_stub.py"), "unix:" + b["sock"], "--go", b["go"],
           "--hello", str(b["hello"]), "--project", b["project"], "--name", b["name"], "--record", b["record"],
           "--blk0", str(blk0)] + (["--rytm35"] if b["rytm35"] else [])
    stubs[b["key"]] = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, start_new_session=True)
    log("plug", b["key"], b["box"], b["env"])


def unplug(b):
    p = stubs.pop(b["key"])
    os.killpg(p.pid, signal.SIGTERM); p.wait(timeout=10)
    log("unplug", b["key"])


def low(v):
    return v.lower() if isinstance(v, str) else v   # /status names the boxes "Rytm", "A4"


def http(path, headers=None):
    """(status, headers, body) of a GET"""
    r = urllib.request.Request(f"http://127.0.0.1:{HTTP}{path}", headers=dict({"Host": PI, "Origin": f"http://{PI}"}, **(headers or {})))
    try:
        with urllib.request.urlopen(r, timeout=10) as a:
            return a.status, dict(a.headers), a.read()
    except urllib.error.HTTPError as e:
        return e.code, dict(e.headers), e.read()


def status():
    return json.loads(http("/status")[2])


# ---- a minimal RFC 6455 client (text frames, masked), with every message logged to ws.jsonl
class Ws:
    def __init__(self, origin=f"http://{PI}"):
        self.s = socket.create_connection(("127.0.0.1", HTTP), timeout=10)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f"GET /ws HTTP/1.1\r\nHost: {PI}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\nOrigin: {origin}\r\n\r\n").encode())
        head = b""
        while b"\r\n\r\n" not in head:
            c = self.s.recv(1)
            if not c:
                break
            head += c
        self.head = head.decode(errors="replace")
        self.code = int(self.head.split()[1]) if self.head.startswith("HTTP/") else 0
        self.buf, self.msgs, self.lock, self.dead = b"", [], threading.Lock(), False
        self.f = open(os.path.join(A.outdir, "ws.jsonl"), "a")

    def send(self, obj):
        p = json.dumps(obj).encode()
        m = os.urandom(4)
        h = bytes([0x81]) + (bytes([0x80 | len(p)]) if len(p) < 126 else bytes([0x80 | 126]) + struct.pack(">H", len(p)))
        self.s.sendall(h + m + bytes(c ^ m[i & 3] for i, c in enumerate(p)))
        self.f.write(json.dumps({"t": round(time.time() - T0, 2), "out": obj}) + "\n"); self.f.flush()

    def pong(self, data):
        m = os.urandom(4)
        self.s.sendall(bytes([0x8A, 0x80 | len(data)]) + m + bytes(c ^ m[i & 3] for i, c in enumerate(data)))

    def pump(self, secs):
        """read for secs: every text message into self.msgs (pushes acked, pings answered)"""
        end = time.time() + secs
        while time.time() < end and not self.dead:
            r, _, _ = select.select([self.s], [], [], max(0.0, min(0.2, end - time.time())))
            if r:
                d = self.s.recv(65536)
                if not d:
                    self.dead = True; break
                self.buf += d
            while len(self.buf) >= 2:
                op, n = self.buf[0] & 0x0F, self.buf[1] & 0x7F
                k = 2
                if n == 126:
                    if len(self.buf) < 4: break
                    n, k = struct.unpack(">H", self.buf[2:4])[0], 4
                elif n == 127:
                    if len(self.buf) < 10: break
                    n, k = struct.unpack(">Q", self.buf[2:10])[0], 10
                if len(self.buf) < k + n:
                    break
                p, self.buf = self.buf[k:k + n], self.buf[k + n:]
                if op == 9:
                    self.pong(p)
                elif op == 8:
                    self.dead = True
                elif op == 1:
                    m = json.loads(p)
                    self.f.write(json.dumps({"t": round(time.time() - T0, 2), "in": m}) + "\n"); self.f.flush()
                    self.msgs.append((time.time() - T0, m))
                    if m.get("type") == "pub":
                        self.send({"type": "ack", "seq": m["seq"]})

    def reply(self, id, secs=10):
        end = time.time() + secs
        while time.time() < end:
            for _, m in self.msgs:
                if m.get("type") == "reply" and m.get("id") == id:
                    return m
            self.pump(0.3)
        return None

    def pubs(self, topic, since=0.0):
        return [(t, m) for t, m in self.msgs if m.get("type") == "pub" and m.get("topic") == topic and t >= since]

    def last(self, topic, since=0.0):
        p = self.pubs(topic, since)
        return p[-1][1] if p else None


# ---- the card: a small app in /.sidecar/www-next (index.html plain, app.js as .gz only)
card = os.path.join(A.outdir, "card.img")
subprocess.run([os.path.join(EMU, "tools", "mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
menv = dict(os.environ, MTOOLS_SKIP_CHECK="1")
app = os.path.join(SOCKS, "app"); os.makedirs(app)
INDEX = b"<!doctype html><title>s8i</title><p>S8I-NEXT-INDEX</p>\n"
APPJS = b"console.log('S8I-NEXT-APPJS');\n"
open(os.path.join(app, "index.html"), "wb").write(INDEX)
open(os.path.join(app, "app.js.gz"), "wb").write(gzip.compress(APPJS))
for d in ("::/.sidecar", "::/.sidecar/www-next"):
    subprocess.run(["mmd", "-i", card + "@@1M", d], env=menv, capture_output=True)
for f in ("index.html", "app.js.gz"):
    subprocess.run(["mcopy", "-o", "-i", card + "@@1M", os.path.join(app, f), "::/.sidecar/www-next/" + f], env=menv, check=True)

env = dict(os.environ, CARD=card, UART=os.path.join(A.outdir, "uart.log"), GADGET_PORT="", WATCHDOG="off",
           HTTP_PORT=str(HTTP), LINK="", A4_LINK="", DT_LINK="", RYTM2_LINK="")
for b in BOXES:
    env[b["env"]] = "unix:" + b["sock"]
if A.pair == "rytm-rytm2":
    env.update(RYTM_UID="0x" + UIDS[0], RYTM2_UID="0x" + UIDS[1])
plug(first, 0)
qemu = subprocess.Popen([os.path.join(EMU, "run-sidecar.sh"), A.kernel, "sdport=0 display=0 bench=0 paircode=0"], env=env,
                        stdout=open(os.path.join(A.outdir, "qemu.out"), "w"), stderr=subprocess.STDOUT, start_new_session=True)
log("qemu started, web on", HTTP, "pair", A.pair)
try:
    st = None
    end = time.time() + WEB_WAIT
    while time.time() < end and qemu.poll() is None:
        try:
            st = status(); break
        except Exception:
            time.sleep(2)
    check("/status answers (web up)", st is not None)
    check("/status says engine generic", bool(st) and st.get("engine") == "generic", f"(engine {st and st.get('engine')})")
    if st is None:
        raise SystemExit

    # ---- /ws: the origin check, the hello
    evil = Ws(origin="http://evil.example")
    check("/ws from another site's Origin refused (403)", evil.code == 403, evil.head.splitlines()[0] if evil.head else "(no answer)")
    evil.s.close()
    ws = Ws()
    check("/ws upgrade taken (101)", ws.code == 101, ws.head.splitlines()[0] if ws.head else "(no answer)")
    ws.pump(2)
    hello = next((m for _, m in ws.msgs if m.get("type") == "hello"), None)
    hp = (hello or {}).get("payload", {})
    log("hello:", json.dumps(hp))
    # mods@S per box since S8j (#71): the mods' web bundles, served, so no longer under "later"
    want = ["status", "log", "boxes", "box@0", "box@1", "clock@0", "clock@1", "mods@0", "mods@1"]
    check("hello: proto 2, slots 2, perBox box, clock and mods", hp.get("proto") == 2 and hp.get("slots") == 2
          and hp.get("perBox") == ["box", "clock", "mods"] and hp.get("later") == [], json.dumps({k: hp.get(k) for k in ("proto", "slots", "perBox", "later")}))
    check("hello: every instance listed", hp.get("topics") == want, json.dumps(hp.get("topics")))
    ws.send({"type": "auth", "id": 1, "payload": {"token": "0" * 32}})   # paircode=0: the gate is off, any token
    r = ws.reply(1)
    check("auth answered ok (gate off)", bool(r) and r.get("ok") is True, json.dumps(r))
    ws.send({"type": "sub", "id": 2, "payload": {"topics": ["boxes", "box", "clock", "log"]}})
    r = ws.reply(2)
    check("sub: the bare per-box names give both slots", bool(r) and r.get("ok") and
          r["payload"].get("topics") == ["boxes", "box@0", "box@1", "clock@0", "clock@1", "log"], json.dumps(r))
    ws.pump(5)

    # ---- the second box, both in their slots, the companions' clocks
    plug(second, 1 << 20)
    end, st = time.time() + 120, None
    while time.time() < end:
        ws.pump(2)
        try:
            st = status()
            if all(st.get("slots", [{}] * 2)[i].get("box") and (st["slots"][i].get("hello") or not BOXES[i]["hello"]) for i in (0, 1)):
                break
        except Exception:
            pass
    log("slots:", st and json.dumps(st.get("slots")))
    check("both boxes in their slots (first 0, second 1)", bool(st) and all(st["slots"][i].get("box") for i in (0, 1)))
    for b in BOXES:
        open(b["go"], "w").close()
    log("companions go")
    t_go = time.time() - T0
    ws.pump(25)
    st = status()
    json.dump(st, open(os.path.join(A.outdir, "status-both.json"), "w"), indent=1)
    sb = st.get("boxes") or [{}, {}]

    bl = ws.last("boxes")
    sl = (bl or {}).get("payload", {}).get("slots") or [None, None]
    log("boxes topic:", json.dumps(sl))
    check("boxes: slot 0 the first box, slot 1 the second",
          bool(sl[0]) and bool(sl[1]) and low(sl[0].get("box")) == first["box"] and low(sl[1].get("box")) == second["box"], json.dumps(sl))
    if A.pair == "rytm-rytm2":
        check("boxes: the two Rytms by UID", bool(sl[0]) and bool(sl[1]) and [sl[0].get("uid"), sl[1].get("uid")] == list(UIDS),
              json.dumps([s and s.get("uid") for s in sl]))
    for k, b in enumerate(BOXES):
        m = ws.last(f"box@{k}")
        p = (m or {}).get("payload", {})
        check(f"box@{k}: pushed with \"box\":{k}, its own slot's box ({b['box']})",
              bool(m) and m.get("box") == k and p.get("slot") == k and low(p.get("box")) == b["box"], json.dumps(m)[:300])
        same = all(p.get(f) == sb[k].get(f) for f in ("slot", "box", "uid", "folder", "name"))
        check(f"box@{k}: the same box, uid, folder and name as /status boxes[{k}]", same,
              json.dumps({f: [p.get(f), sb[k].get(f)] for f in ("box", "uid", "folder")}))
        c = ws.pubs(f"clock@{k}", t_go)
        ticks = [x[1]["payload"].get("ticks", 0) for x in c]
        check(f"clock@{k}: pushed with \"box\":{k} and its ticks rise", len(c) >= 3 and all(x[1].get("box") == k for x in c)
              and ticks[-1] > ticks[0], f"({len(c)} pushes, ticks {ticks[:1]}..{ticks[-1:]})")
    check("box@0 and box@1 are not the same payload", json.dumps((ws.last("box@0") or {}).get("payload")) !=
          json.dumps((ws.last("box@1") or {}).get("payload")))

    # ---- commands per box
    t_cmd = time.time() - T0
    ws.send({"type": "cmd", "id": 10, "payload": {"c": "clock", "box": 1}})
    r1 = ws.reply(10)
    ws.send({"type": "cmd", "id": 11, "payload": {"c": "clock", "box": 0}})
    r0 = ws.reply(11)
    ws.send({"type": "cmd", "id": 12, "payload": {"c": "clock", "box": 2}})
    r2 = ws.reply(12)
    check("cmd box 1 and box 0 answered ok", bool(r1) and r1.get("ok") is True and bool(r0) and r0.get("ok") is True,
          json.dumps([r1, r0]))
    check("cmd box 2: a 400", bool(r2) and r2.get("ok") is False and r2.get("error", {}).get("code") == 400, json.dumps(r2))
    ws.pump(3)
    text = "".join(m["payload"].get("text", "") for _, m in ws.pubs("log", t_cmd))
    check("log topic: command :box=1:clock (ws)", "command :box=1:clock (ws)" in text)
    check("log topic: command :box=0:clock (ws)", "command :box=0:clock (ws)" in text)

    # ---- the second box leaves
    c0 = ws.last("clock@0")
    t0 = c0["payload"]["ticks"] if c0 else 0
    unplug(second)
    t_un = time.time() - T0
    ws.pump(20)
    sl = ((ws.last("boxes", t_un) or ws.last("boxes")) or {}).get("payload", {}).get("slots") or [None, None]
    check("second box left: boxes slot 1 null, slot 0 kept", sl[1] is None and bool(sl[0]) and low(sl[0].get("box")) == first["box"], json.dumps(sl))
    m = ws.last("box@1", t_un)
    check("second box left: box@1 pushed with no box", bool(m) and m["payload"].get("box") is None, json.dumps(m)[:300])
    c0 = ws.last("clock@0")
    check("first box kept: clock@0 still rises", bool(c0) and c0["payload"]["ticks"] > t0 + 50, f"({t0} -> {c0 and c0['payload']['ticks']})")
    check("/ws still open", not ws.dead)
    json.dump(status(), open(os.path.join(A.outdir, "status-end.json"), "w"), indent=1)

    # ---- /next from the card
    s, h, body = http("/next/")
    check("/next/ gives the card's index.html", s == 200 and body == INDEX and h.get("Content-Type", "").startswith("text/html"),
          f"({s} {h.get('Content-Type')} {body[:60]!r})")
    s, h, body = http("/next/app.js")
    check("/next/app.js gives the .gz (Content-Encoding gzip)", s == 200 and h.get("Content-Encoding") == "gzip"
          and gzip.decompress(body) == APPJS, f"({s} {h.get('Content-Encoding')})")
    s1, _, _ = http("/next/mods/x/index.html")
    s2, _, _ = http("/next/.hidden")
    check("/next/mods/... and a hidden name are 404", s1 == 404 and s2 == 404, f"({s1}, {s2})")
    ws.s.close()
    time.sleep(2)
    st = status()
    check("/status web.ws: 0 open after close, 1 refused upgrade", st.get("web", {}).get("ws", {}).get("open") == 0
          and st["web"]["ws"].get("refused") == 1, json.dumps(st.get("web", {}).get("ws")))
finally:
    os.killpg(qemu.pid, signal.SIGTERM)
    try:
        qemu.wait(timeout=20)
    except subprocess.TimeoutExpired:
        os.killpg(qemu.pid, signal.SIGKILL); qemu.wait()
    for b in BOXES:
        if b["key"] in stubs:
            unplug(b)
uart = open(os.path.join(A.outdir, "uart.log"), errors="replace").read() if os.path.exists(os.path.join(A.outdir, "uart.log")) else ""
bad = [l for l in uart.splitlines() if re.search(r"panic|assert", l, re.I)]
check("no panic/assert in the UART log", not bad, bad[0][:200] if bad else "")
open(os.path.join(A.outdir, "uart-picked.log"), "w").write(
    "\n".join(l for l in uart.splitlines() if re.search(r"ws:|command :|device: |slot", l, re.I)) + "\n")
log("RESULT", "PASS" if not fails else "FAIL", f"({len(fails)} failed)")
for f in fails:
    log("  failed:", f)
sys.exit(1 if fails else 0)
