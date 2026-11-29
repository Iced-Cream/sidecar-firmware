r"""LS3 (prepared 2026-11-29): the PUMP / DUCK / MON re-listen on the Rytm, heard on its main mix. LS1S (T557) heard nothing
because it ran out=tracks into a stock-audio Rytm (the Pi's voices never reached its mix: MASTER = the BD stem, the voices at
-60 dB and below in it) and the test drone retriggered every 0.5 s.

Built on listen\hw-LS1S.py (73b26043, pinned, loaded as a module: it pins hw-SB1f -> hw-SB1e -> hw-SB1d -> sb1lib 45161da4 +
sb1dlib b6126f98 -> hw-SB1, and the K-plans through SB1e\plans\PINS.txt). What differs from LS1S:
  - the Pi test build: testbuild-ls3-03a1959-ramdisk = LS1's folder with only kernel8-rpi4.img and boot.img's engine.img
    replaced by fork test-drone-hold 03a1959 (= 03e8b51 + drone=V:hold / all:hold: one held note, no retrigger; + test machine wtplain; test only).
  - `setup` (after start's pre, before K1): out=main (the voices summed onto the boxes' MAIN; it sets both stages) and the
    Rytm's V1 / V2 on WAVETABLE held plain (box=1:notemach=0:wtplain, 1:wtplain: BASIC, no warp, one oscillator, no ENV onto POS,
    ATK 0 DEC 70 SUS 90; LS2's wt beat 3.2 dB at 100 ms from its 3 detuned oscillators and failed P-sustain).
  - every drone the LS1S / SB1 steps send (box=1:drone=all) goes out as box=1:drone=all:hold.
  - MASTER judges on each take (ls2lib 'components': each stem's best-lagged least-squares part of MASTER, in dB):
      SC1 PRECONDITION P-main: V1 and V2 each >= -20 dB of MASTER in the part before PUMP (the voices are in the mix).
      SC1 PRECONDITION P-sustain: V1 and V2 100 ms RMS within 4 dB over the part before PUMP (held, not retriggered).
      If either fails: STOP, the PUMP / DUCK / MON judges and listens are not run.
      SC3: V2's part of MASTER >= 6 dB lower with DUCK than before it.
      SC4: MASTER's RMS change with MON: INFO.
    The stem judges (SB1f's PUMP dip, SB1d's DUCK / MON levels) stay as they were.
  - `end`: out=tracks and V1 / V2 back to PLAITS, then LS1S's end (SIDECHAIN, MON, drones off, takes deleted, default folder).
  - tag LS3, states ls3\runs\LS3-current.json / LS3-emu-current.json, run folders ls3\runs\LS3-<time>.

Run order: flash RK74, start, setup, K1, sc0, K2a+sc1, listen pump, hear pump, K2b+sc3, listen duck, hear duck, K2c+sc4,
listen mon, hear mon, K3, end, flash stock 1.74.

  python hw-LS3.py start | setup | sc0 | sc1 | sc3 | sc4 | listen X | hear X | end | --dry-run   (--base URL first: QEMU)
"""
import datetime, hashlib, importlib.util, io, contextlib, inspect, os, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))				# work\upstream-twobox\ls3
UPSTREAM = os.path.dirname(HERE)
LS1S_FILE = os.path.join(UPSTREAM, 'listen', 'hw-LS1S.py')
LS1S_SHA = '73b260434b00af0c6100db04664b4a0c507b1a01b0f2c4f95285b5f5d2bdacbc'
LIB_FILE = os.path.join(HERE, 'ls2lib.py')
if hashlib.sha256(open(LS1S_FILE, 'rb').read()).hexdigest() != LS1S_SHA:
    print('REFUSED: %s is not sha256 %s' % (LS1S_FILE, LS1S_SHA)); sys.exit(2)
sys.path.insert(0, os.path.join(UPSTREAM, 'listen'))
_sp = importlib.util.spec_from_file_location('hls1s', LS1S_FILE)
S = importlib.util.module_from_spec(_sp)
_argv, sys.argv = sys.argv, [LS1S_FILE]
_sp.loader.exec_module(S)
sys.argv = _argv
sys.path.insert(0, HERE)
import ls2lib as M
F, E, D1, H, ss, B, chk = S.F, S.E, S.D1, S.H, S.ss, S.B, S.chk

ss.TAG = 'LS3'
ss.STATE = os.path.join(HERE, 'runs', 'LS3-current.json')
ss.TEST = ('testbuild-ls3-03a1959-ramdisk', '6d8014f1446ac06afb524389d3158c789714d1c1a3280c35bc51385448210faa',
           '7e8214f0e6da018a7f438a5fbde75e326cef256a1c7dfb9de43eb27759940b0b', '03a1959')
os.makedirs(os.path.join(HERE, 'runs'), exist_ok=True)


def state_path():
    return os.path.join(HERE, 'runs', 'LS3-emu-current.json') if ss.BASE else ss.STATE


def open_run(new=False):
    s = ss.st()
    if new or 'run' not in s:
        s = {'run': os.path.join(HERE, 'runs', ('LS3-emu-' if ss.BASE else 'LS3-') + datetime.datetime.now().strftime('%Y%m%d-%H%M')),
             'set': [], 'takes': {}}
        os.makedirs(s['run'], exist_ok=True)
        ss.put(s)
    ss.LOG = open(os.path.join(s['run'], 'driver.log'), 'a', encoding='utf-8')
    return s


for _m in (ss, H, D1, E, F, S):
    _m.state_path = state_path
    _m.open_run = open_run

# ---------------------------------------------------------------- held drones (every box=1:drone=all of the pinned steps)

_drone = B.drone


def drone_hold(pi, box, v):
    return _drone(pi, box, 'all:hold' if v == 'all' else v)


B.drone = drone_hold

# ---------------------------------------------------------------- setup / end

MACH = 'wtplain'
SETUP = [('out=main', r'output: main'),
         ('box=1:notemach=0:%s' % MACH, r'notes: transport \d voice 0 plays %s' % MACH),
         ('box=1:notemach=1:%s' % MACH, r'notes: transport \d voice 1 plays %s' % MACH)]
BACK = [('out=tracks', r'output: tracks'),
        ('box=1:notemach=0:plaits', r'notes: transport \d voice 0 plays plaits'),
        ('box=1:notemach=1:plaits', r'notes: transport \d voice 1 plays plaits')]


def cmd_setup(p, s, res):
    for c, want in SETUP:
        l = p.cmd(c, want, B.WAIT)
        chk(res, '%s echoed (%s)' % (c, want), bool(l), l or 'no answer')
    st = p.status() or {}
    chk(res, '/status out is main', st.get('out') == 'main', 'out %s' % st.get('out'))
    s['setup'] = True; ss.put(s)


def cmd_end():
    s = open_run(); p = ss.pi(s); p.read_log(); res = []
    if p.status() is not None:
        for c, want in BACK:
            l = p.cmd(c, want, B.WAIT)
            chk(res, '%s echoed (set back)' % c, bool(l), l or 'no answer')
    ss.report(res, s, 'end LS3 set-back')		# reported; LS1S's end runs whatever this says
    return D1.cmd_end()

# ---------------------------------------------------------------- MASTER judges (on each take's parts)

MAIN_MIN_DB, SUSTAIN_DB, DUCK_MASTER_DB = -20.0, 4.0, 6.0


def stems(seg):
    return dict((k, v) for k, v in seg.items() if k != 'master')


def judge_master(res, s, tag, segs):
    """-> False when a precondition failed (the caller stops)."""
    off, on = segs[0], segs[1]
    if 'master' not in off:
        chk(res, '%s: no MASTER in the take' % tag, False, sorted(off)); return False
    c0, c1 = M.components(off['master'], stems(off)), M.components(on['master'], stems(on))
    rec = s.setdefault('master', {}); rec[tag] = {'off': c0, 'on': c1}; ss.put(s)
    if tag == 'SC1':
        ok_m = all(k in c0 and c0[k][0] >= MAIN_MIN_DB for k in ('voice1', 'voice2'))
        chk(res, 'SC1 PRECONDITION P-main: V1 and V2 each >= %.0f dB of MASTER before PUMP (out=main: the voices are in the Rytm\'s '
            'mix) %s' % (MAIN_MIN_DB, dict((k, round(v[0], 1)) for k, v in c0.items())), ok_m, c0)
        sus = dict((k, round(M.steady_db(off[k])[0], 1)) for k in ('voice1', 'voice2') if k in off)
        ok_s = len(sus) == 2 and all(v <= SUSTAIN_DB for v in sus.values())
        chk(res, 'SC1 PRECONDITION P-sustain: V1 and V2 100 ms RMS within %.0f dB before PUMP (held, no retrigger) %s'
            % (SUSTAIN_DB, sus), ok_s, sus)
        if not (ok_m and ok_s):
            ss.log('STOP: an LS3 precondition failed: the PUMP / DUCK / MON judges and listens would hear nothing meaningful. '
                   'Run end, then flash stock 1.74.')
            s['stop'] = 'precondition'; ss.put(s)
            return False
        return True
    if tag == 'SC3':
        a, b = c0.get('voice2', (-999, 0))[0], c1.get('voice2', (-999, 0))[0]
        chk(res, 'SC3 MASTER: V2\'s part of MASTER >= %.0f dB lower with DUCK (%.1f -> %.1f dB of MASTER)' % (DUCK_MASTER_DB, a, b),
            b - a <= -DUCK_MASTER_DB, {'off': a, 'on': b})
    if tag == 'SC4':
        d = M.db(M.rms(on['master'])) - M.db(M.rms(off['master']))
        chk(res, 'INFO (not judged): SC4 MASTER RMS change with MON %+.1f dB' % d, True, '')
    return True


_take_keep = D1.take_keep


def take_keep_ls2(p, s, box, chans, tag, phases):
    r, segs, name = _take_keep(p, s, box, chans, tag, phases)
    if segs and len(segs) == 2:
        judge_master(r, s, tag, segs)
    return r, segs, name


D1.take_keep = take_keep_ls2

# ---------------------------------------------------------------- listening texts (LS1S's, for held voices on the main mix)

SWAPS = [('LS1S ', 'LS3 '), ('drones on', 'V1 and V2 each on one held note'), ('the V1 drone', 'V1\'s held note'),
         ('the V2 drone', 'V2\'s held note')]
for k in S.LISTEN:
    for a, b in SWAPS:
        S.LISTEN[k] = S.LISTEN[k].replace(a, b)
LISTEN = S.LISTEN


def guarded(fn):
    def go(p, s, res):
        if s.get('stop'):
            chk(res, 'not run: an LS3 precondition failed (%s)' % s['stop'], False, ''); return
        fn(p, s, res)
    return go


STEPS = {'setup': cmd_setup, 'sc0': E.cmd_sc0, 'sc1': F.cmd_sc1, 'sc3': guarded(D1.cmd_sc3), 'sc4': guarded(D1.cmd_sc4),
         'pre': S.cmd_pre_nolooper, 'hear pump': guarded(S.make_hear('pump')), 'hear duck': guarded(S.make_hear('duck')),
         'hear mon': guarded(S.make_hear('mon'))}
RUN_ORDER = ['flash RK74', 'start', 'setup', 'K1', 'sc0', 'sc1', 'listen pump', 'hear pump', 'sc3', 'listen duck', 'hear duck',
             'sc4', 'listen mon', 'hear mon', 'K3', 'end', 'flash stock 1.74']

# ---------------------------------------------------------------- dry run (LS3's own changes; LS1S's is pinned with it)


def dry_run():
    import numpy as np
    res = []
    rpi = ss.RPI
    chk(res, 'test folder %s: boot.img 6d8014f1.., kernel 7e8214f0.. (03a1959 cloud build)' % ss.TEST[0],
        ss.sha256(os.path.join(rpi, ss.TEST[0], 'boot.img')) == ss.TEST[1] and
        ss.sha256(os.path.join(rpi, ss.TEST[0], 'kernel8-rpi4.img')) == ss.TEST[2])
    s0 = state_path(); ss.BASE = 'http://127.0.0.1:1'; s1 = state_path(); ss.BASE = None
    chk(res, 'LS3 states are its own files under ls3\\runs', s0.endswith('LS3-current.json') and s1.endswith('LS3-emu-current.json')
        and os.path.dirname(s0) == os.path.join(HERE, 'runs'), [s0, s1])
    chk(res, 'tag LS3; commit 03a1959 in the test tuple', ss.TAG == 'LS3' and ss.TEST[3] == '03a1959')

    class P:
        def __init__(self):
            self.sent = []

        def cmd(self, c, want=None, *a):
            self.sent.append(c); return 'ok %s' % c
    fp = P()
    drone_hold(fp, 1, 'all'); drone_hold(fp, 1, 'off')
    chk(res, 'every drone=all goes out as all:hold; off stays off', fp.sent == ['box=1:drone=all:hold', 'box=1:drone=off'], fp.sent)
    chk(res, 'the pinned steps\' drone calls go through the hold wrapper (B.drone is drone_hold)', B.drone is drone_hold and
        "B.drone(p, 1, 'all')" in inspect.getsource(F.cmd_sc1) and "B.drone(p, 1, 'all')" in inspect.getsource(D1.cmd_sc3))
    chk(res, 'every take goes through the MASTER judges (D1.take_keep wrapped; sc1 / sc3 / sc4 call D1.take_keep)',
        D1.take_keep is take_keep_ls2 and 'D1.take_keep(' in inspect.getsource(F.cmd_sc1) and
        'take_keep(' in inspect.getsource(D1.cmd_sc3) and 'take_keep(' in inspect.getsource(D1.cmd_sc4))
    chk(res, 'setup: out=main and V1 / V2 on wtplain; end sets back out=tracks and PLAITS', [c for c, _ in SETUP] ==
        ['out=main', 'box=1:notemach=0:wtplain', 'box=1:notemach=1:wtplain'] and [c for c, _ in BACK] ==
        ['out=tracks', 'box=1:notemach=0:plaits', 'box=1:notemach=1:plaits'])

    # MASTER judges on synthetic takes: 48 kHz, a BD key, two held tones; MASTER = BD + voices (delayed 3 ms) or BD alone
    sr = M.SR; t = np.arange(int(8 * sr)) / sr
    bd = np.zeros_like(t)
    for k in range(16):
        i = int(k * 0.5 * sr); n = int(0.08 * sr); bd[i:i + n] += 0.1 * np.sin(2 * np.pi * 60 * t[:n]) * np.exp(-t[:n] / 0.03)
    v1 = 0.03 * np.sin(2 * np.pi * 130.8 * t) + 0.01 * np.sin(2 * np.pi * 261.6 * t)
    v2 = 0.03 * np.sin(2 * np.pi * 146.8 * t) + 0.01 * np.sin(2 * np.pi * 293.7 * t)
    retrig = v1 * np.exp(-(t % 0.5) / 0.15)
    dl = lambda x, ms: np.concatenate([np.zeros(int(ms * sr / 1000)), x])[:len(x)]
    seg = lambda m, a, b: {'master': list(m), 'bd': list(bd), 'voice1': list(a), 'voice2': list(b)}
    good = seg(bd + dl(0.5 * v1 + 0.5 * v2, 3), v1, v2)
    absent = seg(bd, v1, v2)
    held_bad = seg(bd + dl(0.5 * retrig + 0.5 * v2, 3), retrig, v2)
    ducked = seg(bd + dl(0.5 * v1 + 0.5 * 0.2 * v2, 3), v1, 0.2 * v2)
    cases = []
    saved = (ss.put, ss.log)
    try:
        ss.put, ss.log = (lambda s: None), (lambda *a: None)
        for name, segs, tag, want in [('voices in MASTER, held: P-main + P-sustain pass', [good, good], 'SC1', True),
                                      ('MASTER = BD alone (LS1S): P-main fails, stop', [absent, absent], 'SC1', False),
                                      ('V1 retriggered every 0.5 s: P-sustain fails, stop', [held_bad, held_bad], 'SC1', False)]:
            r, st = [], {}
            got = judge_master(r, st, tag, segs)
            cases.append((name, got == want and (want or st.get('stop') == 'precondition'), [x[0][:60] for x in r if not x[1]]))
        r, st = [], {}
        judge_master(r, st, 'SC3', [good, ducked])
        cases.append(('SC3: V2 ducked 14 dB in MASTER passes', all(x[1] for x in r), r))
        r, st = [], {}
        judge_master(r, st, 'SC3', [absent, absent])
        cases.append(('SC3: V2 not in MASTER fails', not all(x[1] for x in r), r))
        r, st = [], {'stop': 'precondition'}
        guarded(lambda p, s, res: res.append(('ran', True, '')))(None, st, r)
        cases.append(('after a failed precondition the later steps refuse', r and not r[0][1], r))
    finally:
        ss.put, ss.log = saved
    for name, ok, det in cases:
        chk(res, 'MASTER judge: ' + name, ok, det)
    chk(res, 'listen texts: LS3, held notes, headphone, allowed: / needs: / ready / finished',
        all(t.startswith('LS3 ') and 'held note' in t and 'headphone' in t and 'allowed:' in t and 'needs:' in t and 'Type ready' in t
            and 'Say finished' in t and 'drones on' not in t for t in LISTEN.values()))
    chk(res, 'ls2lib sha256 %s' % ss.sha256(LIB_FILE)[:8], os.path.isfile(LIB_FILE))
    i = RUN_ORDER.index
    chk(res, 'order: start < setup < K1 < sc1 < hear pump < sc3 < hear duck < sc4 < hear mon < K3 < end < stock',
        i('start') < i('setup') < i('K1') < i('sc1') < i('hear pump') < i('sc3') < i('hear duck') < i('sc4') < i('hear mon')
        < i('K3') < i('end') < i('flash stock 1.74'))
    n = sum(1 for r in res if r[1])
    for w, o, d in res:
        print('%s %s %s' % ('PASS' if o else 'FAIL', w, d if isinstance(d, str) else ''))
    print('DRY RUN LS3: %d PASS, %d FAIL' % (n, len(res) - n))
    return 0 if n == len(res) else 1


def main():
    a = sys.argv[1:]
    if a[:1] == ['--base']:
        ss.BASE, a = a[1].rstrip('/'), a[2:]
    if not a:
        print(__doc__); return 2
    c = ' '.join(a[:2]) if a[0] in ('hear', 'listen') else a[0]
    if c == '--dry-run':
        return dry_run()
    if a[0] == 'listen':
        if (ss.st() or {}).get('stop'):
            print('REFUSED: an LS3 precondition failed; no listen'); return 2
        return S.cmd_listen(a[1] if len(a) > 1 else '')
    if c == 'start':
        rc = ss.cmd_start()
        return rc or H.step('pre', S.cmd_pre_nolooper)
    if c in STEPS:
        return H.step(c.replace(' ', '-'), STEPS[c])
    if c == 'end':
        return cmd_end()
    print(__doc__); return 2


if __name__ == '__main__':
    sys.exit(main())
