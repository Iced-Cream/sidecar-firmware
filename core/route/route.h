// core/route/route.h - the Sidecar's generic audio route (the audio route phase, decided 2026-11-04: "ROUTE op +
// lockable gains"). A box's mod asks for a patch point: one of that box's Overbridge IN channels (a voice stem or AUDIO
// IN) added onto one of its Overbridge OUT channels (MAIN, MAIN FX or a voice input) at a gain. The Pi hands out the
// point's number and remembers which mod owns it; the gain is also a parameter the lock service reaches (lock target
// kTarget, param = the point). Nothing here knows what a mod means by a route, and nothing changes the sound but the gain.
//
// Per box (S8d, decided 2026-11-28, scope section 8): each connected box (box 0 / box 1, the link slots) has its own
// route: its own kPoints points, owners, answers, stamp and render side. There are no cross-box routes: a box's points
// only join its own IN, its own OUT and its own processor slots (core/proc, kSlots a box). The two render sides (each
// box's OUT fill, on its own box's clock) never share anything.
//
// Channels (Overbridge, 0-based, in the engine's 12-channel frame; pi/engine/ob_usb.cpp WidenIn puts a box with fewer IN
// channels on the first in_channels - 2, its AUDIO IN on 10-11, the rest silent). The Rytm:
//   IN  (Rytm -> Pi)  0-1 MAIN L/R, 2-9 the voice stems BD SD RS/CP BT LT MT/HT CH/OH CY/CB, 10-11 AUDIO IN L/R
//   OUT (Pi -> Rytm)  0-1 MAIN L/R, 2-3 MAIN FX L/R, 4-11 the voice inputs in the same voice order
// Another box: the channels its profile lists (core/device/audio.h out::Device, set_device): a source is one of its IN
//   channels (2 .. in_channels - 3, or its audio_in pair), a destination one of its OUT channels (0 .. channels - 1);
//   the A4: IN 2-5 tracks 1-4, 10-11 INPUT L/R; OUT 0-1 MAIN, 2-5 tracks 1-4. A box without USB stems gets only what it
//   has (named gap, scope section 8). Voice loops follow the profile's voice[] / stem[] (stem IN 2 + stem[v] feeds OUT
//   voice[v]).
// Processor slots (core/proc; graphs, the send FX phase 2026-11-05): 12 + 2 s + k is the box's slot s's channel k (s
//   0..kSlots-1, k 0 L / 1 R): as a destination, the slot's input (what the processor reads, b.sin); as a source, its
//   output (b.sout). A slot's output may feed OUT or another slot's input of the same box (a chain).
// Order in one block: the points from IN channels (process_in), then each slot in graph order (order(): a slot runs
// after every slot that feeds it), each followed by the points from its outputs (process_slot), then end_block.
// Refused (61 REFUSED codes, sim/protocol.py): MAIN as a source (it already holds what the Pi returns), a channel the
// box does not have, and a point that closes a loop: a stem back into its own input, or a cycle through other voices'
// inputs or processor slots (a slot counts as one node from its input to its output: SD stem -> slot 0, slot 0 -> SD
// input is a loop; slot 0 -> slot 1 -> slot 0 too). Feedback lives inside a block (core/dsp), never in the graph.
//
// Host link (51 STORE, version 1; the control core's, as the lock ops), on the box's own link:
//   box -> Pi   20 ROUTE   <seq> <owner> <src 2..19> <dst 0..19> <gain hi> <lo>   a new point; answer 60 or 61
//               21 MOVE    <seq> <owner> <point> <src> <dst>                      re-aim an owned point; answer 60 or 61
//               22 UNROUTE <owner> <point | 7F every point of owner>              no answer
//               23 GAIN    <owner> <point> <hi> <lo>                              no answer (a lock does the same)
//   Pi -> box   60 ROUTED  <seq> <owner> <point>     61 REFUSED <seq> <owner> <code> (3 full, 5 bad, 7 loop)
//               (not 7F STATUS: the store's requests keep their own seq; owner + seq name the asker)
// Gains: 14 bits, 8192 = unity (0 dB), 16383 = +6 dB, 0 silent; a change ramps over kRamp frames (5 ms) so a lock on a
// step does not click. A source / destination change fades the point out, re-aims it, and fades it back in.
// Stamped gains (2026-11-05, after T118 [hw]: a lock applied when its tick arrived let the first 1-2 ms of the step's
// hit through): the lock sink calls stamp(tick's block) before a tick's values, and those gains land by a frame, not at
// once. The box's block counter (32 frames a block) maps to its render side's frame count by the earliest a tick has
// arrived (frames rendered - 32 x block, the least over this and the last 256 ticks: MIDI's jitter taken out), plus a
// lead (`locklead=` frames, kLead by default, one value for every box): the frames the step's audio takes, past the
// earliest tick, to reach the render side. A gain due later than a ramp from now waits and ramps to land on its frame;
// one due sooner ramps over what is left (at least kMinRamp frames: counted as late).
// Lifecycle: the box's companion HELLO (and a link reset) closes every point of that box; the box asks again once
// answered. A new profile on a box (set_device with another table) closes its points too.
//
// Threads: sysex / set_gain / reset / take_answer / set_device on the control core (one producer for every box);
// process*() of box b on box b's render side (its OUT fill, one consumer). With no point open and nothing fading,
// process() returns at once and OUT stays the pass-through it was. Portable (Pi, Mac core, Linux tests).
#pragma once
#include <stdint.h>

#include "../proc/proc.h"

namespace core {
namespace out { struct Device; }
namespace route {

constexpr int kBoxes = proc::kBoxes;   // one route a box (link slot 0 / 1)
constexpr int kPoints = 64;       // a box's (decided 2026-11-28): the send FX mod uses up to 38 (32 sends, 4 returns, 2 chain)
constexpr int kTarget = 64;       // the lock target of the gains (4 until 2026-11-05, when 4 became a processor slot)
constexpr int kChannels = 12;     // Overbridge IN / OUT, the engine's frame
constexpr int kSlots = proc::kSlots;     // a box's processor slots (core/proc)
constexpr int kSlotChans = 2 * kSlots;   // their channels (L, R)
constexpr int kNodes = kChannels + kSlotChans;   // a point's src / dst numbers: 0..19
constexpr int slot_chan(int slot, int k) { return kChannels + 2 * slot + k; }
constexpr int kRamp = 240;        // frames a gain change takes (5 ms at 48 kHz)
constexpr int kUnity = 8192;
constexpr int kBlockFrames = 32;  // the Rytm's audio block (core/clock's blk4 counts these)
constexpr int kLead = 144;        // locklead= default: 3 ms (T118 [hw]: ticks reached the Pi ~4 ms before the hit)
constexpr int kMinRamp = 48;      // 1 ms
enum Op : uint8_t { kRoute = 0x20, kMove = 0x21, kUnroute = 0x22, kGain = 0x23, kRouted = 0x60, kRefused = 0x61 };
enum Code : uint8_t { kFull = 3, kBad = 5, kLoop = 7 };

bool is_route_op(uint8_t op);
// box: 0 .. kBoxes - 1; out of range: refused / nothing / an empty view, whatever the call returns.
// The box's channels: its profile's audio row (core/device/audio.h); null: the Rytm (the default for every box). Another
// table than the box has closes every point of the box (fades out). Control core.
void set_device(int box, const out::Device* d);
const out::Device* device(int box);
// a whole 51 message with a route op from the box's link; false: malformed or refused (an answer is queued for ROUTE /
// MOVE either way, on that box's answers)
bool sysex(int box, const uint8_t* m, int n);
// the box's next queued answer (60 / 61), whole F0..F7; 0: none. Control core.
int take_answer(int box, uint8_t* out, int cap);
bool set_gain(int box, int point, int value14);   // the lock sink's (target kTarget); false: no such open point / range
void stamp(int box, int64_t block);      // the box's next set_gain()s land by this block of its audio; -1: at once again
void set_lead(int frames);               // locklead= (0..4800), every box
int64_t frames(int box);                 // frames the box's process() has rendered (the stamp's time base)
void reset(int box);                     // every point of the box closed (fades out)
bool any(int box);                       // a point of the box is open or still fading: its IN frames are needed

// Box b's render side, once a block of b's audio, in this order:
//   process_in    in[c] the box's IN channel c, out[c] its OUT channel c, sin[2 s + k] its slot s's input channel k:
//                 the points from IN channels added onto OUT and the slots' inputs; drains the control side's changes
//   order         the box's kSlots slots in graph order into slots[] (a slot after every slot that feeds it; a cycle
//                 left by a fade, never one the control side allowed, falls back to slot order: one block late)
//   for each slot s in that order: the slot's processor (core/proc run), then process_slot(s): the points from s's
//                 outputs (sout[2 s + k]) added onto OUT and other slots' inputs
//   end_block     the box's frame count moves on
// sin / sout null: points to / from slots are skipped.
void process_in(int box, const float* const* in, float* const* out, float* const* sin, int frames);
void order(int box, uint8_t* slots);
void process_slot(int box, int s, const float* const* sout, float* const* out, float* const* sin, int frames);
void end_block(int box, int frames);
// all of it with no slot channels (a build without processors, the tests)
void process(int box, const float* const* in, float* const* out, int frames);
// control side: every open point of the box to or from its slot s closes (fades out), whoever owns it (core/dsp's FREE)
void close_slot(int box, int s);
// control side: no point of the box to or from its slot s is open or still fading (its processor can go without a click)
bool slot_quiet(int box, int s);

// tests / /status / console
struct Point { bool open; uint8_t owner, src, dst; uint16_t gain; };
Point point(int box, int p);   // the control side's view
struct Stats {
  uint32_t routed, moved, closed, refused, gains, ops_bad; int open; int last_refused;
  uint32_t timed, late, resyncs;   // stamped gains; those too late for a whole ramp; stamp estimates started again
  int lead, spread;                // locklead; the ticks' arrival jitter (frames, latest window)
};
Stats stats(int box);
// "SRC>DST@GAIN" names for the console, in the box's words: the Rytm's "SD>MAIN L", "SD>S0 L", "S0 L>FX L"; another
// box's tracks "T1".."T8" (c 0..19)
const char* in_name(int box, int c);
const char* out_name(int box, int c);

// ---- box 0's, for the callers not yet per box (core/kv/link, core/locks/locks_bind, core/dsp's FREE, the Pi's
// audio_return / bridge / kernel). Temporary: deleted with the audio_return.h hookup after S2 (two links), so the
// compiler lists every caller left. ----
inline bool sysex(const uint8_t* m, int n) { return sysex(0, m, n); }
inline int take_answer(uint8_t* out, int cap) { return take_answer(0, out, cap); }
inline bool set_gain(int point, int value14) { return set_gain(0, point, value14); }
inline void stamp(int64_t block) { stamp(0, block); }
inline int64_t frames() { return frames(0); }
inline void reset() { reset(0); }
inline bool any() { return any(0); }
inline void process_in(const float* const* in, float* const* out, float* const* sin, int n) { process_in(0, in, out, sin, n); }
inline void order(uint8_t* slots) { order(0, slots); }
inline void process_slot(int s, const float* const* sout, float* const* out, float* const* sin, int n) { process_slot(0, s, sout, out, sin, n); }
inline void end_block(int n) { end_block(0, n); }
inline void process(const float* const* in, float* const* out, int n) { process(0, in, out, n); }
inline void close_slot(int s) { close_slot(0, s); }
inline bool slot_quiet(int s) { return slot_quiet(0, s); }
inline Point point(int p) { return point(0, p); }
inline Stats stats() { return stats(0); }
inline const char* in_name(int c) { return in_name(0, c); }
inline const char* out_name(int c) { return out_name(0, c); }

}  // namespace route
}  // namespace core
