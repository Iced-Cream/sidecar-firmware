#!/usr/bin/env python3
"""s8_bridge_gate.py: the QEMU gate of the MIDI bridge's box switch (S8, Q4; docs/pi-engine.md "Rytm MIDI bridge", "Which
box"): two boxes, each on a companion_stub.py link, and a bridge client on TCP 7330 through the emulator's hostfwd.

sidecar-emu with run-sidecar.sh's BRIDGE_PORT (the host port forwarded to the guest's 7330) boots KERNEL on raspi4b with
two boxes behind the board hub, a fresh FAT32 card and a fixed pairing code (the bridge refuses to turn on with
paircode=0). The gate pairs (POST /pair), turns the bridge on (POST /midibridge/set on=1), reads its token (GET
/midibridge) and answers the challenge as tools/rytm_bridge.py does. Each box is driven through its stub's --cmd file:
a box -> client marker is F0 7D 47 <box> <n> F7, a client -> box marker F0 7D 42 <n> F7 (the stub logs every SysEx the Pi
sends it). --pair names the boxes in attach order: rytm-a4, a4-rytm or rytm-rytm2 (two Rytms: picked by UID and rytm2).
Judged, each precondition before what depends on it:
  - the web is up, the engine is the generic one; paired; the bridge on (state waiting), both boxes in their slots;
  - a client with no box= (the pick auto): OK, /status midibridge connected and slot 0; the first box's marker reaches the
    client, the second's does not; the client's marker reaches the first box only;
  - POST /midibridge/set box=<the second box>: /status box, slot 1, named true, switching false; the second box's marker
    reaches the client, the first's does not; the client's marker reaches the second box only;
  - a new client with box=<the first box> on its hello line: OK, slot 0, its marker reaches the first box only;
  - a client with box=zzz on its hello line: answered ERR box=, the pick kept (slot 0);
  - the second box picked, then unplugged: the bridge stays on the first box (slot 0, named false) and a client's marker
    reaches it; plugged back: the bridge goes back to it (slot 1, named true) and a marker reaches it;
  - no panic/assert in the UART log.
  tools/emu/s8_bridge_gate.py KERNEL OUTDIR [--pair rytm-a4|a4-rytm|rytm-rytm2] [--emu PATH/TO/sidecar-emu]
Environment: CPUS (taskset list for QEMU), HTTP_PORT (default 18158), BRIDGE_PORT (default 17330), WEB_WAIT (default 300).
"""
import argparse, hashlib, hmac, json, os, re, select, signal, socket, subprocess, sys, tempfile, threading, time
import urllib.error, urllib.parse, urllib.request

P = argparse.ArgumentParser()
P.add_argument("kernel"); P.add_argument("outdir")
P.add_argument("--pair", default="rytm-a4", choices=["rytm-a4", "a4-rytm", "rytm-rytm2"])
P.add_argument("--emu", default=os.environ.get("SIDECAR_EMU", os.path.expanduser("~/src/sidecar-emu")))
A = P.parse_args()
HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.join(A.emu, "sidecar")
HTTP = int(os.environ.get("HTTP_PORT", "18158"))
BRIDGE = int(os.environ.get("BRIDGE_PORT", "17330"))
WEB_WAIT = float(os.environ.get("WEB_WAIT", "300"))
PI = "10.0.2.15"
PAIRCODE = "12345678"
os.makedirs(A.outdir, exist_ok=True)
SOCKS = tempfile.mkdtemp(prefix="s8br-")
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


if not os.access(os.path.join(EMU, "run-sidecar.sh"), os.X_OK) or "BRIDGE_PORT" not in open(os.path.join(EMU, "run-sidecar.sh")).read():
    sys.exit("this sidecar-emu's run-sidecar.sh has no BRIDGE_PORT (the 7330 hostfwd)")

RYTM = dict(env="LINK", hello=0, project="00000101", name="BEATS", record="RYT", box="rytm", word="rytm")
A4 = dict(env="A4_LINK", hello=3, project="0000002a", name="PADS", record="A4!", box="a4", word="a4")
RYTM2 = dict(env="RYTM2_LINK", hello=0, project="00000202", name="TWIN", record="RY2", box="rytm", word="rytm2")
first, second = {"rytm-a4": (RYTM, A4), "a4-rytm": (A4, RYTM), "rytm-rytm2": (RYTM, RYTM2)}[A.pair]
first, second = dict(first, key="a", n=0), dict(second, key="b", n=1)
# the picks: POST (the second box), the hello line (the first box), before the unplug (the second box)
if A.pair == "rytm-rytm2":
    PICK_POST, PICK_HELLO, PICK_AWAY = UIDS[1], UIDS[0][-4:], "rytm2"
else:
    PICK_POST, PICK_HELLO, PICK_AWAY = second["word"], first["word"], second["word"]
BOXES = [first, second]
for b in BOXES:
    b["sock"] = os.path.join(SOCKS, b["key"] + ".sock"); b["go"] = b["sock"] + ".go"; b["cmd"] = b["sock"] + ".cmd"
    b["log"] = os.path.join(A.outdir, f"stub-{b['key']}.log")
    open(b["cmd"], "w").close()
stubs = {}
TOKEN = ""


def plug(b, blk0):
    f = open(b["log"], "a")
    cmd = [sys.executable, os.path.join(HERE, "companion_stub.py"), "unix:" + b["sock"], "--go", b["go"], "--cmd", b["cmd"],
           "--hello", str(b["hello"]), "--project", b["project"], "--name", b["name"], "--record", b["record"],
           "--blk0", str(blk0)] + (["--rytm35"] if b["box"] == "rytm" else [])
    stubs[b["key"]] = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, start_new_session=True)
    log("plug", b["key"], b["box"], b["env"])


def unplug(b):
    p = stubs.pop(b["key"])
    os.killpg(p.pid, signal.SIGTERM); p.wait(timeout=10)
    log("unplug", b["key"])


def box_says(b, m):
    with open(b["cmd"], "a") as f:
        f.write(m.hex() + "\n")


def got(b, m):
    """box b's stub was sent m (its log's RX lines)"""
    h = m.hex()
    return os.path.exists(b["log"]) and any(l.strip() == "RX " + h for l in open(b["log"]))


def http(path, data=None):
    h = {"Host": PI, "Origin": f"http://{PI}"}
    if TOKEN:
        h["X-Sidecar-Auth"] = TOKEN
    r = urllib.request.Request(f"http://127.0.0.1:{HTTP}{path}", data=data.encode() if data is not None else None, headers=h)
    try:
        with urllib.request.urlopen(r, timeout=10) as a:
            return a.status, a.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def status():
    return json.loads(http("/status")[1])


def mb():
    return status().get("midibridge") or {}


def wait_for(fn, secs, step=0.5):
    end = time.time() + secs
    while time.time() < end:
        r = fn()
        if r:
            return r
        time.sleep(step)
    return fn()


class Client:
    """a bridge client: the challenge answered (optionally with box=...), then raw MIDI both ways"""
    def __init__(self, token, opts=""):
        self.s = socket.create_connection(("127.0.0.1", BRIDGE), timeout=10)
        self.buf, self.dead, self.answer = b"", False, ""
        greet = self._line()
        parts = greet.split()
        self.greet = greet
        if len(parts) != 3 or parts[0] != "SIDECAR-MIDIBRIDGE":
            self.answer = "(no greeting: " + greet + ")"; return
        mac = hmac.new(token.encode(), parts[2].encode(), hashlib.sha256).hexdigest()
        self.s.sendall(("BRIDGE " + mac + (" " + opts if opts else "") + "\n").encode())
        self.answer = self._line()
        if self.answer.startswith("OK"):
            threading.Thread(target=self._pump, daemon=True).start()

    def _line(self):
        while b"\n" not in self.buf:
            try:
                d = self.s.recv(4096)
            except OSError:
                d = b""
            if not d:
                break
            self.buf += d
        line, _, self.buf = self.buf.partition(b"\n")
        return line.decode(errors="replace").strip()

    def _pump(self):
        while not self.dead:
            try:
                r, _, _ = select.select([self.s], [], [], 0.2)
                if r:
                    d = self.s.recv(65536)
                    if not d:
                        self.dead = True; break
                    self.buf += d
            except OSError:
                self.dead = True

    def send(self, m):
        self.s.sendall(m)

    def saw(self, m):
        return m in self.buf

    def close(self):
        self.dead = True
        try:
            self.s.close()
        except OSError:
            pass


N = [0]


def marker_out():
    N[0] += 1
    return bytes([0xF0, 0x7D, 0x42, N[0] & 0x7F, 0xF7])


def marker_in(b):
    N[0] += 1
    return bytes([0xF0, 0x7D, 0x47, b["n"], N[0] & 0x7F, 0xF7])


def served(c, b, what):
    """box b is the one served: its marker reaches the client, the other box's does not; the client's reaches b only"""
    o = second if b is first else first
    mi, mo = marker_in(b), marker_in(o)
    box_says(b, mi); box_says(o, mo)
    seen = wait_for(lambda: c.saw(mi), 8)
    time.sleep(1)
    check(f"{what}: {b['key']} ({b['box']})'s marker reaches the client, {o['key']}'s does not", seen and not c.saw(mo),
          f"({seen}, {c.saw(mo)})")
    m = marker_out()
    c.send(m)
    ok = wait_for(lambda: got(b, m), 8)
    time.sleep(1)
    check(f"{what}: the client's marker reaches {b['key']} only", ok and not got(o, m), f"({ok}, {got(o, m)})")


card = os.path.join(A.outdir, "card.img")
subprocess.run([os.path.join(EMU, "tools", "mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
env = dict(os.environ, CARD=card, UART=os.path.join(A.outdir, "uart.log"), GADGET_PORT="", WATCHDOG="off",
           HTTP_PORT=str(HTTP), BRIDGE_PORT=str(BRIDGE), LINK="", A4_LINK="", DT_LINK="", RYTM2_LINK="")
for b in BOXES:
    env[b["env"]] = "unix:" + b["sock"]
if A.pair == "rytm-rytm2":
    env.update(RYTM_UID="0x" + UIDS[0], RYTM2_UID="0x" + UIDS[1])
plug(first, 0)
qemu = subprocess.Popen([os.path.join(EMU, "run-sidecar.sh"), A.kernel, f"sdport=0 display=0 bench=0 paircode={PAIRCODE}"],
                        env=env, stdout=open(os.path.join(A.outdir, "qemu.out"), "w"), stderr=subprocess.STDOUT,
                        start_new_session=True)
log("qemu started, web on", HTTP, "bridge on", BRIDGE, "pair", A.pair)
clients = []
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
    s, body = http("/pair", data=urllib.parse.urlencode({"code": PAIRCODE, "name": "bridge-gate", "remember": "0"}))
    j = json.loads(body) if s == 200 else {}
    TOKEN = j.get("token", "")
    check("POST /pair with the fixed code: a session token", bool(TOKEN), f"({s})")
    s, body = http("/midibridge/set", data="on=1")
    log("POST /midibridge/set on=1:", s, body[:200])
    s, body = http("/midibridge")
    bj = json.loads(body) if s == 200 else {}
    btok = bj.get("token", "")
    check("the bridge on, GET /midibridge gives its token", bool(btok) and bj.get("on") is True, f"({s} on {bj.get('on')})")
    plug(second, 1 << 20)

    def both_in():
        try:
            x = status()
            return x if all(x.get("slots", [{}] * 2)[i].get("box") and (x["slots"][i].get("hello") or not BOXES[i]["hello"])
                            for i in (0, 1)) else None
        except Exception:
            return None
    st = wait_for(both_in, 120, 2)
    check("both boxes in their slots (first 0, second 1)", bool(st))
    if not st:
        raise SystemExit
    for b in BOXES:
        open(b["go"], "w").close()
    time.sleep(5)
    m = mb()
    log("midibridge:", json.dumps(m))
    check("/status midibridge: on, waiting, slot 0", m.get("on") is True and m.get("state") == "waiting" and m.get("slot") == 0,
          json.dumps(m))

    # ---- a client with no box= option: the first box (auto)
    c = Client(btok); clients.append(c)
    check("client (no box=): OK", c.answer.startswith("OK"), f"({c.answer})")
    m = wait_for(lambda: (lambda x: x if x.get("state") == "connected" else None)(mb()), 10) or mb()
    check("/status midibridge: connected, slot 0", m.get("state") == "connected" and m.get("slot") == 0, json.dumps(m))
    served(c, first, "auto")

    # ---- the page's pick: the second box
    s, body = http("/midibridge/set", data="box=" + PICK_POST)
    check(f"POST /midibridge/set box={PICK_POST}: 200", s == 200, f"({s} {body[:120]})")
    m = wait_for(lambda: (lambda x: x if x.get("slot") == 1 and not x.get("switching") else None)(mb()), 10) or mb()
    check(f"/status midibridge: box {PICK_POST}, slot 1, named true, switching false",
          m.get("box") == PICK_POST and m.get("slot") == 1 and m.get("named") is True and m.get("switching") is False, json.dumps(m))
    check("/status boxes[1].midibridge true, boxes[0] false",
          (status().get("boxes") or [{}, {}])[1].get("midibridge") is True and (status().get("boxes") or [{}, {}])[0].get("midibridge") is False)
    served(c, second, f"box={PICK_POST}")
    c.close()

    # ---- the client's own pick on its hello line: the first box
    time.sleep(1)
    c = Client(btok, "box=" + PICK_HELLO); clients.append(c)
    check(f"client (box={PICK_HELLO} on its hello line): OK", c.answer.startswith("OK"), f"({c.answer})")
    m = wait_for(lambda: (lambda x: x if x.get("slot") == 0 and x.get("state") == "connected" and not x.get("switching") else None)(mb()), 10) or mb()
    check(f"/status midibridge: box {PICK_HELLO}, slot 0, named true", m.get("box") == PICK_HELLO and m.get("slot") == 0
          and m.get("named") is True, json.dumps(m))
    served(c, first, f"hello box={PICK_HELLO}")
    c.close()

    # ---- a bad pick on the hello line
    time.sleep(1)
    c = Client(btok, "box=zzz"); clients.append(c)
    check("client (box=zzz): answered ERR box=", c.answer.startswith("ERR box="), f"({c.answer})")
    c.close()
    time.sleep(1)
    m = mb()
    check("the pick kept (slot 0)", m.get("slot") == 0 and m.get("box") == PICK_HELLO, json.dumps(m))

    # ---- the picked box away and back
    s, _ = http("/midibridge/set", data="box=" + PICK_AWAY)
    m = wait_for(lambda: (lambda x: x if x.get("slot") == 1 and not x.get("switching") else None)(mb()), 10) or mb()
    check(f"box={PICK_AWAY}: slot 1", s == 200 and m.get("slot") == 1, json.dumps(m))
    unplug(second)
    m = wait_for(lambda: (lambda x: x if x.get("slot") == 0 and not x.get("switching") else None)(mb()), 30) or mb()
    check("the picked box away: the bridge on the first box (slot 0, named false)", m.get("slot") == 0 and m.get("named") is False
          and m.get("box") == PICK_AWAY, json.dumps(m))
    c = Client(btok); clients.append(c)
    check("client while it is away: OK", c.answer.startswith("OK"), f"({c.answer})")
    mo = marker_out()
    c.send(mo)
    check("the client's marker reaches the first box", bool(wait_for(lambda: got(first, mo), 8)))
    os.unlink(second["go"])
    plug(second, 1 << 20)
    open(second["go"], "w").close()
    m = wait_for(lambda: (lambda x: x if x.get("slot") == 1 and not x.get("switching") else None)(mb()), 90, 2) or mb()
    check("the picked box back: the bridge on it again (slot 1, named true)", m.get("slot") == 1 and m.get("named") is True, json.dumps(m))
    time.sleep(2)
    served(c, second, "back")
    c.close()
    json.dump(status(), open(os.path.join(A.outdir, "status-end.json"), "w"), indent=1)
finally:
    for c in clients:
        c.close()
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
    "\n".join(l for l in uart.splitlines() if re.search(r"midibridge|bridge|device: |slot", l, re.I)) + "\n")
log("RESULT", "PASS" if not fails else "FAIL", f"({len(fails)} failed)")
for f in fails:
    log("  failed:", f)
sys.exit(1 if fails else 0)
