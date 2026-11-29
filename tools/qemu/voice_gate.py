#!/usr/bin/env python3
"""voice_gate.py: the S8f QEMU gate - a voice graph on each of two boxes on one emulated Pi (generic two-box engine).

sidecar-emu's raspi4b with usb-rytm (slot 0, the host link, no hello) and usb-a4 (hello 3, slot 1) behind the board hub,
a fresh FAT32 card holding /Samples/T0.WAV and /Samples/T1.WAV, and a scripted link for each box (the oblink stub
protocol of sidecar-emu's tools/stublink.py, with 51 STORE ops and MIDI clock sent on a timetable). Each box, on its own
link:

  t 14  04 NAME   its own project (box 0 11111111, box 1 22222222): its sample pool's project
  t 15  3A SADD   its own WAV -> 76 SINDEX code 0           (the pool: samples::begin per box, card_poll on the card core)
  t 16  30 PLACE  SAMPLE in slot 0 -> 70 PLACED, then 38 PARAM SMP = that entry
  t 17  20 ROUTE  slot 0 L onto MAIN L -> 60 ROUTED         (the graph's connection)
  t 18  box 1 only: 30 PLACE MIDIOUT in slot 1 (DST every device: box 1 a USB-A sender, alone)
  t 20  FA, then F8 at 120 BPM from both boxes              (each box's realtime: its own clock, S8b rule 3)
  t 34  box 0: 30 PLACE MIDIOUT in slot 1 (both boxes send: no clock to USB-A from either)
  t 40  37 TRIG on slot 1 (MIDIOUT) and slot 0 (SAMPLE), six times, both boxes

Judged (PASS / FAIL lines, summary.json): both boxes attached in slots 0 / 1; every op answered as above; /status
`samples` box 0 and box 1 each with one entry loaded under its own project; `dsp` box 0 and `dsp.slot1` each with
SAMPLE + MIDIOUT; `usbaOut` while box 1 sends alone (t 30): sole 1, box 1's clock out, box 0's held; with both (t 38
to t 46): sole -1, held_both rising, box 1's clock no longer out; after the trigs: channel messages from both boxes;
`realtime` F8 counted on both transports; each box's pool list in its own folder on the card (11111111.lst under
/.rytm[/<uid>]/samples, 22222222.lst under /.a4[/<uid>]/samples); no panic / assert in the UART log. Named gap: no USB-A MIDI device model in sidecar-emu, so
`usbaQ` stays null (the per-device queue and its async sends are not exercised).

  tools/qemu/voice_gate.py KERNEL OUTDIR
Environment: EMU (the sidecar-emu checkout, default ../sidecar-emu beside this repo), QEMU (default $EMU/build/
qemu-system-aarch64), CPUS (taskset list for QEMU), HTTP_PORT (default a free port), WORDS (default "sdport=0 display=0
bench=0"). Needs mtools and sfdisk / mkfs.vfat (sidecar-emu tools/mkcard.sh).
"""
import json, math, os, re, shutil, signal, socket, struct, subprocess, sys, tempfile, threading, time, urllib.request, wave

KERNEL, OUT = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.abspath(os.environ.get("EMU", os.path.join(HERE, "..", "..", "..", "sidecar-emu")))
WORDS = os.environ.get("WORDS", "sdport=0 display=0 bench=0")
os.makedirs(OUT, exist_ok=True)
LOG = open(os.path.join(OUT, "run.log"), "w")
RESULTS = []
GO = [None]   # the timetable's 0: box 1's link up (it attaches once the web answers, as twobox-gate.py's second box)


def log(*a):
    s = " ".join(str(x) for x in a)
    print(s, flush=True)
    LOG.write(s + "\n"); LOG.flush()


def check(name, ok, detail=""):
    RESULTS.append(dict(name=name, ok=bool(ok), detail=detail))
    log(("PASS " if ok else "FAIL ") + name + ((" " + detail) if detail and not ok else ""))


def sx(op, *body):
    return bytes([0xF0, 0x7D, 0x52, 0x54, 0x51, 0x01, op] + list(body) + [0xF7])


def p5(v):   # a project: 32 bits as 4 + 4 x 7
    return [(v >> 28) & 0x0F, (v >> 21) & 0x7F, (v >> 14) & 0x7F, (v >> 7) & 0x7F, v & 0x7F]


class Box:
    """One box's link: the oblink stub (sidecar-emu tools/stublink.py's protocol) plus a timetable of MIDI to the host."""

    def __init__(self, name, sock, hello, project, wav, midiout_at):
        self.name, self.sock, self.hello, self.project, self.wav = name, sock, hello, project, wav
        self.midiout_at = midiout_at
        self.got = []            # the host's SysEx to this box: (t, bytes)
        self.connects = 0
        self.index = None        # the pool entry 76 SINDEX gave
        self.lock = threading.Lock()
        srv = socket.socket(socket.AF_UNIX)
        if os.path.exists(sock): os.unlink(sock)
        srv.bind(sock); srv.listen(1)
        self.srv = srv
        threading.Thread(target=self.serve, daemon=True).start()

    def answers(self, op):
        with self.lock:
            return [m for _, m in self.got if len(m) > 7 and m[4] == 0x51 and m[6] == op]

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
                        if len(m) > 9 and m[4] == 0x51 and m[6] == 0x76 and m[8] == 0x09 and m[10] == 0:
                            self.index = m[9]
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
        t0, sent, done, clock_n = self.t0, 0, set(), 0
        trigs = [40 + 0.5 * k for k in range(6)]
        while True:
            time.sleep(0.005)
            due = int((time.time() - t0) * 48000) - sent
            t = time.time() - GO[0] if GO[0] else -1.0
            if due > 0:   # audio from the box: silence
                c.sendall(b"R" + struct.pack("<I", due) + b"\0" * (48 * due) + b"N" + struct.pack("<I", due)); sent += due

            def once(key, at, fn):
                if key not in done and t >= at:
                    done.add(key); fn()
            if self.hello:
                once("hello", 6, lambda: self.send(c, bytes([0xF0, 0x7D, 0x52, 0x54, 0x4F, 0x01, self.hello >> 7, self.hello & 0x7F, 0x01, 0xF7])))
            nm = list(b"~T BOX" + self.name[-1].encode())
            once("name", 14, lambda: self.send(c, sx(0x04, *p5(self.project), len(nm), *nm)))
            once("sadd", 15, lambda: self.send(c, sx(0x3A, 0x09, 0x09, *list(self.wav.encode()))))
            once("place0", 16, lambda: self.send(c, sx(0x30, 0x0A, 0x09, 0x00, *list(b"SAMPLE"))))
            if "place0" in done and "smp" not in done and t >= 16.5:   # SMP = the entry SADD gave (value n: entry n - 1)
                done.add("smp")
                raw = ((self.index if self.index is not None else 0) + 1) * 64
                self.send(c, sx(0x38, 0x09, 0x00, 0x01, 0x01, raw >> 7, raw & 0x7F))
            once("route", 17, lambda: self.send(c, sx(0x20, 0x0B, 0x09, 12, 0, 8192 >> 7, 8192 & 0x7F)))
            once("place1", self.midiout_at, lambda: self.send(c, sx(0x30, 0x0C, 0x09, 0x01, *list(b"MIDIOUT"))))
            once("start", 20, lambda: self.send(c, b"\xfa"))
            if "start" in done:   # F8 at 120 BPM (24 ppqn: 20.833 ms), as the box's own MIDI
                while clock_n < int((t - 20) / 0.0208333):
                    self.send(c, b"\xf8"); clock_n += 1
            for k, at in enumerate(trigs):
                once(f"trig{k}", at, lambda: (self.send(c, sx(0x37, 0x09, 0x01, 0x00, 60, 100, 0, 0, 0, 0)),
                                              self.send(c, sx(0x37, 0x09, 0x00, 0x00, 60, 100, 0, 0, 0, 0))))


def make_wav(path, hz):
    with wave.open(path, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(48000)
        w.writeframes(b"".join(struct.pack("<h", int(12000 * math.sin(2 * math.pi * hz * i / 48000))) for i in range(24000)))


def status(port):
    r = urllib.request.Request(f"http://127.0.0.1:{port}/status", headers={"Host": "10.0.2.15", "Origin": "http://10.0.2.15"})
    return json.loads(urllib.request.urlopen(r, timeout=5).read())


def free_port():
    s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p


def main():
    card = os.path.join(OUT, "card.img")
    subprocess.run(["bash", os.path.join(EMU, "sidecar/tools/mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
    tmp = tempfile.mkdtemp(prefix="voicegate-")
    for i, hz in ((0, 440), (1, 660)):
        w = os.path.join(tmp, f"T{i}.WAV"); make_wav(w, hz)
    subprocess.run(["mmd", "-i", card + "@@1M", "::/Samples"], check=True)
    subprocess.run(["mcopy", "-i", card + "@@1M", os.path.join(tmp, "T0.WAV"), os.path.join(tmp, "T1.WAV"), "::/Samples/"], check=True)
    rytm = Box("box0", os.path.join(tmp, "rytm.sock"), 0, 0x11111111, "/Samples/T0.WAV", 34)
    a4_sock = os.path.join(tmp, "a4.sock")   # (its stub listens once the web answers: QEMU's chardev reconnects to it then)
    port = int(os.environ.get("HTTP_PORT") or free_port())
    env = dict(os.environ, QEMU=os.environ.get("QEMU", os.path.join(EMU, "build/qemu-system-aarch64")), HTTP_PORT=str(port),
               LINK="unix:" + rytm.sock, A4_LINK="unix:" + a4_sock, GADGET_PORT="", CARD=card, UART=os.path.join(OUT, "uart.log"))
    log("kernel", KERNEL, "web port", port)
    q = subprocess.Popen(["bash", os.path.join(EMU, "sidecar/run-sidecar.sh"), KERNEL, WORDS], env=env, start_new_session=True,
                         stdout=open(os.path.join(OUT, "qemu.out"), "w"), stderr=subprocess.STDOUT)
    snaps, last = {}, None
    try:
        t_end = time.time() + 600
        st, a4 = None, None
        while time.time() < t_end:   # the web up with the Rytm, then the A4 plugged (its link listens), up too
            try:
                st = status(port)
                if a4 is None:
                    log("web answers; the A4's link starts")
                    a4 = Box("box1", a4_sock, 3, 0x22222222, "/Samples/T1.WAV", 18)
                if rytm.connects and a4.connects: break
            except Exception:
                pass
            time.sleep(2)
        check("/status answers and both boxes' links are up", st is not None and rytm.connects and a4 is not None and a4.connects)
        if st is None or a4 is None or not a4.connects: return
        check("/status says engine generic and commit", st.get("engine") == "generic", f"commit {st.get('commit')} dirty {st.get('dirty')}")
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
              "a4" in str(slots[1].get("box")).lower(),
              json.dumps([(x.get("slot"), x.get("box")) for x in slots]))
        s30 = at(30)
        s38 = at(38)
        s46 = at(46)
        s50 = at(50)
        last = s50
    finally:
        os.killpg(q.pid, signal.SIGTERM)
        try: q.wait(10)
        except subprocess.TimeoutExpired: os.killpg(q.pid, signal.SIGKILL)
    for b in (rytm, a4) if a4 else (rytm,):
        with open(os.path.join(OUT, b.name + "-answers.txt"), "w") as f:
            for t, m in b.got: f.write("%.2f %s\n" % (t, m.hex(" ")))
    if last is None:
        return
    # the answers on each box's own link
    for b, places in ((rytm, 2), (a4, 2)):
        si = [m for m in b.answers(0x76) if m[8] == 0x09]
        check(f"{b.name}: 76 SINDEX code 0 for its WAV", si and si[0][10] == 0, " ".join(m.hex() for m in si))
        pl = b.answers(0x70)
        check(f"{b.name}: 70 PLACED x{places} (SAMPLE slot 0, MIDIOUT slot 1)", sorted(m[9] for m in pl) == [0, 1], " ".join(m.hex() for m in pl))
        check(f"{b.name}: no 71 REFUSED", not b.answers(0x71), " ".join(m.hex() for m in b.answers(0x71)))
        check(f"{b.name}: 60 ROUTED (slot 0 L onto MAIN L)", len(b.answers(0x60)) == 1, " ".join(m.hex() for m in b.answers(0x61)))
    # the pools
    sm = last.get("samples", [])
    for k, proj in ((0, 0x11111111), (1, 0x22222222)):
        p = sm[k] if len(sm) > k else {}
        check(f"samples box {k}: ready, project {proj:08x}, 1 listed 1 loaded", p.get("ready") and p.get("project") == proj and
              p.get("listed") == 1 and p.get("loaded") == 1, json.dumps(p))
    # the graphs
    d0, d1 = last.get("dsp", {}), last.get("dsp", {}).get("slot1", {})
    for k, d in ((0, d0), (1, d1)):
        names = sorted(s[2] for s in d.get("slots", []))
        check(f"dsp box {k}: SAMPLE + MIDIOUT", names == ["MIDIOUT", "SAMPLE"], json.dumps(d.get("slots")))
    # USB-A rule 3 on each box's clock
    u30, u38, u46, u50 = (s.get("usbaOut", {}) for s in (s30, s38, s46, s50))
    check("t30, box 1 sends alone: sole 1, box 1's clock out, box 0's not", u30.get("sole") == 1 and u30["clock"][1] > 100 and
          u30["clock"][0] == 0 and u30.get("heldNone", 0) > 100, json.dumps(u30))
    check("t38-46, both send: sole -1, held_both rising, box 1's clock held", u46.get("sole") == -1 and u38.get("sole") == -1 and
          u46["heldBoth"] - u38["heldBoth"] > 500 and u46["clock"][1] == u38["clock"][1], json.dumps([u38, u46]))
    check("after the trigs: channel messages from both boxes", u50["channel"][0] >= 6 and u50["channel"][1] >= 6, json.dumps(u50))
    check("usbaOut: nothing refused", u50.get("refused") == 0, json.dumps(u50))
    rt = last.get("realtime", [])
    check("realtime: F8 on both transports, each onto a slot", len(rt) == 2 and all(r["clock"] > 1000 and r["slot"] >= 0 for r in rt) and
          sorted(r["slot"] for r in rt) == [0, 1], json.dumps(rt))
    clocks = last.get("clocks")
    log("clocks (step clocks, 2C/2D; not driven here):", json.dumps(clocks))
    log("usbaQ (no USB-A device model in sidecar-emu):", json.dumps(last.get("usbaQ")))
    log("store heapFree:", last.get("store", {}).get("heapFree"))
    # the card: each box's list in its own folder
    lists = subprocess.run(["mdir", "-/", "-b", "-i", card + "@@1M", "::/"], capture_output=True, text=True).stdout
    with open(os.path.join(OUT, "card.txt"), "w") as f: f.write(lists)
    l0 = [l for l in lists.splitlines() if l.lower().endswith("11111111.lst")]
    l1 = [l for l in lists.splitlines() if l.lower().endswith("22222222.lst")]
    in_box = lambda l, top: re.match(r"::/\.%s/([0-9a-f]{8}/)?samples/" % top, l.lower()) is not None   # (S6: a UID folder)
    check("card: box 0's list in its own folder (/.rytm[/<uid>]/samples)", l0 and in_box(l0[0], "rytm"), " ".join(l0))
    check("card: box 1's list in its own folder (/.a4[/<uid>]/samples)", l1 and in_box(l1[0], "a4"), " ".join(l1))
    uart = open(os.path.join(OUT, "uart.log"), errors="replace").read()
    bad = [l for l in uart.splitlines() if re.search(r"panic|assert", l, re.I)]
    check("no panic/assert in the UART log", not bad, bad[0][:200] if bad else "")
    for l in uart.splitlines():
        if "samples:" in l or "dsp:" in l: log("uart:", l.strip())


try:
    main()
finally:
    ok = RESULTS and all(r["ok"] for r in RESULTS)
    json.dump(dict(ok=bool(ok), results=RESULTS), open(os.path.join(OUT, "summary.json"), "w"), indent=1)
    log("GATE", "PASS" if ok else "FAIL", f"({sum(r['ok'] for r in RESULTS)}/{len(RESULTS)})")
    sys.exit(0 if ok else 1)
