# Voice graphs per box (port step S8f)

The voice-graphs line (fork branch `voice-graphs-pi-link`, 19ddbc0) on the generic two-box engine: the sample pool and
instruments, the DSP library's voice blocks, mod points, CLFO, the TRIG / PARAM / CHAIN ops and MIDIOUT. Everything is
per box (decided 2026-11-28, scope section 8): box 0 and box 1 are the link slots, as for the route and the processor
slots (S8d). The core part is ported with host tests; the Pi wiring (pool arenas, the card core's pool steps, each box's
realtime bytes into its clock, the USB-A packet loop) came after S6 (decided 2026-11-29; "Pi wiring" below).

Code shipping (S8e) was already on the branch, so its commits (35dc1ea, 819d485, 58b5afd) and the uac2lr commits
(c2f8983, 9eb06c0, the same as a4219af / 5069944) were not taken again.

## What is per box

| Piece | Where | Per box |
|---|---|---|
| Blocks know their box | `core/proc` `Proc::bind(box, slot)` | `register_slot` binds before the render side sees a block; POLY binds its copies |
| Sample pool, instruments | `core/samples` | one pool a box: entries, instruments, arena, project (that box's NAME), list in the box's own folder (`/.rytm/samples`, `/.a4/samples` through `device::state_path` under the card core's `CardScope`); `/Samples` files are shared |
| SAMPLE, GRAIN, MULTISAMPLE, WTOSC pool tables | `core/dsp` | read their own box's pool (`samples::get(box_, ...)`); WTOSC's resident tables are keyed by box x entry |
| Mod points (51 24 MOD) | `core/route`, `core/proc` | kMods (32) a box onto the box's own slots; point numbers 64..95; UNROUTE / GAIN / FREE / HELLO / link gone close them |
| CLFO | `core/clock` | `Clock::realtime / position / tick_us` per slot: each box's own MIDI clock |
| TRIG 37, PARAM 38, CHAIN 39 | `core/dsp` | on the box's own link, to its own slots; `proc::kSrcBox` (0x7F) is the box's own trig (was `kSrcRytm`) |
| MIDIOUT | `core/dsp/midiout.h` | sends through S8b's `core/usbaout` as its box (`channel(box, ...)`), its slot a registered sender while DST is not OFF; the ChannelFn is `devmidi::out`'s queue |

## Ops (51 STORE, sim/protocol.py)

Unchanged numbers: dsp 30-32, 37 TRIG, 38 PARAM, 39 CHAIN, answers 70-72; samples 3A SADD, 3B SDROP, 3C SINFO, 3D SADDB,
answers 76 / 77; route 24 MOD (answered 60 / 61). A box that is not the base slot reaches its own pool too: core/generic
passes its samples ops and its NAME (its pool's project only) to kv::link.

## USB-A out (S8b's rules)

- A MIDIOUT whose DST is not OFF registers its box and slot (`usbaout::set_sender`); core/dsp clears it when the slot
  is freed, and `core::slot_gone` ends every sender of a box that left (`usbaout::gone`).
- FREE queues a `link_reset` for the slot (`proc::reset_slot`) before its points fade, and the block goes only once the
  box's render side took it (`proc::drained`), or after 100 ms for a box whose render side does not run (no audio
  stream): MIDIOUT's held note ends where it played.
- No new host-link op: placing a MIDIOUT (DST not OFF) is the mod's ask (S8b's rule 1), so the port plan's "new command
  through sidecar-core" for USB-A out is not needed; sidecar-main sends TRIG / PARAM to its MIDIOUT slot.
- Both boxes' channel messages are merged; a box's clock goes only while it alone sends (S8b's `usbaout::realtime`).

## Memory

`dsp::kSlotBytes` is 2 MB (GRAIN's ring and its copies in a POLY): the dsp arena is 2 boxes x 4 slots x 2 MB = 16 MB.
`proc::kParams` is 128 (POLY: four blocks of 16 a note and its own); shipped code keeps 64. The pool arena is the board's
per box (`samples::begin(box, ...)`; the voice line gave one Rytm 96 MB).

## Format registry

Row `samplepool` v1 (`<box folder>/samples/<project>.lst`, one `<index> <path>` line an entry). Instruments are user
files read by `core/msamp`, not Sidecar formats. Gap: core/samples still reads and writes its lists directly (as the
voice line did), not through `fmt::load`, so a newer list is not refused yet; it goes through the registry when a v2
exists.

## Tests

`make -C core test`: test_dsp (TRIG, gen blocks, CLFO, mod points, POLY, WAVETABLE against upstream, and a per-box
section: box 1's TRIG / mod point / MIDIOUT on its own link, both boxes merged on USB-A, no clock while both send, box 0's
alone after box 1's FREE with box 1's held note released, a box's senders gone with its slot), test_samples (the pool,
instruments, SAMPLE / GRAIN / MULTISAMPLE / WTOSC tables, and box 1's pool in `/.a4/samples` beside box 0's), test_fmt
(samplepool row). test_code's PLAITS and DAISYSP blobs run under `make -C core test-aarch64` only (no aarch64 on the PC:
a named gap); their code was checked with `g++ -fsyntax-only` with the aarch64 guard forced on (its block() and
proc::slot calls moved to box 0's, stale since S8d). A blob takes params 0..63: core/code drops a set past them.
pi/engine: test_midiout_q (the per-device USB-A queue, back from 5f36882).

## Pi wiring (after S6)

- Pools: `bridge::begin` gives each box a 96 MB arena (`samples::begin(box, ...)`, the lists through the box's own folder,
  a UID folder when S6 made one: `/.rytm/<uid>/samples/<project>.lst`). The card core steps them through kv's
  `card_step`, and `bridge::card_service` counts a pool still loading as a request, so `card_pass.h` gives it its next
  32 KB chunk with the MIDI between, not one chunk a loop.
- Each box's realtime: `cores.cpp` RealtimeIn, after the storage bench's wait, calls `bridge::box_realtime(slot, ...)`:
  `clock::slot(slot).realtime` (CLFO's clock, that box's alone) and `usbaout::realtime` (rule 3; F2 is the clock's only).
  What rule 3 lets through is queued to core 0 (`g_UsbaRealtime`, the control core its one producer).
- USB-A out: `usbaout::set_channel_out(devmidi::out)` at boot; kernel.cpp's `DevMidiSend` (11f3fe0's, upstream's
  AsampMidiSend) drains the realtime queue first, then `devmidi::take_out`, into one `MidiOutQ` a device, one async
  transfer in flight each (circle-midi-async.patch). It runs in core 0's loop and between the card pass's reads.
- /status: `samples` (each box's pool), `usbaOut` (senders, the sole box, channel and clock counts per box, held both /
  none, devmidi's queued / dropped), `usbaQ` (each device's queue: [queued, dropped, note-offs dropped, transfers failed],
  null no device). Console: `samples`, and `usba`'s "out:" part.
- Tests: `pi/engine/tests/test_voice_pi.cpp` (host). QEMU: `tools/qemu/voice_gate.py KERNEL OUTDIR` with sidecar-emu
  (EMU=, QEMU=, CPUS=): a Rytm (slot 0) and an A4 (slot 1), each box's link a scripted stub; each box sets its project,
  adds its own WAV, places SAMPLE (slot 0, SMP = that entry) routed onto MAIN L and MIDIOUT (slot 1), plays MIDI clock and
  trigs; judged: every answer on its own link, both pools loaded under their own projects, both graphs in /status, rule 3
  on each box's clock (box 1 alone: its clock out, box 0's held; both: none, held_both rising), channel messages from both,
  each pool list in its box's folder on the card, no panic.

## Not done here

- A USB-A MIDI device model in sidecar-emu: `usbaQ` and the async sends are exercised on hardware only.
- Bundles (S8n) listing a project's pool: `samples::path(box, i)` for every listed entry.
