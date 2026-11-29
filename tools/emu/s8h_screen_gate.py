#!/usr/bin/env python3
"""s8h_screen_gate.py: the QEMU gate of port step S8h (the screen stack and the status reply, one screen a box slot): two
boxes, each with its companion, each running the stack, and a test Pi client (cmdline scrtest=1) on each box's screen.

sidecar-emu (main) boots KERNEL on raspi4b with two boxes behind the board hub, each on a companion_stub.py link (tools/emu,
the S8a gate's), a fresh FAT32 card, a fixed pairing code (so the pairing popup can be asked for) and scrtest=1 (one
"SCRTEST" Pi client registered a slot: bridge::screen_test; its frame is a block on the left half of the screen for slot 0,
the right half for slot 1). Each companion says its screen's hello with caps 0x13 (36 understood, bit 4 the stack: 35 from
a Rytm, 36 from an A4, which the Pi takes as its 35), and
the gate drives each box through its stub's --cmd file. --pair names the boxes in attach order: rytm-a4, a4-rytm or
rytm-rytm2 (two Rytms by UID). Judged, each precondition before what depends on it:
  - the web is up, the engine is the generic one, both boxes in their slots (first 0, second 1);
  - the hellos (bit 4): each box gets 58 SCRCLIENTS unsolicited (7F) on its own link listing SCRTEST, and /status
    boxes[S].screen says stack true, registered 1, caps 19;
  - 1B SCRKEYS: /status boxes[S].screen.keys is the box's table (1 Rytm, 2 A4) and panel its panel (rytm, a4; S8 gap 1);
  - 18 SCRLIST with a seq of its own per box: 58 with that seq on the asking box's link only;
  - 1C STATUS (all groups): the 5C parts come back on the asking box's link only and say its slot, type, UID, project, and
    the other box's type, link up, UID tail and project;
  - 19 SCRTOP SCRTEST on the first box: its link gets the 37 mask, 38 tiles and a 39 commit, and the frame they draw is
    its slot's (pixels in x 0..63 only);
    the second box's link gets no 38; /status: the first box's top is SCRTEST's id, the second's -1;
  - a key (31 YES) from the first box reaches its client only (testKeys 1 and 0);
  - 19 SCRTOP SCRTEST on the second box too: both pages open at once, its frame (x 64..127) on its own link only;
  - 19 7F on the first box (a box page on top): its top -1, no more 38 or 3C to it, the second still gets 3C keepalives;
    1A SCRCLOSED on the first box: counted, its client still registered;
  - the pairing popup (POST /pair/show; the gate paired after the hellos, which took their popup off): a 36 splash on the first
    box's link (no page open), drawn into the second box's open page (38 and 39 on its link), /status popups up on both;
  - the second box unplugged: the first box's screen untouched (registered 1, stack true); plugged back, its new hello gets
    58 7F again on its link (the client stayed registered for the next box in the slot);
  - no panic/assert in the UART log.
  tools/emu/s8h_screen_gate.py KERNEL OUTDIR [--pair rytm-a4|a4-rytm|rytm-rytm2] [--emu PATH/TO/sidecar-emu]
Environment: CPUS (taskset list for QEMU), HTTP_PORT (default 18148), WEB_WAIT (default 300).
"""
import argparse, json, os, re, signal, subprocess, sys, tempfile, time
import urllib.error, urllib.parse, urllib.request

P = argparse.ArgumentParser()
P.add_argument("kernel"); P.add_argument("outdir")
P.add_argument("--pair", default="rytm-a4", choices=["rytm-a4", "a4-rytm", "rytm-rytm2"])
P.add_argument("--emu", default=os.environ.get("SIDECAR_EMU", os.path.expanduser("~/src/sidecar-emu")))
A = P.parse_args()
HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.join(A.emu, "sidecar")
HTTP = int(os.environ.get("HTTP_PORT", "18148"))
WEB_WAIT = float(os.environ.get("WEB_WAIT", "300"))
PI = "10.0.2.15"
PAIRCODE = "12345678"
os.makedirs(A.outdir, exist_ok=True)
SOCKS = tempfile.mkdtemp(prefix="s8h-")
T0 = time.time()
LOG = open(os.path.join(A.outdir, "run.log"), "w")
fails = []
UIDS = ("c0ffee01", "9f003fa2")
HDR = "f07d5254"


def log(*a):
    s = f"{time.time() - T0:7.1f} " + " ".join(str(x) for x in a)
    print(s, flush=True); LOG.write(s + "\n"); LOG.flush()


def check(what, ok, detail=""):
    log(("PASS " if ok else "FAIL ") + what, detail)
    if not ok:
        fails.append(f"{what} {detail}")


RYTM = dict(env="LINK", hello=0, project="00000101", name="BEATS", record="RYT", box="rytm", keys=1)
A4 = dict(env="A4_LINK", hello=3, project="0000002a", name="PADS", record="A4!", box="a4", keys=2)
RYTM2 = dict(env="RYTM2_LINK", hello=0, project="00000202", name="TWIN", record="RY2", box="rytm", keys=1)
first, second = {"rytm-a4": (RYTM, A4), "a4-rytm": (A4, RYTM), "rytm-rytm2": (RYTM, RYTM2)}[A.pair]
first, second = dict(first, key="a", slot=0), dict(second, key="b", slot=1)
BOXES = [first, second]
for b in BOXES:
    b["sock"] = os.path.join(SOCKS, b["key"] + ".sock"); b["go"] = b["sock"] + ".go"; b["cmd"] = b["sock"] + ".cmd"
    b["log"] = os.path.join(A.outdir, f"stub-{b['key']}.log")
    open(b["cmd"], "w").close()
if A.pair == "rytm-rytm2":
    first["uid"], second["uid"] = UIDS
stubs = {}


def plug(b, blk0):
    f = open(b["log"], "a")
    cmd = [sys.executable, os.path.join(HERE, "companion_stub.py"), "unix:" + b["sock"], "--go", b["go"], "--cmd", b["cmd"],
           "--hello", str(b["hello"]), "--project", b["project"], "--name", b["name"], "--record", b["record"],
           "--blk0", str(blk0), "--rytm35", "--caps", "19"] + (["--screen36"] if b["box"] != "rytm" else [])
    stubs[b["key"]] = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, start_new_session=True)
    log("plug", b["key"], b["box"], b["env"])


def unplug(b):
    p = stubs.pop(b["key"])
    os.killpg(p.pid, signal.SIGTERM); p.wait(timeout=10)
    log("unplug", b["key"])


def send(b, *body):
    """a 51 STORE op (or any message) from box b: body after F0 7D 52 54"""
    m = bytes([0xF0, 0x7D, 0x52, 0x54] + list(body) + [0xF7])
    with open(b["cmd"], "a") as f:
        f.write(m.hex() + "\n")
    log("box", b["key"], "sends", m.hex())


def mark(b):
    return sum(1 for _ in open(b["log"])) if os.path.exists(b["log"]) else 0


def rx(b, since=0):
    """the SysEx the Pi sent box b (hex), from log line `since` on"""
    out = []
    if os.path.exists(b["log"]):
        for i, l in enumerate(open(b["log"])):
            if i >= since and l.startswith("RX "):
                out.append(l[3:].strip())
    return out


def ops(msgs, prefix):
    return [m for m in msgs if m.startswith(HDR + prefix)]


def wait_for(fn, secs, step=0.5):
    end = time.time() + secs
    while time.time() < end:
        r = fn()
        if r:
            return r
        time.sleep(step)
    return fn()


def low(v):
    return v.lower() if isinstance(v, str) else v


def http(path, data=None, headers=None):
    h = dict({"Host": PI, "Origin": f"http://{PI}"}, **(headers or {}))
    r = urllib.request.Request(f"http://127.0.0.1:{HTTP}{path}", data=data.encode() if data is not None else None, headers=h)
    try:
        with urllib.request.urlopen(r, timeout=10) as a:
            return a.status, a.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def status():
    return json.loads(http("/status")[1])


def scr(st, s):
    return ((st.get("boxes") or [{}, {}])[s] or {}).get("screen") or {}


def clients58(m):
    """58 SCRCLIENTS hex -> (seq, [(id, name)])"""
    b = bytes.fromhex(m)[6:-1]   # after F0 7D 52 54 51 01
    if not b or b[0] != 0x58:
        return None
    seq, n, out, i = b[1], b[2], [], 3
    for _ in range(n):
        out.append((b[i], b[i + 1:i + 9].decode("ascii", "replace").strip())); i += 9
    return seq, out


def tlv_status(parts):
    """the 5C parts of one seq -> {tag: bytes}"""
    d, body = {}, b""
    for m in sorted(parts, key=lambda m: bytes.fromhex(m)[8]):
        body += bytes.fromhex(m)[10:-1]   # after F0 7D 52 54 51 01 5C seq part nparts
    i = 0
    while i + 2 <= len(body):
        t, n = body[i], body[i + 1]
        d[t] = body[i + 2:i + 2 + n]; i += 2 + n
    return d


def num(v):
    r = 0
    for x in v or b"":
        r = r << 7 | x
    return r


def drawn_x(msgs):
    """the framebuffer the 38s since a mark leave (each rect: 38 <ver> <seq> <c0> <page> <ncols> <npages> <packed>, one
    byte a pixel column of that page, 7 -> 8 packed): the x columns with any pixel set"""
    fb = {}
    for m in msgs:
        b = bytes.fromhex(m)
        if len(b) < 11 or b[4] != 0x38:
            continue
        c0, pg, nc, pk = b[7], b[8], b[9], b[11:-1]
        raw, i = [], 0
        while i < len(pk):
            hi, g = pk[i], pk[i + 1:i + 8]
            raw += [x | ((hi >> j) & 1) << 7 for j, x in enumerate(g)]; i += 1 + len(g)
        for k, v in enumerate(raw[:nc * 8]):
            fb[(c0 * 8 + k, pg)] = v
    return {x for (x, _), v in fb.items() if v}


card = os.path.join(A.outdir, "card.img")
subprocess.run([os.path.join(EMU, "tools", "mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
env = dict(os.environ, CARD=card, UART=os.path.join(A.outdir, "uart.log"), GADGET_PORT="", WATCHDOG="off",
           HTTP_PORT=str(HTTP), LINK="", A4_LINK="", DT_LINK="", RYTM2_LINK="")
for b in BOXES:
    env[b["env"]] = "unix:" + b["sock"]
if A.pair == "rytm-rytm2":
    env.update(RYTM_UID="0x" + UIDS[0], RYTM2_UID="0x" + UIDS[1])
plug(first, 0)
qemu = subprocess.Popen([os.path.join(EMU, "run-sidecar.sh"), A.kernel,
                         f"sdport=0 display=0 bench=0 paircode={PAIRCODE} scrtest=1"], env=env,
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
    plug(second, 1 << 20)

    def both_in():
        try:
            s = status()
            return s if all(s.get("slots", [{}] * 2)[i].get("box") and (s["slots"][i].get("hello") or not BOXES[i]["hello"])
                            for i in (0, 1)) else None
        except Exception:
            return None
    st = wait_for(both_in, 120, 2)
    check("both boxes in their slots (first 0, second 1)", bool(st))
    if not st:
        raise SystemExit
    m0 = {b["key"]: mark(b) for b in BOXES}
    for b in BOXES:
        open(b["go"], "w").close()
    log("companions go (35 caps 0x13, the STORE session)")

    # ---- the hellos with bit 4: 58 unsolicited on each box's own link, /status per box
    ids = {}
    for b in BOXES:
        lst = wait_for(lambda: [clients58(m) for m in ops(rx(b, m0[b["key"]]), "510158")], 30)
        un = [c for c in lst if c and c[0] == 0x7F]
        sc = [i for i, n in (un[-1][1] if un else []) if n == "SCRTEST"]
        ids[b["key"]] = sc[0] if sc else None
        check(f"{b['key']} ({b['box']}): 58 7F unsolicited on its link lists SCRTEST", bool(sc), json.dumps(un[-1:] if un else lst))
    time.sleep(3)
    st = status()
    json.dump(st, open(os.path.join(A.outdir, "status-hello.json"), "w"), indent=1)
    for b in BOXES:
        s = scr(st, b["slot"])
        check(f"/status boxes[{b['slot']}].screen: stack true, registered 1, caps 19",
              s.get("stack") is True and s.get("registered") == 1 and s.get("caps") == 19, json.dumps(s))

    # the pairing popup each box's hello brought (30 s, over any page) would draw over the frames and take the keys: pair
    # now, which takes it off; /pair/show later still shows it (a request without the token is an unpaired one)
    s, body = http("/pair", data=urllib.parse.urlencode({"code": PAIRCODE, "name": "s8h-gate", "remember": "0"}))
    check("POST /pair with the fixed code: paired (the hellos' popup off)", s == 200 and json.loads(body).get("ok") is True, f"({s})")
    time.sleep(2)

    # ---- 1B SCRKEYS
    for b in BOXES:
        send(b, 0x51, 1, 0x1B, b["keys"], 1)
    time.sleep(2)
    st = status()
    for b in BOXES:
        check(f"1B: /status boxes[{b['slot']}].screen.keys {b['keys']}, panel {b['box']}",
              scr(st, b["slot"]).get("keys") == b["keys"] and scr(st, b["slot"]).get("panel") == b["box"],
              json.dumps(scr(st, b["slot"])))

    # ---- 18 SCRLIST, a seq a box
    mk = {b["key"]: mark(b) for b in BOXES}
    seqs = {"a": 0x11, "b": 0x22}
    for b in BOXES:
        send(b, 0x51, 1, 0x18, seqs[b["key"]])
    time.sleep(3)
    for b in BOXES:
        got = [clients58(m) for m in ops(rx(b, mk[b["key"]]), "510158")]
        mine = [c for c in got if c and c[0] == seqs[b["key"]]]
        other = [c for c in got if c and c[0] == seqs["b" if b["key"] == "a" else "a"]]
        check(f"18: {b['key']} gets 58 seq {seqs[b['key']]:#x} listing SCRTEST, not the other box's seq",
              bool(mine) and any(n == "SCRTEST" for _, n in mine[0][1]) and not other, json.dumps(got))

    # ---- 1C STATUS, all groups
    mk = {b["key"]: mark(b) for b in BOXES}
    sq = {"a": 0x31, "b": 0x42}
    for b in BOXES:
        send(b, 0x51, 1, 0x1C, sq[b["key"]], 7)
    time.sleep(4)
    for b in BOXES:
        o = second if b is first else first
        mine = [m for m in ops(rx(b, mk[b["key"]]), "51015c") if bytes.fromhex(m)[7] == sq[b["key"]]]
        theirs = [m for m in ops(rx(b, mk[b["key"]]), "51015c") if bytes.fromhex(m)[7] == sq[o["key"]]]
        n = bytes.fromhex(mine[0])[9] if mine else 0
        check(f"1C: {b['key']} gets all {n} 5C parts of its seq, none of the other box's",
              bool(mine) and len(mine) == n and not theirs, f"({len(mine)} of {n}, {len(theirs)} foreign)")
        d = tlv_status(mine)
        uid = d.get(0x04, b"").decode(errors="replace").lower()
        log(f"status reply {b['key']}:", {hex(k): v.hex() for k, v in d.items()})
        check(f"1C {b['key']}: slot {b['slot']}, type {b['keys']}, project {b['name']}",
              num(d.get(0x01)) == b["slot"] and 0x01 in d and num(d.get(0x03)) == b["keys"]
              and d.get(0x05, b"").decode(errors="replace") == b["name"],
              f"(slot {num(d.get(0x01))} type {num(d.get(0x03))} project {d.get(0x05)})")
        if "uid" in b:
            check(f"1C {b['key']}: UID {b['uid']}", uid == b["uid"], f"({uid})")
        ou = d.get(0x21, b"").decode(errors="replace").lower()
        check(f"1C {b['key']}: the other box's type {o['keys']}, link up, project {o['name']}",
              num(d.get(0x20)) == o["keys"] and num(d.get(0x22)) == 1 and d.get(0x23, b"").decode(errors="replace") == o["name"]
              and ("uid" not in o or o["uid"].endswith(ou) and ou), f"(type {num(d.get(0x20))} link {num(d.get(0x22))} "
              f"project {d.get(0x23)} uid tail {ou})")

    # ---- 19 SCRTOP SCRTEST on the first box
    mk = {b["key"]: mark(b) for b in BOXES}
    send(first, 0x51, 1, 0x19, ids["a"] if ids["a"] is not None else 0)
    time.sleep(3)
    fa, fb = rx(first, mk["a"]), rx(second, mk["b"])
    ca = drawn_x(fa)
    check("19 on a: its link gets 37 mask, 38 tiles and 39 commit", bool([m for m in fa if m[8:10] == "37"]) and
          bool([m for m in fa if m[8:10] == "38"]) and bool([m for m in fa if m[8:10] == "39"]),
          f"({sum(m[8:10] == '37' for m in fa)} 37, {sum(m[8:10] == '38' for m in fa)} 38, {sum(m[8:10] == '39' for m in fa)} 39)")
    check("19 on a: its frame is slot 0's (pixels set in x 0..63 only, all of them)", ca == set(range(0, 64)),
          f"(x {min(ca) if ca else None}..{max(ca) if ca else None}, {len(ca)} columns)")
    check("19 on a: b's link gets no 38", not [m for m in fb if m[8:10] == "38"], f"({sum(m[8:10] == '38' for m in fb)})")
    st = status()
    check("/status: a's top is SCRTEST's id, client SCRTEST; b's top -1",
          scr(st, 0).get("top") == ids["a"] and scr(st, 0).get("client") == "SCRTEST" and scr(st, 1).get("top") == -1,
          json.dumps([scr(st, 0), scr(st, 1)]))

    # ---- a key from the first box reaches its client only
    send(first, 0x31, 1, 0, 0x44, 1); send(first, 0x31, 1, 0, 0x44, 0)
    time.sleep(2)
    st = status()
    check("31 YES from a: testKeys a 1, b 0", scr(st, 0).get("testKeys") == 1 and scr(st, 1).get("testKeys") == 0,
          f"({scr(st, 0).get('testKeys')}, {scr(st, 1).get('testKeys')})")

    # ---- the second box's page too: both open at once
    mk = {b["key"]: mark(b) for b in BOXES}
    send(second, 0x51, 1, 0x19, ids["b"] if ids["b"] is not None else 0)
    time.sleep(3)
    cb = drawn_x(rx(second, mk["b"]))
    check("19 on b: its frame on its link is slot 1's (pixels set in x 64..127 only, all of them)", cb == set(range(64, 128)),
          f"(x {min(cb) if cb else None}..{max(cb) if cb else None}, {len(cb)} columns)")
    check("19 on b: a's link gets no 38", not [m for m in rx(first, mk["a"]) if m[8:10] == "38"],
          f"({sum(m[8:10] == '38' for m in rx(first, mk['a']))})")
    st = status()
    check("/status: both tops SCRTEST", scr(st, 0).get("top") == ids["a"] and scr(st, 1).get("top") == ids["b"],
          json.dumps([scr(st, 0).get("top"), scr(st, 1).get("top")]))
    send(second, 0x31, 1, 0, 0x45, 1); send(second, 0x31, 1, 0, 0x45, 0)
    time.sleep(2)
    st = status()
    check("31 NO from b: testKeys a 1, b 1", scr(st, 0).get("testKeys") == 1 and scr(st, 1).get("testKeys") == 1,
          f"({scr(st, 0).get('testKeys')}, {scr(st, 1).get('testKeys')})")

    # ---- a box page over the first box's Pi page (19 7F), then its entry closed (1A)
    send(first, 0x51, 1, 0x19, 0x7F)
    time.sleep(2)
    mk = {b["key"]: mark(b) for b in BOXES}
    time.sleep(4)
    fa, fb = rx(first, mk["a"]), rx(second, mk["b"])
    st = status()
    check("19 7F on a: its top -1", scr(st, 0).get("top") == -1, json.dumps(scr(st, 0)))
    check("19 7F on a: no 38 or 3C to a afterwards", not [m for m in fa if m[8:10] in ("38", "3c")],
          f"({[m[8:10] for m in fa][:10]})")
    check("b still open: 3C keepalives on b's link", sum(m[8:10] == "3c" for m in fb) >= 2, f"({sum(m[8:10] == '3c' for m in fb)})")
    send(first, 0x51, 1, 0x1A, ids["a"] if ids["a"] is not None else 0)
    time.sleep(2)
    st = status()
    check("1A on a: its client still registered, stack still on", scr(st, 0).get("registered") == 1 and scr(st, 0).get("stack") is True,
          json.dumps(scr(st, 0)))

    # ---- the pairing popup on both screens (over b's open page)
    st = status()
    p0 = [scr(st, s).get("popups", 0) for s in (0, 1)]
    mk = {b["key"]: mark(b) for b in BOXES}
    s, body = http("/pair/show", data="")
    log("POST /pair/show:", s, body[:120])
    time.sleep(4)
    st = status()
    p1 = [scr(st, s).get("popups", 0) for s in (0, 1)]
    ra, rb = rx(first, mk["a"]), rx(second, mk["b"])
    check("pair/show: a 36 splash on a's link (no page open there)", any(m[8:10] == "36" for m in ra),
          f"({sum(m[8:10] == '36' for m in ra)})")
    check("pair/show: drawn over b's open page (38 tiles and a 39 commit on b's link)",
          any(m[8:10] == "38" for m in rb) and any(m[8:10] == "39" for m in rb),
          f"({sum(m[8:10] == '38' for m in rb)} 38, {sum(m[8:10] == '39' for m in rb)} 39)")
    check("pair/show: /status popups up on both boxes", p1[0] > p0[0] and p1[1] > p0[1], f"({p0} -> {p1})")
    send(second, 0x51, 1, 0x19, 0x7F); send(second, 0x51, 1, 0x1A, ids["b"] if ids["b"] is not None else 0)
    time.sleep(2)

    # ---- the second box leaves and comes back
    unplug(second)
    time.sleep(10)
    st = status()
    check("b left: a's screen untouched (registered 1, stack true)", scr(st, 0).get("registered") == 1 and scr(st, 0).get("stack") is True,
          json.dumps(scr(st, 0)))
    mb = mark(second)
    os.unlink(second["go"])   # its companion waits for the slot again before its hello
    plug(second, 1 << 20)
    back = wait_for(lambda: (lambda s: s if s.get("slots", [{}] * 2)[1].get("box") and (s["slots"][1].get("hello") or not second["hello"])
                             else None)(status()), 90, 2)
    check("b back in slot 1", bool(back))
    open(second["go"], "w").close()
    lst = wait_for(lambda: [c for c in (clients58(m) for m in ops(rx(second, mb), "510158")) if c and c[0] == 0x7F], 90, 2)
    check("b back: its new hello gets 58 7F listing SCRTEST again", bool(lst) and any(n == "SCRTEST" for _, n in lst[-1][1]),
          json.dumps(lst[-1:] if lst else []))
    st = wait_for(lambda: (lambda s: s if scr(s, 1).get("stack") else None)(status()), 30, 2) or status()
    check("b back: /status boxes[1].screen stack true, registered 1", scr(st, 1).get("stack") is True and scr(st, 1).get("registered") == 1,
          json.dumps(scr(st, 1)))
    json.dump(st, open(os.path.join(A.outdir, "status-end.json"), "w"), indent=1)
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
    "\n".join(l for l in uart.splitlines() if re.search(r"scrtest|screen|rui|pair|device: |slot", l, re.I)) + "\n")
log("RESULT", "PASS" if not fails else "FAIL", f"({len(fails)} failed)")
for f in fails:
    log("  failed:", f)
sys.exit(1 if fails else 0)
