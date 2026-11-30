#!/usr/bin/env python3
"""s9c_noteroute_gate.py: the QEMU gate of run C's open finding (S9C, 2026-11-30): a box's note route made in a port-up
must survive the screen hello that box sends after it.

On the unit (run C, generic-two-box 5e6c80a; A4 slot 0, Rytm slot 1) the Rytm's s9ctest opened its route after obreenum=1
(/status noteroute boxes[1].opened 3 -> 4) and the route was closed at once (open 0). The Rytm companion's port-up sends
its store HELLO (51 00) at once and its screen's hello (35) HELLO_TICKS later (companion/screen.c, about 0.5 s; the Pi
logged "rui: hello" 0.57 s after the attach): the store HELLO's answer opened the session, s9ctest sent 51 28 NOTES, then
the 35 reached core/generic, which closed the box's routes (noteroute::reset on a 35). The A4 sent no screen hello in its
re-enumeration, so its route stayed; an A4's 36 becomes its screen's 35 (core/device translate) and would close it too.

sidecar-emu (main) boots KERNEL on raspi4b with two boxes behind the board hub, each on a companion_stub.py link driven
only through its --cmd file (no GO script). --pair names them in attach order (a4-rytm is run C's bench order). For each
box, in each round, the gate sends what its companion sends in a port-up, in the unit's order, each step after the one
before it is proved:
  1 store HELLO (51 00 <project>), proved by its 51 40 answer on the box's own link;
  2 51 28 NOTES (src 10 = the box's USB-C port, any channel, processor slot 0), proved by 51 68 NOTED and /status
    noteroute boxes[S].open 1;
  3 the screen hello: 35 from a Rytm, 36 from an A4 (caps 0x13), proved by /status generic.hellos +1;
  then /status noteroute boxes[S].open must still be 1 (the check run C failed).
Round 1 is the first port-up of both boxes; round 2 unplugs the second box's stub and plugs it back (it leaves its slot and
comes back, as obreenum's re-enumeration does: /status shows its routes closed while it was gone), then the same steps.
Run both pairs: a4-rytm re-plugs the Rytm (run C), rytm-a4 the A4.
The control at the end: a store HELLO after NOTES still closes the box's routes (a new store session; companion design).
  tools/emu/s9c_noteroute_gate.py KERNEL OUTDIR [--pair a4-rytm|rytm-a4] [--emu PATH/TO/sidecar-emu]
Environment: CPUS (taskset list for QEMU), HTTP_PORT (default 18158), WEB_WAIT (default 300).
"""
import argparse, json, os, re, signal, subprocess, sys, tempfile, time, urllib.request

P = argparse.ArgumentParser()
P.add_argument("kernel"); P.add_argument("outdir")
P.add_argument("--pair", default="a4-rytm", choices=["a4-rytm", "rytm-a4"])
P.add_argument("--emu", default=os.environ.get("SIDECAR_EMU", os.path.expanduser("~/src/sidecar-emu")))
A = P.parse_args()
HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.join(A.emu, "sidecar")
HTTP = int(os.environ.get("HTTP_PORT", "18158"))
WEB_WAIT = float(os.environ.get("WEB_WAIT", "300"))
os.makedirs(A.outdir, exist_ok=True)
SOCKS = tempfile.mkdtemp(prefix="s9cnr-")
T0 = time.time()
LOG = open(os.path.join(A.outdir, "run.log"), "w")
fails = []
HDR = "f07d5254"


def log(*a):
    s = f"{time.time() - T0:7.1f} " + " ".join(str(x) for x in a)
    print(s, flush=True); LOG.write(s + "\n"); LOG.flush()


def check(what, ok, detail=""):
    log(("PASS " if ok else "FAIL ") + what, detail)
    if not ok:
        fails.append(f"{what} {detail}")
    return ok


RYTM = dict(env="LINK", hello=0, project="00000101", name="BEATS", record="RYT", box="rytm", owner=9)
A4 = dict(env="A4_LINK", hello=3, project="0000002a", name="PADS", record="A4!", box="a4", owner=9)
first, second = {"a4-rytm": (A4, RYTM), "rytm-a4": (RYTM, A4)}[A.pair]
first, second = dict(first, key="a", slot=0), dict(second, key="b", slot=1)
BOXES = [first, second]
for b in BOXES:
    b["sock"] = os.path.join(SOCKS, b["key"] + ".sock"); b["go"] = b["sock"] + ".go-never"; b["cmd"] = b["sock"] + ".cmd"
    b["log"] = os.path.join(A.outdir, f"stub-{b['key']}-{b['box']}.log")
    open(b["cmd"], "w").close()
stubs = {}
SEQ = [10]


def plug(b, blk0):
    f = open(b["log"], "a")
    cmd = [sys.executable, os.path.join(HERE, "companion_stub.py"), "unix:" + b["sock"], "--go", b["go"], "--cmd", b["cmd"],
           "--hello", str(b["hello"]), "--project", b["project"], "--name", b["name"], "--record", b["record"],
           "--blk0", str(blk0)]
    stubs[b["key"]] = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, start_new_session=True)
    log("plug", b["key"], b["box"], b["env"])


def unplug(b):
    p = stubs.pop(b["key"])
    os.killpg(p.pid, signal.SIGTERM); p.wait(timeout=10)
    log("unplug", b["key"], b["box"])


def send(b, *body):
    m = bytes([0xF0, 0x7D, 0x52, 0x54] + [x for y in body for x in (y if isinstance(y, list) else [y])] + [0xF7])
    with open(b["cmd"], "a") as f:
        f.write(m.hex() + "\n")
    log("box", b["key"], b["box"], "sends", m.hex())


def mark(b):
    return sum(1 for _ in open(b["log"], errors="replace")) if os.path.exists(b["log"]) else 0


def rx(b, since=0):
    out = []
    if os.path.exists(b["log"]):
        for i, l in enumerate(open(b["log"], errors="replace")):
            if i >= since and l.startswith("RX "):
                out.append(l[3:].strip())
    return out


def wait_for(fn, secs, step=0.5):
    end = time.time() + secs
    while time.time() < end:
        r = fn()
        if r:
            return r
        time.sleep(step)
    return None


def status():
    r = urllib.request.Request(f"http://127.0.0.1:{HTTP}/status", headers={"Host": "10.0.2.15", "Origin": "http://10.0.2.15"})
    return json.loads(urllib.request.urlopen(r, timeout=5).read())


def nr(st, slot):
    return ((st.get("noteroute") or {}).get("boxes") or [{}, {}])[slot]


def hellos(st):
    return (st.get("generic") or {}).get("hellos", 0)


def p5(p):
    return [p >> 28 & 0x0F, p >> 21 & 0x7F, p >> 14 & 0x7F, p >> 7 & 0x7F, p & 0x7F]


def in_slot(b):
    def f():
        try:
            s = status()
            sl = s.get("slots", [{}] * 2)[b["slot"]]
            return s if sl.get("box") and (sl.get("hello") or not b["hello"]) else None
        except Exception:
            return None
    return f


def port_up(b, rnd):
    """what b's companion sends in a port-up, in the unit's order, each step proved before the next"""
    tag = f"round {rnd}: {b['key']} ({b['box']}, slot {b['slot']})"
    m0 = mark(b)
    send(b, 0x51, 1, 0x00, p5(int(b["project"], 16)))   # store HELLO
    ok = wait_for(lambda: [m for m in rx(b, m0) if m.startswith(HDR + "510140")], 15)
    if not check(f"{tag}: store HELLO answered (51 40) on its own link", bool(ok)):
        return
    st = status()
    if not check(f"{tag}: the store HELLO left no route open", nr(st, b["slot"]).get("open") == 0, json.dumps(nr(st, b["slot"]))):
        return
    m1, SEQ[0] = mark(b), SEQ[0] + 1
    send(b, 0x51, 1, 0x28, SEQ[0], b["owner"], 0x10, 0x7F, 0)   # NOTES src 10 (its USB-C port), any channel, slot 0
    ok = wait_for(lambda: [m for m in rx(b, m1) if m.startswith(HDR + "510168" + "%02x%02x" % (SEQ[0], b["owner"]))], 15)
    if not check(f"{tag}: 68 NOTED on its own link", bool(ok), str(rx(b, m1)[-3:])):
        return
    st = status()
    if not check(f"{tag}: /status noteroute open 1 after NOTES", nr(st, b["slot"]).get("open") == 1, json.dumps(nr(st, b["slot"]))):
        return
    h0 = hellos(st)
    send(b, 0x35 if b["box"] == "rytm" else 0x36, 1, 0, 100, 0x13)   # its screen's hello, as the companion sends it later
    st = wait_for(lambda: (lambda s: s if hellos(s) > h0 else None)(status()), 10)
    if not check(f"{tag}: its screen hello reached core/generic (generic.hellos +1)", bool(st), f"(was {h0})"):
        return
    time.sleep(2)
    st = status()
    json.dump(st, open(os.path.join(A.outdir, f"status-r{rnd}-{b['key']}.json"), "w"), indent=1)
    check(f"{tag}: the route made in this port-up is still open after the screen hello (run C's check)",
          nr(st, b["slot"]).get("open") == 1, json.dumps(nr(st, b["slot"])))


card = os.path.join(A.outdir, "card.img")
subprocess.run([os.path.join(EMU, "tools", "mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
env = dict(os.environ, CARD=card, UART=os.path.join(A.outdir, "uart.log"), GADGET_PORT="", WATCHDOG="off",
           HTTP_PORT=str(HTTP), LINK="", A4_LINK="", DT_LINK="", RYTM2_LINK="")
for b in BOXES:
    env[b["env"]] = "unix:" + b["sock"]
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
    if not st:
        raise SystemExit
    check("/status says engine generic", st.get("engine") == "generic", f"(engine {st.get('engine')})")
    check("/status says the kernel's commit", bool(st.get("commit")), f"(commit {st.get('commit')} dirty {st.get('dirty')})")
    log("commit", st.get("commit"), "dirty", st.get("dirty"))
    check(f"first box ({first['box']}) in slot 0", bool(wait_for(in_slot(first), 120, 2)))
    plug(second, 1 << 20)
    st = wait_for(in_slot(second), 120, 2)
    if not check(f"second box ({second['box']}) in slot 1", bool(st)):
        raise SystemExit
    log("slots:", json.dumps(st.get("slots")))

    # ---- round 1: the first port-up of each box
    for b in BOXES:
        port_up(b, 1)

    # ---- round 2: the second box leaves its slot and comes back (the re-enumeration: run C's Rytm was the second box),
    # then its port-up again. (The first box is not unplugged: in this emulator, unplugging the box attached at boot
    # stopped the kernel on Circle's usbmidi.cpp(126) assertion m_pPacketHandler == 0, a separate finding.)
    for b in (second,):
        unplug(b)
        gone = wait_for(lambda: (lambda s: s if not s.get("slots", [{}] * 2)[b["slot"]].get("box") else None)(status()), 30, 1)
        check(f"round 2: {b['key']} ({b['box']}) left slot {b['slot']}", bool(gone))
        if gone:
            check(f"round 2: {b['key']} ({b['box']}): its routes closed while it was gone", nr(gone, b["slot"]).get("open") == 0,
                  json.dumps(nr(gone, b["slot"])))
        plug(b, (1 << 20) * b["slot"] + 4096)
        if check(f"round 2: {b['key']} ({b['box']}) back in slot {b['slot']}", bool(wait_for(in_slot(b), 120, 2))):
            port_up(b, 2)
    st = status()
    json.dump(st, open(os.path.join(A.outdir, "status-both.json"), "w"), indent=1)
    check("both boxes' routes open at the end of round 2", all(nr(st, b["slot"]).get("open") == 1 for b in BOXES),
          json.dumps([nr(st, b["slot"]) for b in BOXES]))

    # ---- the control: a store HELLO (a new store session) still closes its own box's routes, the other box's stay
    b, o = second, first
    m0 = mark(b)
    send(b, 0x51, 1, 0x00, p5(int(b["project"], 16)))
    wait_for(lambda: [m for m in rx(b, m0) if m.startswith(HDR + "510140")], 15)
    time.sleep(1)
    st = status()
    check(f"control: {b['box']}'s store HELLO closes its routes, {o['box']}'s stay",
          nr(st, b["slot"]).get("open") == 0 and nr(st, o["slot"]).get("open") == 1,
          json.dumps([nr(st, 0), nr(st, 1)]))
except SystemExit:
    pass
finally:
    try:
        json.dump(status(), open(os.path.join(A.outdir, "status-end.json"), "w"), indent=1)
    except Exception as e:
        log("/status at the end:", e)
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
    "\n".join(l for l in uart.splitlines() if re.search(r"device: |slot|rui: |noteroute|hello", l, re.I)) + "\n")
log("RESULT", "PASS" if not fails else "FAIL", f"({len(fails)} failed)")
for f in fails:
    log("  failed:", f)
sys.exit(1 if fails else 0)
