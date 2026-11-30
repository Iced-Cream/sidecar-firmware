#!/usr/bin/env python3
"""usbnet_gate.py: the QEMU gate of the USB-C network (CDC-NCM, docs/usb-network.md) on the generic two-box engine.

sidecar-emu (branch ncm-host: hw/usb/dwc2-gadget-ncm.c, run-sidecar.sh NCM_HTTP_PORT) boots KERNEL on raspi4b with the
USB-C gadget on. With NCM_HTTP_PORT its built-in host acts as a computer whose NCM driver takes the link: the Pi's
172.31.77.1:80 is forwarded to 127.0.0.1:NCM over a user-mode network (the computer 172.31.77.2); the Ethernet's
10.0.2.15:80 stays on 127.0.0.1:ETH. The boxes are companion_stub.py links (tools/emu), both linked at boot (replug:
the A4 alone, the Rytm later), a fixed pairing code. Cases, each precondition judged before what depends on it:

  fallback  no NCM driver on the computer side: net=auto waits usbwait s, then Ethernet as before; /status net
            "ethernet", usbNet function true, link false, not trusted.
  usb       net=auto, a card holding the remembered pair (/.sidecar/usbpair.txt "R c0ffee01 A c0ffee02"): the two-box
            device at boot; net=auto takes the USB-C network ("network: USB-C 172.31.77.1/24"); the Ethernet forward
            gets nothing; over the cable: /status net "usb", usbNet link true, the two-box device (usbpair twoBox, both
            functions on slots); /ws: hello proto 2 slots 2, sub boxes/box/clock gives box@0 and box@1 with each slot's
            box, an auth with a token no pairing gave taken and a cmd per box answered ok (the cable is trusted), GET /fs/ls served with an X-Sidecar-Auth header of any value and refused without one; /pair/status trusted;
            /status usbNet trusted.
  untrusted usbtrust=0, otherwise usb: /status usbNet trusted false; that auth refused, a cmd with no session refused, GET /fs/ 401; a session from POST /pair with the
            fixed code, then the same cmd ok.
  lan       net=lan with the NCM driver there: the cable is told "not connected"; /status (Ethernet) net "ethernet",
            usbNet setting lan, not trusted; the cable's forward gets nothing.
  replug    net=usb, no remembered pair: the one-box device with the A4; /ws over the cable; then the Rytm: the pair
            made and USB-C replugged as the two-box device (usbpair replugs 1); the cable's /ws and /status come back
            on the new device (hello slots 2, box@0/box@1 as /status slots).

  tools/qemu/usbnet_gate.py KERNEL OUTDIR CASE [--emu PATH/TO/sidecar-emu]
Environment: CPUS (taskset list for QEMU), ETH_PORT (default 18610), NCM_PORT (18611), GADGET_PORT (18612), WEB_WAIT (300).
"""
import argparse, base64, json, os, re, select, signal, socket, struct, subprocess, sys, tempfile, time
import urllib.error, urllib.parse, urllib.request

P = argparse.ArgumentParser()
P.add_argument("kernel"); P.add_argument("outdir")
P.add_argument("case", choices=["fallback", "usb", "untrusted", "lan", "replug"])
P.add_argument("--emu", default=os.environ.get("SIDECAR_EMU", os.path.expanduser("~/src/se-ncm")))
A = P.parse_args()
HERE = os.path.dirname(os.path.abspath(__file__))
STUB = os.path.join(HERE, "..", "emu", "companion_stub.py")
EMU = os.path.join(A.emu, "sidecar")
ETH, NCM, GADGET = (int(os.environ.get(k, d)) for k, d in (("ETH_PORT", "18610"), ("NCM_PORT", "18611"), ("GADGET_PORT", "18612")))
WEB_WAIT = float(os.environ.get("WEB_WAIT", "300"))
PAIRCODE = "31415926"
NETS = {"eth": (ETH, "10.0.2.15"), "usb": (NCM, "172.31.77.1")}
os.makedirs(A.outdir, exist_ok=True)
SOCKS = tempfile.mkdtemp(prefix="usbnet-")
T0 = time.time()
LOG = open(os.path.join(A.outdir, "run.log"), "w")
fails = []


def log(*a):
    s = f"{time.time() - T0:7.1f} " + " ".join(str(x) for x in a)
    print(s, flush=True); LOG.write(s + "\n"); LOG.flush()


def check(what, ok, detail=""):
    log(("PASS " if ok else "FAIL ") + what, detail)
    if not ok:
        fails.append(f"{what} {detail}")
    return ok


A4 = dict(key="a4", env="A4_LINK", hello=3, rytm35=False, project="0000002a", name="PADS", record="A4!", box="a4", blk0=0)
RYTM = dict(key="rytm", env="LINK", hello=0, rytm35=True, project="00000101", name="BEATS", record="RYT", box="rytm", blk0=1 << 20)
BOXES = [A4, RYTM]
for b in BOXES:
    b["sock"] = os.path.join(SOCKS, b["key"] + ".sock"); b["go"] = b["sock"] + ".go"
    b["log"] = os.path.join(A.outdir, f"stub-{b['key']}.log")
stubs = {}


def plug(b):
    cmd = [sys.executable, STUB, "unix:" + b["sock"], "--go", b["go"], "--hello", str(b["hello"]), "--project", b["project"],
           "--name", b["name"], "--record", b["record"], "--blk0", str(b["blk0"])] + (["--rytm35"] if b["rytm35"] else [])
    stubs[b["key"]] = subprocess.Popen(cmd, stdout=open(b["log"], "a"), stderr=subprocess.STDOUT, start_new_session=True)
    log("plug", b["key"])


def http(net, path, data=None, token=None, t=10):
    """(status, body) of a request over the Ethernet forward or the cable's; (0, reason) when nothing answered"""
    port, host = NETS[net]
    h = {"Host": host, "Origin": f"http://{host}"}
    if token:
        h["X-Sidecar-Auth"] = token
    body = None
    if data is not None:
        body = urllib.parse.urlencode(data).encode()
        h["Content-Type"] = "application/x-www-form-urlencoded"
    r = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=body, headers=h)
    try:
        with urllib.request.urlopen(r, timeout=t) as a:
            return a.status, a.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()
    except Exception as e:
        return 0, repr(e).encode()


def status(net):
    s, b = http(net, "/status")
    return json.loads(b) if s == 200 else None


def wait_status(net, secs, cond=lambda d: True):
    end, d = time.time() + secs, None
    while time.time() < end and qemu.poll() is None:
        d = status(net)
        if d is not None and cond(d):
            return d
        time.sleep(2)
    return d


class Ws:
    def __init__(self, net, origin=None):
        port, host = NETS[net]
        self.s = socket.create_connection(("127.0.0.1", port), timeout=10)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f"GET /ws HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\nOrigin: {origin or 'http://' + host}\r\n\r\n").encode())
        head = b""
        while b"\r\n\r\n" not in head:
            c = self.s.recv(1)
            if not c:
                break
            head += c
        self.head = head.decode(errors="replace")
        self.code = int(self.head.split()[1]) if self.head.startswith("HTTP/") else 0
        self.buf, self.msgs, self.dead = b"", [], False
        self.f = open(os.path.join(A.outdir, "ws.jsonl"), "a")

    def send(self, obj):
        p = json.dumps(obj).encode()
        m = os.urandom(4)
        h = bytes([0x81]) + (bytes([0x80 | len(p)]) if len(p) < 126 else bytes([0x80 | 126]) + struct.pack(">H", len(p)))
        self.s.sendall(h + m + bytes(c ^ m[i & 3] for i, c in enumerate(p)))
        self.f.write(json.dumps({"t": round(time.time() - T0, 2), "out": obj}) + "\n"); self.f.flush()

    def pump(self, secs):
        end = time.time() + secs
        while time.time() < end and not self.dead:
            r, _, _ = select.select([self.s], [], [], max(0.0, min(0.2, end - time.time())))
            if r:
                try:
                    d = self.s.recv(65536)
                except OSError:
                    d = b""
                if not d:
                    self.dead = True; break
                self.buf += d
            while len(self.buf) >= 2:
                op, n, k = self.buf[0] & 0x0F, self.buf[1] & 0x7F, 2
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
                    m = os.urandom(4)
                    self.s.sendall(bytes([0x8A, 0x80 | len(p)]) + m + bytes(c ^ m[i & 3] for i, c in enumerate(p)))
                elif op == 8:
                    self.dead = True
                elif op == 1:
                    m = json.loads(p)
                    self.f.write(json.dumps({"t": round(time.time() - T0, 2), "in": m}) + "\n"); self.f.flush()
                    self.msgs.append((time.time() - T0, m))
                    if m.get("type") == "pub":
                        self.send({"type": "ack", "seq": m["seq"]})

    def reply(self, id, secs=30):   # QEMU under load: a reply can queue 10+ s behind pushes
        end = time.time() + secs
        while time.time() < end and not self.dead:
            for _, m in self.msgs:
                if m.get("type") == "reply" and m.get("id") == id:
                    return m
            self.pump(0.3)
        return None

    def last(self, topic):
        p = [m for _, m in self.msgs if m.get("type") == "pub" and m.get("topic") == topic]
        return p[-1] if p else None

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


def uart():
    p = os.path.join(A.outdir, "uart.log")
    return open(p, errors="replace").read() if os.path.exists(p) else ""


def ws_session(net, label, slots):
    """hello, sub, both slots' box pushed (each the box /status has in that slot): the per-box /ws over NET"""
    ws = Ws(net)
    if not check(f"{label}: /ws upgrade over the {net} forward taken (101)", ws.code == 101,
                 ws.head.splitlines()[0] if ws.head else "(no answer)"):
        return ws
    ws.pump(2)
    hello = next((m for _, m in ws.msgs if m.get("type") == "hello"), None)
    hp = (hello or {}).get("payload", {})
    check(f"{label}: hello proto 2, slots 2, box@0/box@1 listed", hp.get("proto") == 2 and hp.get("slots") == 2
          and all(t in (hp.get("topics") or []) for t in ("box@0", "box@1", "clock@0", "clock@1", "boxes")),
          json.dumps({k: hp.get(k) for k in ("proto", "slots", "topics")}))
    ws.send({"type": "sub", "id": 2, "payload": {"topics": ["boxes", "box", "clock"]}})
    r = ws.reply(2)
    check(f"{label}: sub answered with both slots' topics", bool(r) and r.get("ok") is True and
          all(t in (r.get("payload") or {}).get("topics", []) for t in ("box@0", "box@1", "boxes")), json.dumps(r)[:300])
    ws.pump(6)
    for k in (0, 1):
        want = (slots[k] or {}).get("uid") if k < len(slots) else None
        m = ws.last(f"box@{k}")
        p = (m or {}).get("payload", {})
        check(f"{label}: box@{k} pushed with slot {k}'s box (UID {want})", bool(m) and m.get("box") == k and want is not None
              and p.get("uid") == want, json.dumps(m)[:300])
    return ws


# ---- the card: the remembered pair for usb/untrusted/lan (the bench's), none for replug/fallback
card = os.path.join(A.outdir, "card.img")
subprocess.run([os.path.join(EMU, "tools", "mkcard.sh"), card], check=True, stdout=subprocess.DEVNULL)
menv = dict(os.environ, MTOOLS_SKIP_CHECK="1")
subprocess.run(["mmd", "-i", card + "@@1M", "::/.sidecar"], env=menv, capture_output=True)
if A.case in ("usb", "untrusted", "lan"):
    pf = os.path.join(SOCKS, "usbpair.txt")
    open(pf, "w").write("R c0ffee01 A c0ffee02\n")
    subprocess.run(["mcopy", "-o", "-i", card + "@@1M", pf, "::/.sidecar/usbpair.txt"], env=menv, check=True)

words = f"sdport=0 display=0 bench=0 paircode={PAIRCODE} " + {
    "fallback": "", "usb": "", "untrusted": "usbtrust=0", "lan": "net=lan", "replug": "net=usb"}[A.case]
env = dict(os.environ, CARD=card, UART=os.path.join(A.outdir, "uart.log"), GADGET_PORT=str(GADGET), WATCHDOG="off",
           HTTP_PORT=str(ETH), NCM_HTTP_PORT="" if A.case == "fallback" else str(NCM), LINK="", A4_LINK="", DT_LINK="",
           RYTM2_LINK="", EXTRA="-d guest_errors,unimp -D " + os.path.join(A.outdir, "qemu.log"))
for b in BOXES:
    env[b["env"]] = "unix:" + b["sock"]
plug(A4)
if A.case != "replug":
    plug(RYTM)
qemu = subprocess.Popen([os.path.join(EMU, "run-sidecar.sh"), A.kernel, words.strip()], env=env,
                        stdout=open(os.path.join(A.outdir, "qemu.out"), "w"), stderr=subprocess.STDOUT, start_new_session=True)
log("qemu started:", A.case, "| words:", words.replace(PAIRCODE, "<fixed>"), "| eth", ETH, "ncm", NCM, "gadget", GADGET)
try:
    if A.case in ("fallback", "lan"):
        d = wait_status("eth", WEB_WAIT)
        check("/status over Ethernet answers (web up)", d is not None)
        if d is None:
            raise SystemExit
        check("/status engine generic", d.get("engine") == "generic", str(d.get("engine")))
        u = d.get("usbNet") or {}
        check('/status net "ethernet"', d.get("net") == "ethernet", str(d.get("net")))
        if A.case == "fallback":
            check("/status usbNet: the function in the device, the link not taken, not trusted", u.get("function") is True
                  and u.get("link") is False and u.get("trusted") is False, json.dumps(u))
        else:
            check("/status usbNet: the function in the device, not trusted (net=lan)", u.get("function") is True
                  and u.get("trusted") is False and u.get("setting") == "lan", json.dumps(u))
        t = uart()
        if A.case == "fallback":
            check("log: net=auto saw a computer with no USB network driver",
                  "no USB network driver started" in t, "")
        else:
            check("log: the network is Ethernet (net=lan)", "(Ethernet; link comes up by itself)" in t)
            s, b = http("usb", "/status", t=5)
            check("the cable's forward gets no answer (the stack is not on USB-C)", s == 0, b[:120].decode(errors="replace"))
    else:
        d = wait_status("usb", WEB_WAIT, lambda d: A.case != "replug" or any((s or {}).get("box") for s in d.get("slots") or []))
        check("/status over the cable answers (web up on 172.31.77.1)", d is not None)
        if d is None:
            raise SystemExit
        t = uart()
        check("log: network: USB-C 172.31.77.1/24", "network: USB-C 172.31.77.1/24" in t,
              next((l for l in t.splitlines() if "network:" in l), ""))
        check("/status engine generic", d.get("engine") == "generic", str(d.get("engine")))
        u = d.get("usbNet") or {}
        check('/status net "usb", usbNet function and link', d.get("net") == "usb" and u.get("function") is True
              and u.get("link") is True, json.dumps({"net": d.get("net"), "usbNet": u}))
        s, b = http("eth", "/status", t=5)
        check("the Ethernet forward gets no answer (the stack is on USB-C)", s == 0, b[:120].decode(errors="replace"))

        if A.case in ("usb", "untrusted"):
            d = wait_status("usb", 120, lambda d: all((s or {}).get("box") for s in (d.get("slots") or [None, None])[:2]))
            sl = (d or {}).get("slots") or []
            check("both boxes in slots 0 and 1 (the A4 and the Rytm, by UID)", len(sl) >= 2 and
                  sorted([(sl[0] or {}).get("uid"), (sl[1] or {}).get("uid")]) == ["c0ffee01", "c0ffee02"],
                  json.dumps([(x or {}).get("uid") for x in sl]))
            up = (d or {}).get("usbpair") or {}
            check("the two-box device from the remembered pair, no replug", up.get("twoBox") is True and up.get("replugs") == 0,
                  json.dumps(up))
            for bx in BOXES:
                open(bx["go"], "w").close()
            ws = ws_session("usb", "cable", sl)
            # a /ws session takes commands after an auth message (docs/web-ws.md); on the trusted cable any token passes
            ws.send({"type": "auth", "id": 9, "payload": {"token": "0" * 32}})
            r9 = ws.reply(9)
            ws.send({"type": "cmd", "id": 10, "payload": {"c": "clock", "box": 1}})
            r1 = ws.reply(10)
            ws.send({"type": "cmd", "id": 11, "payload": {"c": "clock", "box": 0}})
            r0 = ws.reply(11)
            # GET /fs/ls: gated; a refusal is HTTP 200 with "401 ..." (Circle's error pages carry no message). On the
            # trusted cable the X-Sidecar-Auth header must still be there (any value; the page sends "usb")
            sf, bf = http("usb", "/fs/ls?path=/", token="usb")
            sn, bn = http("usb", "/fs/ls?path=/")
            refused = lambda s, b: s in (0, 401) or b[:3] == b"401" or b'"code":401' in b[:80]
            sp, bp = http("usb", "/pair/status")
            pst = json.loads(bp) if sp == 200 else {}
            if A.case == "usb":
                check("trusted cable: auth with a token no pairing gave taken", bool(r9) and r9.get("ok") is True, json.dumps(r9))
                check("trusted cable: cmd box 1 and box 0 ok with no session", bool(r1) and r1.get("ok") is True
                      and bool(r0) and r0.get("ok") is True, json.dumps([r1, r0])[:300])
                check("trusted cable: GET /fs/ls with the header (any value) served", sf == 200 and not refused(sf, bf), f"HTTP {sf} {bf[:60]!r}")
                check("trusted cable: GET /fs/ls without the header refused", refused(sn, bn), f"HTTP {sn} {bn[:60]!r}")
                check("trusted cable: /pair/status trusted true", pst.get("trusted") is True, json.dumps(pst))
                check("/status usbNet trusted", (d.get("usbNet") or {}).get("trusted") is True, json.dumps(d.get("usbNet")))
            else:
                check("/status usbNet not trusted (usbtrust=0)", (d.get("usbNet") or {}).get("trusted") is False,
                      json.dumps(d.get("usbNet")))
                check("usbtrust=0: auth with a token no pairing gave refused (401)", bool(r9) and r9.get("ok") is False, json.dumps(r9))
                check("usbtrust=0: cmd with no session refused", bool(r1) and r1.get("ok") is False, json.dumps(r1)[:300])
                check("usbtrust=0: GET /fs/ls with a header but no session refused", refused(sf, bf), f"HTTP {sf} {bf[:60]!r}")
                check("usbtrust=0: /pair/status trusted false", pst.get("trusted") is False, json.dumps(pst))
                s, b = http("usb", "/pair", data={"code": PAIRCODE, "name": "usbnet-gate", "remember": "0"})
                tok = (json.loads(b) if s == 200 else {}).get("token", "")
                check("usbtrust=0: POST /pair with the fixed code gives a session token", bool(tok), f"HTTP {s}")
                ws.send({"type": "auth", "id": 12, "payload": {"token": tok}})
                ra = ws.reply(12)
                ws.send({"type": "cmd", "id": 13, "payload": {"c": "clock", "box": 0}})
                r = ws.reply(13)
                check("usbtrust=0: with the session, cmd box 0 ok", bool(ra) and ra.get("ok") is True and bool(r)
                      and r.get("ok") is True, json.dumps([ra, r])[:300])
            ws.pump(3)
            check("/ws over the cable still open", not ws.dead)
            ws.close()
        else:  # replug
            up = d.get("usbpair") or {}
            check("the one-box device with the A4 alone, no replug yet", up.get("twoBox") is False and up.get("replugs") == 0,
                  json.dumps(up))
            ws = Ws("usb")
            check("one box: /ws over the cable taken (101)", ws.code == 101, ws.head.splitlines()[0] if ws.head else "")
            ws.pump(2)
            plug(RYTM)
            t_plug = time.time()
            ws.pump(20)
            log("old /ws after the Rytm:", "closed" if ws.dead else "open")
            d = wait_status("usb", 120, lambda d: (d.get("usbpair") or {}).get("replugs") == 1 and
                            all((s or {}).get("box") for s in (d.get("slots") or [None, None])[:2]))
            up = (d or {}).get("usbpair") or {}
            check("the Rytm: the pair made, replugged as the two-box device", up.get("twoBox") is True and up.get("replugs") == 1,
                  json.dumps(up))
            u = (d or {}).get("usbNet") or {}
            check("after the replug: /status over the cable, usbNet link up again", d is not None and u.get("link") is True,
                  f"{time.time() - t_plug:.0f} s after the plug; {json.dumps(u)}")
            ws.close()
            for bx in BOXES:
                open(bx["go"], "w").close()
            ws = ws_session("usb", "after the replug", (d or {}).get("slots") or [])
            ws.close()
        st = status("usb")
        if st:
            json.dump(st, open(os.path.join(A.outdir, "status-end.json"), "w"), indent=1)
            log("usbNet at the end:", json.dumps(st.get("usbNet")))
finally:
    if qemu.poll() is None:
        os.killpg(qemu.pid, signal.SIGTERM)
        try:
            qemu.wait(timeout=20)
        except subprocess.TimeoutExpired:
            os.killpg(qemu.pid, signal.SIGKILL); qemu.wait()
    else:
        log("QEMU had already exited:", qemu.returncode, open(os.path.join(A.outdir, "qemu.out")).read()[-300:])
    for p in stubs.values():
        try:
            os.killpg(p.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
t = uart()
bad = [l for l in t.splitlines() if re.search(r"panic|assert", l, re.I)]
check("no panic/assert in the UART log", not bad, bad[0][:200] if bad else "")
check("one engine boot (no watchdog reset)", len(re.findall(r"==== rytm-pi engine ==== ", t)) <= 1,
      str(len(re.findall(r"==== rytm-pi engine ==== ", t))))
open(os.path.join(A.outdir, "uart-picked.log"), "w").write(
    "\n".join(l for l in t.splitlines() if re.search(r"network|usbnet|usbpair|gadget|ws:|dhcp", l, re.I)) + "\n")
log("RESULT", A.case, "PASS" if not fails else "FAIL", f"({len(fails)} failed)")
for f in fails:
    log("  failed:", f)
sys.exit(1 if fails else 0)
