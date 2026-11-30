#!/usr/bin/env python3
"""The class mode's two-box device with a Teensy relay linked: the computer's MIDI on cable 0 reaches the host link's box.

sidecar-emu's raspi4b with usb-rytm (stublink.py, no hello: slot 0, the host link) plugged at boot, usb-a4 (stublink.py
--hello 3: slot 1) plugged once the web answers, usb-teensy (teensystub.py: the relay's computer) and the USB-C gadget's
first MIDI cable on a TCP chardev; a FAT card holding the pair "R c0ffee01 A c0ffee02" (the two-box device from boot).
Words: usb=sidecar (the class mode) with the relay started (relaydelay=10) and mirrorfirst=relay, so the relay's route
(RelaySlot) is the host link's box. On the unit (S9 run D, A4 first, mirrorfirst=usbc) the route was the Rytm too: the USB
merge then took the host link's computer MIDI from the relay, which shows nothing in the class mode, and never read the two-box
device's cable 0 (cables: from computer 5, to boxes 0; the Rytm never answered). Checks:

  G1 web up; G2 slots Rytm 0 / A4 1 and the two-box device (usbpair twoBox, fn [0,1], no replug)
  G3 precondition: the relay linked (relayUp), its route the Rytm (mirror.relay rytm), the host link the Rytm's (midiSlots[0] 0)
  G4 relayShows false (the class mode: the relay shows no box; INFO on a kernel without the key)
  G5 cable 0: the identity request answered by the Rytm stub, 3 of 3
  G6 cables line: to boxes on cable 0 = from computer on cable 0
  G7 UART clean (no panic/assert)

  tools/qemu/relay_class_gate.py KERNEL OUTDIR
Environment: EMU (the sidecar-emu checkout, default ../sidecar-emu beside this repo), QEMU (default
$EMU/build/qemu-system-aarch64), CPUS (pin; default 4-7), WEB (18670), GADGET (17671).
Needs mtools and sfdisk / mkfs.vfat (sidecar-emu tools/mkcard.sh).
"""
import json, os, re, signal, socket, subprocess, sys, tempfile, time, urllib.request

K, OUT = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.abspath(os.environ.get("EMU", os.path.join(HERE, "..", "..", "..", "sidecar-emu")))
TOOLS = os.path.join(EMU, "sidecar", "tools")
QEMU = os.environ.get("QEMU", os.path.join(EMU, "build", "qemu-system-aarch64"))
STUB = os.path.join(TOOLS, "stublink.py")
WEB, GADGET = int(os.environ.get("WEB", "18670")), int(os.environ.get("GADGET", "17671"))
CPUS = os.environ.get("CPUS", "4-7")
WORDS = "sdport=0 usbmidi=os:off usbreboot=1 usb=sidecar relaydelay=10 mirrorfirst=relay paircode=0 display=0 bench=0"
os.makedirs(OUT, exist_ok=True)
SOCKS = tempfile.mkdtemp(prefix="g2bmidi-")
T0 = time.time()
fails, procs = [], []
summary = open(os.path.join(OUT, "gate.txt"), "w")


def say(*a):
    s = " ".join(str(x) for x in a)
    print(s, flush=True); summary.write(s + "\n"); summary.flush()


def check(name, ok, detail="", info=False):
    tag = "INFO" if info else ("PASS" if ok else "FAIL")
    say("%6.1f %s %s %s" % (time.time() - T0, tag, name, detail))
    if not ok and not info:
        fails.append(name)


def status():
    r = urllib.request.Request("http://127.0.0.1:%d/status" % WEB, headers={"Host": "10.0.2.15"})
    return json.loads(urllib.request.urlopen(r, timeout=5).read())


def spawn(args, log, env=None):
    p = subprocess.Popen(args, env=env, stdout=open(os.path.join(OUT, log), "a"), stderr=subprocess.STDOUT, start_new_session=True)
    procs.append(p)
    return p


env0 = dict(os.environ, MTOOLS_SKIP_CHECK="1")
card = os.path.join(OUT, "card.img")
subprocess.run([os.path.join(TOOLS, "mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
pf = os.path.join(OUT, "usbpair.txt")
open(pf, "w").write("#sidecar usbpair 1\nR c0ffee01 A c0ffee02\n")
subprocess.run(["mmd", "-i", card + "@@1M", "::/.sidecar"], env=env0, check=True)
subprocess.run(["mcopy", "-i", card + "@@1M", pf, "::/.sidecar/usbpair.txt"], env=env0, check=True)
link = {b: os.path.join(SOCKS, b) for b in ("rytm", "a4", "teensy")}
kern = os.path.join(OUT, "kernel.img")
subprocess.run(["cp", K, kern], check=True)
sha = subprocess.run(["sha256sum", kern], capture_output=True, text=True).stdout[:64]
say("kernel", sha, "words:", WORDS, "CPUS", CPUS)

spawn([sys.executable, STUB, "unix:" + link["rytm"], "--hello", "0"], "stub-rytm.log")
spawn([sys.executable, os.path.join(TOOLS, "teensystub.py"), "--port", "unix:" + link["teensy"], "--json",
       os.path.join(OUT, "teensy.json"), "--audio", "--exit-after", "600"], "teensystub.log")
time.sleep(0.5)
env = dict(os.environ, CARD=card, UART=os.path.join(OUT, "uart.log"), WATCHDOG="off", CPUS=CPUS,
           QEMU=QEMU, HTTP_PORT=str(WEB), GADGET_PORT=str(GADGET),
           LINK="unix:" + link["rytm"], A4_LINK="unix:" + link["a4"], TEENSY="unix:" + link["teensy"])
q = spawn([os.path.join(EMU, "sidecar", "run-sidecar.sh"), kern, WORDS], "qemu.out", env)

up = None
for _ in range(120):
    try:
        up = status(); break
    except Exception:
        time.sleep(2)
check("G1 web up", up is not None)
if up is None:
    sys.exit(1)
spawn([sys.executable, STUB, "unix:" + link["a4"], "--hello", "3"], "stub-a4.log")

d, ok = {}, False
for _ in range(60):
    try:
        d = status()
        slots = [(s.get("slot"), s.get("box")) for s in d.get("slots") or [] if s and s.get("box")]
        u, m = d.get("usbpair") or {}, d.get("mirror") or {}
        if slots == [(0, "Rytm"), (1, "A4")] and u.get("twoBox") and m.get("relayUp"):
            ok = True; break
    except Exception:
        pass
    time.sleep(2)
time.sleep(4)
try:
    d = status()
except Exception:
    pass
json.dump(d, open(os.path.join(OUT, "status.json"), "w"), indent=1)
slots = [(s.get("slot"), s.get("box")) for s in d.get("slots") or [] if s and s.get("box")]
u, m = d.get("usbpair") or {}, d.get("mirror") or {}
check("G2 slots Rytm 0 / A4 1, the two-box device", slots == [(0, "Rytm"), (1, "A4")] and u.get("twoBox") is True
      and u.get("fn") == [0, 1] and u.get("replugs") == 0, "(slots %s, usbpair %s)" % (slots, json.dumps(u)))
check("G3 relay linked, its route the host link's box (the Rytm)", m.get("relayUp") is True and m.get("relay") == "rytm"
      and (m.get("midiSlots") or [None])[0] == 0, "(mirror %s)" % json.dumps(m))
if "relayShows" in m:
    check("G4 the class mode: the relay shows no box", m.get("relayShows") is False, "(relayShows %s)" % m.get("relayShows"))
else:
    check("G4 relayShows", False, "(no key on this kernel)", info=True)

s, got = None, 0
for _ in range(30):
    try:
        s = socket.create_connection(("127.0.0.1", GADGET), timeout=5); break
    except OSError:
        time.sleep(1)
for _ in range(3 if s else 0):
    s.sendall(bytes([0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7]))
    buf, t = b"", time.time()
    while time.time() - t < 6:
        try:
            b = s.recv(4096)
        except socket.timeout:
            break
        if not b:
            break
        buf += b
        i = buf.find(b"\xf0\x7e")
        if i >= 0 and buf.find(b"\xf7", i) > i:
            got += 1; break
if s:
    s.close()
check("G5 cable 0: the Rytm stub answers the identity request", got == 3, "(%d/3)" % got)
time.sleep(2.5)
uart = open(os.path.join(OUT, "uart.log"), errors="replace").read()
cl = re.findall(r"cables: from computer (\d+)/(\d+), to boxes (\d+)/(\d+)", uart)
last = cl[-1] if cl else None
check("G6 cables: every packet from the computer on cable 0 on to the box", last is not None and int(last[0]) > 0
      and last[2] == last[0], "(from computer %s, to boxes %s)" % ((last[0], last[1]), (last[2], last[3])) if last else "(no line)")
bad = [l for l in uart.splitlines() if re.search(r"panic|assert", l, re.I)]
check("G7 UART clean", not bad, bad[0][:160] if bad else "")

for p in procs:
    try:
        os.killpg(p.pid, signal.SIGTERM)
    except Exception:
        pass
time.sleep(2)
for p in procs:
    try:
        os.killpg(p.pid, signal.SIGKILL)
    except Exception:
        pass
say("GATE:", "FAIL (" + "; ".join(fails) + ")" if fails else "PASS")
