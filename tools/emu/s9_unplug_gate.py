#!/usr/bin/env python3
"""s9_unplug_gate.py: the QEMU gate of the slot-0 unplug finding (S9, 2026-11-30): either box may be unplugged and plugged
back, in either slot, while the other stays and keeps working.

Seen while gating S9C's note-route fix (gates/s9c-noteroute-2026-11-30): unplugging the box attached first (slot 0, the host
link's, CKernel::m_pMIDI) stopped the kernel on Circle's usbmidi.cpp(126) assert (m_pPacketHandler == 0). Cause:
CKernel::UpdateMIDI's next scan, with m_pMIDI 0, took the second box's umidiN (already link1's, s_pHelloBox) for the host
link when it was a Rytm (or Digitakt), and registered a second packet handler on it; an A4 in slot 0 that came back waited
for ever (one second box at a time) when the second box was link1's.

sidecar-emu (main) boots KERNEL on raspi4b with two boxes behind the board hub, each on a companion_stub.py link driven only
through its --cmd file. --pair names them in attach order (rytm-rytm2: two Rytms by UID). Steps, each proved before the next:
  1 both boxes in their slots (0, 1) and each one's store HELLO answered (51 40) on its own link;
  2 slot 0's box unplugged: /status keeps answering, slot 0 empty, slot 1 still the second box, whose store HELLO is still
    answered on its own link;
  3 slot 0's box plugged back: in slot 0 again, its store HELLO answered; the second box's too;
  4 the same for slot 1's box (the control: this order worked before);
  5 no panic or assert in the UART log.
  tools/emu/s9_unplug_gate.py KERNEL OUTDIR [--pair a4-rytm|rytm-a4|rytm-rytm2] [--emu PATH/TO/sidecar-emu]
Environment: CPUS (taskset list for QEMU), HTTP_PORT (default 18158), WEB_WAIT (default 300).
"""
import argparse, json, os, re, signal, subprocess, sys, tempfile, time, urllib.request

P = argparse.ArgumentParser()
P.add_argument("kernel"); P.add_argument("outdir")
P.add_argument("--pair", default="a4-rytm", choices=["a4-rytm", "rytm-a4", "rytm-rytm2"])
P.add_argument("--emu", default=os.environ.get("SIDECAR_EMU", os.path.expanduser("~/src/sidecar-emu")))
A = P.parse_args()
HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.join(A.emu, "sidecar")
HTTP = int(os.environ.get("HTTP_PORT", "18158"))
WEB_WAIT = float(os.environ.get("WEB_WAIT", "300"))
os.makedirs(A.outdir, exist_ok=True)
SOCKS = tempfile.mkdtemp(prefix="s9up-")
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


RYTM = dict(env="LINK", hello=0, project="00000101", name="BEATS", record="RYT", box="rytm")
A4 = dict(env="A4_LINK", hello=3, project="0000002a", name="PADS", record="A4!", box="a4")
RYTM2 = dict(env="RYTM2_LINK", hello=0, project="00000202", name="TWIN", record="RY2", box="rytm")
first, second = {"a4-rytm": (A4, RYTM), "rytm-a4": (RYTM, A4), "rytm-rytm2": (RYTM, RYTM2)}[A.pair]
first, second = dict(first, key="a", slot=0), dict(second, key="b", slot=1)
BOXES = [first, second]
for b in BOXES:
    b["sock"] = os.path.join(SOCKS, b["key"] + ".sock"); b["go"] = b["sock"] + ".go-never"; b["cmd"] = b["sock"] + ".cmd"
    b["log"] = os.path.join(A.outdir, f"stub-{b['key']}-{b['box']}.log")
    open(b["cmd"], "w").close()
stubs = {}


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


def status_or_none():
    try:
        return status()
    except Exception:
        return None


def p5(p):
    return [p >> 28 & 0x0F, p >> 21 & 0x7F, p >> 14 & 0x7F, p >> 7 & 0x7F, p & 0x7F]


def slot_row(s, slot):
    return (s.get("slots") or [{}, {}])[slot]


def in_slot(b):
    def f():
        s = status_or_none()
        if not s:
            return None
        sl = slot_row(s, b["slot"])
        return s if sl.get("box") and (sl.get("hello") or not b["hello"]) else None
    return f


def slot_empty(slot):
    def f():
        s = status_or_none()
        return s if s and not slot_row(s, slot).get("box") else None
    return f


def answered(b, tag):
    m0 = mark(b)
    send(b, 0x51, 1, 0x00, p5(int(b["project"], 16)))   # store HELLO
    ok = wait_for(lambda: [m for m in rx(b, m0) if m.startswith(HDR + "510140")], 15)
    return check(f"{tag}: {b['key']} ({b['box']}, slot {b['slot']}): store HELLO answered (51 40) on its own link", bool(ok))


def alive_for(secs):
    end, n, bad = time.time() + secs, 0, 0
    while time.time() < end:
        if status_or_none():
            n += 1
        else:
            bad += 1
        time.sleep(1)
    return bad == 0 and n > 0, f"({n} answers, {bad} misses in {secs} s)"


def cycle(b, o, blk0, step):
    tag = f"step {step}"
    unplug(b)
    ok, d = alive_for(10)
    if not check(f"{tag}: /status keeps answering after {b['box']} (slot {b['slot']}) left", ok, d):
        raise SystemExit
    gone = wait_for(slot_empty(b["slot"]), 30, 1)
    check(f"{tag}: slot {b['slot']} empty", bool(gone), json.dumps(slot_row(gone or status_or_none() or {}, b["slot"])))
    st = status_or_none() or {}
    json.dump(st, open(os.path.join(A.outdir, f"status-{step}-gone.json"), "w"), indent=1)
    check(f"{tag}: {o['box']} still in slot {o['slot']}", bool(in_slot(o)()), json.dumps(st.get("slots")))
    answered(o, f"{tag}, {b['box']} gone")
    plug(b, blk0)
    st = wait_for(in_slot(b), 120, 2)
    if not check(f"{tag}: {b['box']} back in slot {b['slot']}", bool(st), json.dumps((status_or_none() or {}).get("slots"))):
        return
    log("slots:", json.dumps(st.get("slots")))
    answered(b, f"{tag}, back")
    answered(o, f"{tag}, back")


card = os.path.join(A.outdir, "card.img")
subprocess.run([os.path.join(EMU, "tools", "mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
env = dict(os.environ, CARD=card, UART=os.path.join(A.outdir, "uart.log"), GADGET_PORT="", WATCHDOG="off",
           HTTP_PORT=str(HTTP), LINK="", A4_LINK="", DT_LINK="", RYTM2_LINK="")
for b in BOXES:
    env[b["env"]] = "unix:" + b["sock"]
if A.pair == "rytm-rytm2":   # two Rytms by UID, as s8i_ws_gate.py
    env.update(RYTM_UID="0xc0ffee01", RYTM2_UID="0x9f003fa2")
plug(first, 0)
qemu = subprocess.Popen([os.path.join(EMU, "run-sidecar.sh"), A.kernel, "sdport=0 display=0 bench=0 paircode=0"], env=env,
                        stdout=open(os.path.join(A.outdir, "qemu.out"), "w"), stderr=subprocess.STDOUT, start_new_session=True)
log("qemu started, web on", HTTP, "pair", A.pair)
try:
    st = None
    end = time.time() + WEB_WAIT
    while time.time() < end and qemu.poll() is None:
        st = status_or_none()
        if st:
            break
        time.sleep(2)
    check("/status answers (web up)", st is not None)
    if not st:
        raise SystemExit
    check("/status says engine generic", st.get("engine") == "generic", f"(engine {st.get('engine')})")
    log("commit", st.get("commit"), "dirty", st.get("dirty"))
    check(f"first box ({first['box']}) in slot 0", bool(wait_for(in_slot(first), 120, 2)))
    plug(second, 1 << 20)
    st = wait_for(in_slot(second), 120, 2)
    if not check(f"second box ({second['box']}) in slot 1", bool(st)):
        raise SystemExit
    log("slots:", json.dumps(st.get("slots")))
    for b in BOXES:
        answered(b, "step 1")
    cycle(first, second, 8192, 2)      # the finding: slot 0's box leaves and comes back
    cycle(second, first, (1 << 20) + 4096, 4)   # the control: slot 1's box
except SystemExit:
    pass
finally:
    st = status_or_none()
    if st:
        json.dump(st, open(os.path.join(A.outdir, "status-end.json"), "w"), indent=1)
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
check("step 5: no panic/assert in the UART log", not bad, bad[0][:200] if bad else "")
open(os.path.join(A.outdir, "uart-picked.log"), "w").write(
    "\n".join(l for l in uart.splitlines() if re.search(r"midi: |device: |slot|hello|assert|panic", l, re.I)) + "\n")
log("RESULT", "PASS" if not fails else "FAIL", f"({len(fails)} failed)")
for f in fails:
    log("  failed:", f)
sys.exit(1 if fails else 0)
