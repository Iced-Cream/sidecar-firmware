#!/usr/bin/env python3
"""s8a_gate.py: the QEMU gate of port step S8a (locks and STORE per box, Q1a): two boxes, each with its companion ticking.

sidecar-emu (main) boots KERNEL on raspi4b with two boxes behind the board hub, each on a companion_stub.py link, a
fresh FAT32 card: the Rytm at boot (LINK) and the A4 (A4_LINK, hello id 3) once the web answers; or, with --rytms, two
Rytms (LINK, RYTM2_LINK; RYTM_UID / RYTM2_UID). Once both are in their slots each companion opens its own project,
names it, writes a record, reads it back, declares a lock set and runs its 2C step clock. Judged:
  - each companion's HELLO, WRITTEN and DATA answers come back on its own link, the DATA its own record;
  - /status: kv per slot (slot 0's project/records, "slot1"'s), locks per slot (one set each, values handed out on
    each), each slot's clock ticking;
  - the second box unplugged: its store closed, its sets gone, the first box's kept and its clock still ticking;
  - the card after QEMU stops: each record in its own box's folder (the slot's folder in /status: /.rytm/<uid>/store,
    /.a4/<uid>/store; with --rytms the two Rytms' UID folders), none in the other's;
  - no panic/assert in the UART log.
  tools/emu/s8a_gate.py KERNEL OUTDIR [--rytms] [--emu PATH/TO/sidecar-emu]
Environment: CPUS (taskset list for QEMU), HTTP_PORT (default 18128), WEB_WAIT (default 300).
"""
import argparse, json, os, re, signal, socket, subprocess, sys, tempfile, time, urllib.request

P = argparse.ArgumentParser()
P.add_argument("kernel"); P.add_argument("outdir")
P.add_argument("--rytms", action="store_true")
P.add_argument("--emu", default=os.environ.get("SIDECAR_EMU", os.path.expanduser("~/src/sidecar-emu")))
A = P.parse_args()
HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.join(A.emu, "sidecar")
HTTP = int(os.environ.get("HTTP_PORT", "18128"))
WEB_WAIT = float(os.environ.get("WEB_WAIT", "300"))
os.makedirs(A.outdir, exist_ok=True)
SOCKS = tempfile.mkdtemp(prefix="s8a-")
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


# the two boxes: [name, link env, hello id, rytm35, project, name, record, folder]
first = dict(key="a", env="LINK", hello=0, rytm35=True, project="00000101", name="BEATS", record="RYT",
             folder="/.rytm/store" if not A.rytms else f"/.rytm/{UIDS[0]}/store")
second = (dict(key="b", env="RYTM2_LINK", hello=0, rytm35=True, project="00000101", name="TWIN", record="RY2",
               folder=f"/.rytm/{UIDS[1]}/store") if A.rytms else
          dict(key="b", env="A4_LINK", hello=3, rytm35=False, project="0000002a", name="PADS", record="A4!",
               folder="/.a4/store"))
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
    log("plug", b["key"], b["env"])


def unplug(b):
    p = stubs.pop(b["key"])
    os.killpg(p.pid, signal.SIGTERM); p.wait(timeout=10)
    log("unplug", b["key"])


def status():
    r = urllib.request.Request(f"http://127.0.0.1:{HTTP}/status", headers={"Host": "10.0.2.15", "Origin": "http://10.0.2.15"})
    return json.loads(urllib.request.urlopen(r, timeout=5).read())


def rx(b):
    return [bytes.fromhex(l.split()[1]) for l in open(b["log"], errors="replace") if l.startswith("RX ")]


def kv_answers(b, op):
    return [m for m in rx(b) if len(m) > 7 and m[4] == 0x51 and m[6] == op]


def unpack7(d):
    out = []
    for i in range(0, len(d), 8):
        hi, g = d[i], d[i + 1:i + 8]
        out += [x | (((hi >> k) & 1) << 7) for k, x in enumerate(g)]
    return bytes(out)


card = os.path.join(A.outdir, "card.img")
subprocess.run([os.path.join(EMU, "tools", "mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
env = dict(os.environ, CARD=card, UART=os.path.join(A.outdir, "uart.log"), GADGET_PORT="", WATCHDOG="off",
           HTTP_PORT=str(HTTP), LINK="unix:" + first["sock"], A4_LINK="", DT_LINK="", RYTM2_LINK="")
env[second["env"]] = "unix:" + second["sock"]
if A.rytms:
    env.update(RYTM_UID="0x" + UIDS[0], RYTM2_UID="0x" + UIDS[1])
plug(first, 0)
qemu = subprocess.Popen([os.path.join(EMU, "run-sidecar.sh"), A.kernel, "sdport=0 display=0 bench=0 paircode=0"], env=env,
                        stdout=open(os.path.join(A.outdir, "qemu.out"), "w"), stderr=subprocess.STDOUT, start_new_session=True)
log("qemu started, web on", HTTP)
st = None
end = time.time() + WEB_WAIT
while time.time() < end and qemu.poll() is None:
    try:
        st = status(); break
    except Exception:
        time.sleep(2)
check("/status answers (web up)", st is not None)
check("/status says engine generic", bool(st) and st.get("engine") == "generic", f"(engine {st and st.get('engine')})")
time.sleep(10)
plug(second, 1 << 20)


def slots_held(st):
    s = st.get("slots") or []
    return [x.get("box") for x in s]


end, st = time.time() + 120, None
while time.time() < end:
    try:
        st = status()
        if all(st.get("slots", [{}] * 2)[i].get("box") and st["slots"][i].get("hello") for i in (0, 1)):
            break
    except Exception:
        pass
    time.sleep(2)
log("slots:", st and json.dumps(st.get("slots")))
check("both boxes in their slots (first 0, second 1)", bool(st) and all(st["slots"][i].get("box") for i in (0, 1)))
for i, b in enumerate(BOXES):   # each box's folder as the engine names it (its UID folder when its USB gave one)
    if st and st["slots"][i].get("folder"):
        b["folder"] = st["slots"][i]["folder"] + "/store"
log("store folders:", [b["folder"] for b in BOXES])
if A.rytms:
    check("two Rytms: the UID folders", [b["folder"] for b in BOXES] == [f"/.rytm/{u}/store" for u in UIDS])
for b in BOXES:
    open(b["go"], "w").close()
log("companions go")
time.sleep(25)
st = status()
json.dump(st, open(os.path.join(A.outdir, "status-both.json"), "w"), indent=1)
g = st.get("generic", {}) if "generic" in st else st
kv, lk, clocks = st.get("kv", {}), st.get("locks", {}), st.get("clocks", [])
log("kv:", json.dumps(kv)); log("locks:", json.dumps(lk)); log("clocks:", json.dumps(clocks))

# the companions' own answers, each on its own link
for b, other in ((first, second), (second, first)):
    h, w, d = kv_answers(b, 0x40), kv_answers(b, 0x42), kv_answers(b, 0x41)
    check(f"box {b['key']}: HELLO answered on its own link", len(h) >= 1)
    check(f"box {b['key']}: WRITE answered (handle 1) on its own link", len(w) == 1 and w[0][9:12] == bytes([0, 0, 1]),
          w and w[0].hex())
    rec = unpack7(d[0][16:-1]) if d else b""
    check(f"box {b['key']}: READ gives its own record back", rec == b["record"].encode(), f"({rec!r})")
    check(f"box {b['key']}: no lock or store answer refused", not kv_answers(b, 0x7F), str([m.hex() for m in kv_answers(b, 0x7F)]))
p0, p1 = int(first["project"], 16), int(second["project"], 16)
s1 = kv.get("slot1", {})
check("/status kv: slot 0's project and record", kv.get("project") == p0 and kv.get("records") == 1, f"({kv.get('project')}, {kv.get('records')})")
check("/status kv: slot 1's project, name and record", s1.get("project") == p1 and s1.get("records") == 1 and s1.get("name") == second["name"],
      json.dumps(s1))
l1 = lk.get("slot1", {})
check("/status locks: one set each", lk.get("sets") == 1 and l1.get("sets") == 1, f"({lk.get('sets')}, {l1.get('sets')})")
check("/status locks: values handed out on each box's clock", lk.get("values", 0) > 2 and l1.get("values", 0) > 2,
      f"({lk.get('values')}, {l1.get('values')})")
check("/status locks: no op refused", lk.get("bad") == 0 and l1.get("bad") == 0)
check("/status clocks: both slots ticking", len(clocks) == 2 and all(c.get("ticks", 0) > 50 for c in clocks),
      str([c.get("ticks") for c in clocks]))
t_before = [c.get("ticks", 0) for c in clocks]

# the second box leaves: its store closes, its sets go; the first box's stay and its clock goes on
unplug(second)
time.sleep(20)
st = status()
json.dump(st, open(os.path.join(A.outdir, "status-first-only.json"), "w"), indent=1)
kv, lk, clocks = st.get("kv", {}), st.get("locks", {}), st.get("clocks", [])
log("after unplug: slots", json.dumps(st.get("slots")), "kv", json.dumps(kv), "locks", json.dumps(lk))
check("second box left: its store closed (slot1 project 0)", kv.get("slot1", {}).get("project") == 0, json.dumps(kv.get("slot1")))
check("second box left: its sets gone", lk.get("slot1", {}).get("sets") == 0)
check("first box kept: its project, record and set", kv.get("project") == p0 and kv.get("records") == 1 and lk.get("sets") == 1)
check("first box's clock still ticking", len(clocks) == 2 and clocks[0].get("ticks", 0) > t_before[0] + 50,
      f"({t_before[0]} -> {clocks[0].get('ticks') if clocks else None})")

# stop, then the card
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
menv = dict(os.environ, MTOOLS_SKIP_CHECK="1")


def ls(d):
    r = subprocess.run(["mdir", "-a", "-b", "-i", card + "@@1M", "::" + d], capture_output=True, text=True, env=menv)
    return [os.path.basename(x.rstrip("/")) for x in r.stdout.split()] if r.returncode == 0 else None


listing = {}
for b in BOXES:
    for p in {first["project"], second["project"]}:
        d = f"{b['folder']}/{p}"
        listing[d] = ls(d)
log("card:", json.dumps(listing))
for b, other in ((first, second), (second, first)):
    mine = listing.get(f"{b['folder']}/{b['project']}") or []
    check(f"card: box {b['key']}'s record in {b['folder']}/{b['project']}", "3-0001.bin" in mine, str(mine))
    if b["project"] != other["project"]:
        check(f"card: none of box {other['key']}'s project in {b['folder']}", listing.get(f"{b['folder']}/{other['project']}") is None)
    else:   # one project ID on both: each folder holds its own box's record only (its bytes)
        r = subprocess.run(["mtype", "-i", card + "@@1M", f"::{b['folder']}/{b['project']}/3-0001.bin"], capture_output=True, env=menv)
        check(f"card: {b['folder']}/{b['project']}/3-0001.bin is box {b['key']}'s record", r.stdout == b["record"].encode(), repr(r.stdout))
uart = open(os.path.join(A.outdir, "uart.log"), errors="replace").read() if os.path.exists(os.path.join(A.outdir, "uart.log")) else ""
bad = [l for l in uart.splitlines() if re.search(r"panic|assert", l, re.I)]
check("no panic/assert in the UART log", not bad, bad[0][:200] if bad else "")
open(os.path.join(A.outdir, "uart-picked.log"), "w").write(
    "\n".join(l for l in uart.splitlines() if re.search(r"device: |slot|project|kv|lock|/\.(rytm|a4)", l, re.I)) + "\n")
log("RESULT", "PASS" if not fails else "FAIL", f"({len(fails)} failed)")
for f in fails:
    log("  failed:", f)
sys.exit(1 if fails else 0)
