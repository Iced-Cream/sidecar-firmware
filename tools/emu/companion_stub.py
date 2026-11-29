#!/usr/bin/env python3
"""companion_stub.py: a box with a companion mod, for the emulator's two-box gates (sidecar-emu usb-rytm / usb-a4 links).

sidecar-emu's sidecar/tools/stublink.py (the Overbridge link server: audio blocks, USB MIDI frames) plus what a box's
companion sends the Pi over its USB MIDI once the gate says go (the file GO exists): the Rytm's hello (35, --rytm35), a
51 STORE session (00 HELLO with --project, 04 NAME, 02 WRITE of --record into scope 3, 01 READ of it back) and a lock set
(10 SET set 0 on track 1 into processor slot 0 param 0, 11 BASE, 12 LOCK on step 2), then the box's step clock: a 2C tick
every 125 ms (120 BPM 16ths) on track 1, steps 0..15, trig flag set, blocks on the box's own count (--blk0 apart per box).
Every SysEx the Pi sends back is logged as "RX <hex>" (the gate reads the log). Port 7 bits only; nothing of a box's
firmware here.
With --web NAME --web-file FILE (S8j): after the script, the companion offers FILE as its mod NAME's web bundle (51 26
WEB OFFER, owner --web-owner); on 7C WEB SEND it uploads it over BULK kind 2 (2C OPEN with the hash, 2D CHUNKs, 2E COMMIT).

--caps sets the caps byte of that 35 hello (default 3: 36 understood, 16 send FX tables; 19 adds bit 4, the S8h screen
stack); --screen36 sends that hello as 36, as a box other than the Rytm does (core/device translate: a non-Rytm box's
35 is dropped, its 36 becomes its screen's 35). --cmd FILE: each line appended to FILE (hex bytes, one whole MIDI message) is sent to the Pi as it comes, from
the moment the host link is up (the S8h and MIDI bridge gates drive a box so).

  companion_stub.py unix:PATH --go FILE [--hello ID] [--rytm35] [--caps N] [--screen36] [--cmd FILE] --project HEX --name NAME
      --record TEXT [--blk0 N] [--web NAME --web-file FILE [--web-owner N]]
"""
import argparse, hashlib, math, os, socket, struct, sys, threading, time

P = argparse.ArgumentParser()
P.add_argument("where")
P.add_argument("--go", required=True)
P.add_argument("--hello", type=int, default=0)   # the box's device hello id (3 the A4); 0 none (a stock Rytm)
P.add_argument("--rytm35", action="store_true")
P.add_argument("--project", required=True)
P.add_argument("--name", required=True)
P.add_argument("--record", required=True)
P.add_argument("--blk0", type=int, default=0)
P.add_argument("--caps", type=int, default=3)
P.add_argument("--screen36", action="store_true")
P.add_argument("--cmd")
P.add_argument("--web", default="")
P.add_argument("--web-file", default="")
P.add_argument("--web-owner", type=int, default=5)
A = P.parse_args()
WEB = open(A.web_file, "rb").read() if A.web else b""
WEB_SEND = threading.Event()   # the reader saw 7C WEB SEND (or a 6F busy: open again)
WEB_ANS = []                   # the BULK answers to the upload's OPEN: 0x6C WANT or 0x6F REFUSED (with its code)
PROJECT = int(A.project, 16)


def sx(*body):
    return bytes([0xF0, 0x7D, 0x52, 0x54] + [b for x in body for b in (x if isinstance(x, (list, bytes)) else [x])] + [0xF7])


def p5(p):
    return [p >> 28 & 0x0F, p >> 21 & 0x7F, p >> 14 & 0x7F, p >> 7 & 0x7F, p & 0x7F]


def pack7(d):
    out = []
    for i in range(0, len(d), 7):
        g = d[i:i + 7]
        out.append(sum(((b >> 7) & 1) << k for k, b in enumerate(g)))
        out += [b & 0x7F for b in g]
    return out


REC = A.record.encode()
SCRIPT = ([sx(0x36 if A.screen36 else 0x35, 1, 0, 100, A.caps & 0x7F)] if A.rytm35 else []) + [
    sx(0x51, 1, 0x00, p5(PROJECT)),                                                  # HELLO <project>
    sx(0x51, 1, 0x04, p5(PROJECT), len(A.name), list(A.name.encode())),              # NAME
    sx(0x51, 1, 0x02, 1, 3, 0, len(REC), 0, 0, pack7(REC)),                          # WRITE seq 1 scope 3
    sx(0x51, 1, 0x10, 0, 1, 0, 0, 1),                                                # lock SET 0: track 1, slot 0, p 0
    sx(0x51, 1, 0x11, 0, 0, 1, 0, 10),                                               # BASE 10
    sx(0x51, 1, 0x12, 0, 2, 0, 0, 77),                                               # LOCK step 2 = 77
    sx(0x51, 1, 0x01, 2, 3, 0, 0, 1),                                                # READ seq 2 scope 3 handle 1
]

if A.where.startswith("unix:"):
    path = A.where[5:]
    if os.path.exists(path):
        os.unlink(path)
    srv = socket.socket(socket.AF_UNIX); srv.bind(path)
else:
    srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); srv.bind(("127.0.0.1", int(A.where)))
srv.listen(1)
lock = threading.Lock()


def send_midi(c, m):
    with lock:
        c.sendall(b"M" + struct.pack("<H", len(m)) + m)


def reader(c):
    buf, sysex = b"", None

    def need(n):
        nonlocal buf
        while len(buf) < n:
            d = c.recv(65536)
            if not d:
                raise EOFError
            buf += d
        r, buf = buf[:n], buf[n:]
        return r
    try:
        while True:
            k = need(1)
            if k == b"H":
                h = need(2)
                with lock:
                    c.sendall(b"H\x01" + bytes([h[1] & 1]))
            elif k == b"A":
                n = struct.unpack("<I", need(4))[0]; need(n * 48)
            elif k == b"M":
                n = struct.unpack("<H", need(2))[0]
                for b in need(n):
                    if b == 0xF0:
                        sysex = [b]
                    elif sysex is not None and b < 0xF8:
                        sysex.append(b)
                        if b == 0xF7:
                            print("RX", bytes(sysex).hex(), flush=True)
                            if len(sysex) > 7 and sysex[4] == 0x51 and sysex[6] == 0x7C:
                                WEB_SEND.set()
                            if A.web and len(sysex) > 9 and sysex[4] == 0x51 and sysex[6] in (0x6C, 0x6F) and sysex[7] == 22:
                                WEB_ANS.append((sysex[6], sysex[9]))
                            sysex = None
            else:
                print("bad", k, flush=True); return
    except (EOFError, OSError):
        pass


while True:
    c, _ = srv.accept(); print("host connected", flush=True)
    threading.Thread(target=reader, args=(c,), daemon=True).start()
    with lock:
        c.sendall(b"N" + struct.pack("<I", 512))
    t0, sent, said_hello, script_at, nxt_tick, step, blk = time.time(), 0, False, None, None, 0, A.blk0
    cmd_at = os.path.getsize(A.cmd) if A.cmd and os.path.exists(A.cmd) else 0   # only lines written from now on
    try:
        while True:
            time.sleep(0.005)
            now = time.time()
            due = int((now - t0) * 48000) - sent
            if due > 0:   # the box's audio, as stublink: 1 kHz on MAIN
                fr = b"".join(struct.pack("<12i", *([int(1e9 * math.sin(2 * math.pi * 1000 * (sent + i) / 48000))] * 2 + [0] * 10))
                              for i in range(due))
                with lock:
                    c.sendall(b"R" + struct.pack("<I", due) + fr + b"N" + struct.pack("<I", due))
                sent += due
            if A.hello and not said_hello and now - t0 > 6:
                said_hello = True
                send_midi(c, bytes([0xF0, 0x7D, 0x52, 0x54, 0x4F, 0x01, A.hello >> 7, A.hello & 0x7F, 0x01, 0xF7]))
                print("sent hello", flush=True)
            if script_at is None and os.path.exists(A.go):
                script_at = now; print("go", flush=True)
                for m in SCRIPT:
                    send_midi(c, m); print("TX", m.hex(), flush=True); time.sleep(0.3)
                nxt_tick = time.time() + 1.0
                if A.web:   # the mod's web bundle: OFFER by hash (7B READY, or 7C SEND: then the upload below)
                    h = hashlib.sha256(WEB).digest()
                    name8 = list(A.web.encode()[:8]) + [0] * (8 - len(A.web[:8]))
                    send_midi(c, sx(0x51, 1, 0x26, 21, A.web_owner, pack7(h), p5(len(WEB)), name8))
                    print("TX web offer", A.web, len(WEB), flush=True)
            if A.cmd and os.path.exists(A.cmd) and os.path.getsize(A.cmd) > cmd_at:
                with open(A.cmd) as f:
                    f.seek(cmd_at); new = f.read()
                done = new.rfind("\n") + 1   # whole lines only
                cmd_at += done
                for line in new[:done].split("\n"):
                    if line.strip():
                        m = bytes.fromhex(line.strip()); send_midi(c, m); print("TX", m.hex(), flush=True)
            if A.web and WEB_SEND.is_set():   # BULK kind 2: OPEN up with the hash, its 6C WANT, the CHUNKs, COMMIT
                WEB_SEND.clear()
                h = hashlib.sha256(WEB).digest()
                name8 = list(A.web.encode()[:8]) + [0] * (8 - len(A.web[:8]))
                del WEB_ANS[:]
                send_midi(c, sx(0x51, 1, 0x2C, 22, A.web_owner, 0, 2, p5(len(WEB)), name8, pack7(h)))
                end = time.time() + 3
                while not WEB_ANS and time.time() < end:
                    time.sleep(0.01)
                if not WEB_ANS or WEB_ANS[0][0] != 0x6C:   # refused (3: the other box's transfer is under way): again
                    print("TX web open refused", WEB_ANS[:1], "- again in 1 s", flush=True)
                    threading.Timer(1.0, WEB_SEND.set).start()
                    continue
                for off in range(0, len(WEB), 112):
                    send_midi(c, sx(0x51, 1, 0x2D, 22, A.web_owner, p5(off), pack7(WEB[off:off + 112])))
                    time.sleep(0.01)
                send_midi(c, sx(0x51, 1, 0x2E, 22, A.web_owner))
                print("TX web upload", len(WEB), flush=True)
            if nxt_tick is not None and now >= nxt_tick:   # 2C: one tick, 5-byte record with the trig flag
                b4 = [blk >> 21 & 0x7F, blk >> 14 & 0x7F, blk >> 7 & 0x7F, blk & 0x7F]
                send_midi(c, sx(0x2C, 1, b4, 1, 1, step, 16, 2, 1))
                step, blk, nxt_tick = (step + 1) % 16, (blk + 188) & 0x0FFFFFFF, nxt_tick + 0.125
    except (BrokenPipeError, ConnectionResetError, OSError):
        print("host gone", flush=True)
