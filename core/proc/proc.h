// core/proc/proc.h - the generic audio return (2026-11-04, the engine strip-down): kSlots processor slots between a
// box's Overbridge IN and what the Sidecar sends back on its Overbridge OUT. The engine has no effect of its own: a slot
// is whatever registers in it (a library block, core/dsp; shipped code, core/code). An empty slot costs nothing, and
// with every slot empty OUT is bit for bit the pass-through it was.
//
// Per box (S8d, decided 2026-11-28, scope section 8): each connected box (box 0 / box 1, the link slots) has its own
// instance: its own kSlots slots, parameter queue, block count and stats. A box's slots run on that box's render side
// (its OUT fill, on its own clock) and see only its own IN / OUT; nothing is shared between the two instances.
//
// Parameters: one generic sink, set_param(box, slot, param, value): what the slot holds decides what a param means. The
// Pi-side lock service and the host link feed it, never knowing what a slot holds. Values are 14 bits (0..16383, as the
// host link's two 7-bit bytes); params 0..kParams-1. A value for an empty slot, or past kParams, is dropped.
//
// Threads: register_slot / clear_slot / set_param / midi / link_reset on the control side (the Pi's core 3, one producer
// for every box). begin / run / end / process of box b on b's render side (one consumer): begin() drains b's queue,
// then each filled slot runs. Portable.
#pragma once
#include <stdint.h>

namespace core {
namespace proc {

constexpr int kBoxes = 2;           // instances: one a connected box (the link slots 0 / 1)
constexpr int kSlots = 4;           // a box's (16 for the one Rytm from 2026-11-05; 4 a box, decided 2026-11-28)
constexpr int kParams = 128;        // 64 until 2026-11-10 (POLY: four blocks of 16 per note, and its own; shipped code keeps 64)
constexpr int kChannels = 12;       // Overbridge: 12 IN, 12 OUT (the engine's frame; shipped code's ABI, core/code)
constexpr int kMaxFrames = 256;     // frames a process() call may carry

constexpr int kCtls = 4;            // control outputs a processor may give (mod points, 2026-11-10)
constexpr int kMods = 32;           // a box's mod points (core/route's op 24 MOD places them)
constexpr int kSlotIO = 2;          // each slot's own input and output channels (L, R): the route's slot channels
// One block: in[c][i] the box's IN channel c (read only), out[c][i] what goes back on its OUT channel c. A processor adds
// to out (others may have written there before it); it never clears it. sin[k] is this slot's own input channel k
// (what the route's points to the slot summed; read only), sout[k] its own output channel k (zeroed before the slot
// runs; the route's points from the slot take it on to OUT, core/route). run() sets sin / sout for each slot in turn;
// both null when the engine has no slot channels. (The layout is shipped code's scx_io: core/code checks it.)
struct Block {
  const float* in[kChannels];
  float* out[kChannels];
  int frames;
  const float* sin[kSlotIO];
  float* sout[kSlotIO];
};
class Proc {
 public:
  virtual ~Proc() {}
  virtual void process(const Block& b) = 0;            // render side
  virtual void set_param(int param, int value14) = 0;  // render side, from the queue, before process()
  virtual void link_reset() {}                         // the box's link went down / came up: tails cleared
  // a message from a USB-A MIDI device (core/devmidi; src its number), render side, from the queue, before process()
  virtual void midi(int src, uint8_t status, uint8_t d1, uint8_t d2) {}
  virtual const char* name() const = 0;
  // control output k (0..kCtls-1), -1..1, as this block's process() left it (an envelope, an LFO): what a mod point
  // carries onto another slot's param. Render side. 0 for a processor that has none.
  virtual float ctl(int k) const { return 0.0f; }
  // a note it played has ended and it is silent until the next (an envelope at rest, a one-shot past its end): a host
  // of notes (core/dsp's POLY) frees the note's chain. Render side. False for a processor that cannot tell.
  virtual bool done() const { return false; }
  // A host of notes (core/dsp's POLY) builds one copy of a block a note. share(first): this copy is not the first, and
  // first (the first copy of the same block) holds what the copies share (a live input's ring); voice(b, last): the
  // first copy, once every block before any note's copy runs (sounding or not), with the host's input in b.sin and
  // its own output of the last block (L; null: none) - the voice-wide work (recording that ring). Neither is called
  // outside a host: such a block does its voice-wide work in process(). Control side / render side.
  virtual void share(Proc* first) {}
  virtual void voice(const Block& b, const float* last) {}
  // A host of notes releases this copy's note because a new trig came (not a note off): its tail goes on, nothing a
  // note off would start (SAMPLE's release regions). Render side. By default the box's own note off (src kSrcBox).
  virtual void cut(uint8_t key) { midi(0x7F, 0x80, key, 0); }
  // The box and slot that hold it (S8f, 2026-11-29): register_slot binds it before it ever runs, so a block reads its
  // own box's sample pool and clock and names its USB-A sender (core/samples, core/clock, core/usbaout's box and slot).
  // A host of notes binds its copies to its own. Control side; 0, 0 until bound.
  virtual void bind(int box, int slot) { box_ = box, slot_ = slot; }
  int box() const { return box_; }
  int slot() const { return slot_; }

 protected:
  int box_ = 0, slot_ = 0;
};

// box: 0 .. kBoxes - 1; out of range: refused / nothing / null, whatever the call returns.
bool register_slot(int box, int slot, Proc* p);   // false: box / slot out of range or taken
void clear_slot(int box, int slot);               // the slot empty from the box's next block on (the Proc is not deleted)
Proc* slot(int box, int slot);                    // what is registered, null for empty
bool any(int box);                                // a slot of the box is filled: its process() has work
bool set_param(int box, int slot, int param, int value14);   // queued; false: dropped (empty slot, range, queue full)
void link_reset(int box);                         // every filled slot's link_reset() of the box, on its render side
bool midi(int box, int src, uint8_t status, uint8_t d1, uint8_t d2);   // to every filled slot of the box (queued)
// to slot s of the box only (queued; core/noteroute's sink); false: empty slot, range, queue full
bool midi_to(int box, int s, int src, uint8_t status, uint8_t d1, uint8_t d2);
// One slot's own note event (core/dsp's TRIG op: a trig from the box's own source, 2026-11-10; per box since S8f): the
// slot's midi() with src kSrcBox, render side, from the same queue, before process(). False: empty slot, queue full.
constexpr int kSrcBox = 0x7F;       // midi()'s src for the box's own trigs (devmidi's device numbers stay below it)
bool note(int box, int slot, uint8_t status, uint8_t d1, uint8_t d2);

// Mod points (decided 2026-11-10: "mod points in the route"; per box since S8f): the box's
// mod point id (0..kMods-1) carries its slot src's control output ctl onto its slot dst's param, at a depth (14 bits,
// 8192 none, 0 = -1, 16383 = +1 x the param's whole range). Before dst runs, each of its modulated params is set to its
// base (the last set_param, or the block's default from set_default) plus the sum of its points' ctl x depth, clamped;
// when the last point on a param goes, the base again. core/route places them (loop refusal, graph order: src runs
// before dst); queued as the params. Nothing crosses boxes. False: range, queue full.
bool set_mod(int box, int id, int src, int ctl, int dst, int param, int depth14);
bool set_mod_depth(int box, int id, int depth14);
bool clear_mod(int box, int id);
// a param's base before any set_param (core/dsp's PLACE: the block's defaults), not sent to the block
bool set_default(int box, int slot, int param, int value14);
// One slot's link_reset() (its notes ended: core/dsp's FREE, before the slot's points fade), render side, queued
bool reset_slot(int box, int slot);
// control side: box's render side has taken everything queued so far (a FREE's reset_slot among it)
bool drained(int box);

// Box b's render side, once a block: begin() drains its queue, run() runs one of its slots (if filled) with the slot's
// own channels (slot_in / slot_out: kSlots x kSlotIO buffers, slot s channel k at [kSlotIO s + k], route.h's slot
// channel numbering; null: none), end() closes the block. The engine calls run() in the box's route graph order.
void begin(int box);
void run(int box, int slot, const Block& b, float* const* slot_in, float* const* slot_out);
void end(int box);
// all three, every slot in slot order
void process(int box, const Block& b, float* const* slot_in = nullptr, float* const* slot_out = nullptr);
// control side, after clear_slot(box, s): the box's render side can no longer be inside s's Proc (it is between blocks,
// or began one after the clear); false: ask again later. What a cleared Proc's memory may be reused after.
bool released(int box, int slot);
// Which block runs now (S8g, 2026-11-29): run() names the box and slot whose process() it is inside, so a call a block
// makes without naming itself (shipped code's imports: core/recstream's scx_rec_*, scx_in_mask) knows its box and slot.
// Render side. False outside a process() call. Both boxes' render sides run on core 0 (pi/engine/audio_return.cpp, the
// OUT fill), one after the other and never nested; moving them onto two cores needs one of these a core.
bool current(int* box, int* slot);
// The slot's registrations so far (S8g): register_slot adds one. Another core that saw a slot hold a block tells "the
// same block" from "freed and placed again" (core/dsp builds every block of a slot at the same address). Any core.
uint32_t serial(int box, int slot);

struct Stats { uint32_t params, dropped, blocks, midi, notes, mods; };
Stats stats(int box);

}  // namespace proc
}  // namespace core
