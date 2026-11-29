// core/usbaout/usbaout.h - the rules for what the boxes send to the Pi's USB-A MIDI devices (S8b, scope section 8,
// decided 2026-11-28; the rule of #48's c55ec58, decided 2026-11-26, rewritten without core/midim, which the strip
// removed). The sender itself is S8f's (voice-graphs' MIDIOUT on core/dsp, its queue devmidi::out); this file holds
// only what decides what reaches the devices, so both boxes' senders go through one place.
//
// The rules:
//   1. Nothing goes to USB-A unless a box's mod asks: a sender (a box's processor slot with a USB-A destination) is
//      registered with set_sender(box, slot, true) and cleared with false. Nothing here sends on its own.
//   2. Channel messages from both boxes are merged to the devices (channel()): no filter by box; keeping parts apart is
//      the mods' job (their MIDI channels). Only channel messages (80..EF) go this way: no SysEx, no realtime byte, so
//      no mod can put a clock on USB-A past rule 3.
//   3. Clock and transport (F8 FA FB FC): a box's go to USB-A only while that box's senders, and no other box's, are
//      registered (a device follows one clock). None while both boxes send there, none while no box does. Relayed as
//      they come, never re-timed and never made up: when the sole sender changes (a second box starts sending, the one
//      box stops, a box leaves) no stop or start is sent for it; the devices hear whatever the new sole box sends next.
//   4. A box leaving its slot (gone(box)) ends its senders.
//
// Threads: set_sender / gone may be called from any side (the senders are one word, changed atomically). channel()
// and its ChannelFn run on the side that sends channel messages: both boxes' render sides for S8f's MIDIOUT. On the Pi
// both boxes' render sides (their OUT fills with the processor slots) run in core 0's xHCI interrupt, one context, so
// the ChannelFn (devmidi::out's queue) and the channel / refused counts have one producer; a platform that ran the two
// boxes' render sides on different cores would need one queue per box. realtime() and its RealtimeFn run on the side
// that has the boxes' realtime bytes (the control side, core 3). The two paths never share a callback. Portable.
#pragma once
#include <stdint.h>

namespace core {
namespace usbaout {

constexpr int kBoxes = 2;    // the Pi's box slots (device::kLinks, proc::kBoxes)
constexpr int kSenders = 4;  // a box's processor slots (proc::kSlots): one sender each
constexpr int kAll = 0;      // channel()'s dst: every USB-A device; 1..4 device 1..4 in plug order (devmidi's src + 1)

using ChannelFn = bool (*)(int dst, uint8_t status, uint8_t d1, uint8_t d2);   // false: dropped (a full queue)
using RealtimeFn = void (*)(uint8_t status);                                   // to every USB-A device

void set_channel_out(ChannelFn f);    // null: channel messages are dropped
void set_realtime_out(RealtimeFn f);  // null: realtime bytes are dropped

// rule 1: box's processor slot slot sends to USB-A (on) or not; idempotent
void set_sender(int box, int slot, bool on);
// rule 4: every sender of box ends (it left its slot, or another box took it)
void gone(int box);
uint32_t senders();   // bit box * kSenders + slot
bool sends(int box);  // box has at least one sender
int sole_box();       // the box whose senders alone are registered; -1 when none or both send

// rule 2: one channel message (80..EF) from box to dst; false when refused (not a channel message, bad box or dst) or
// dropped by the ChannelFn
bool channel(int box, int dst, uint8_t status, uint8_t d1, uint8_t d2);
// rule 3: one realtime byte from box's own MIDI (F8 FA FB FC; anything else refused); true when it went to USB-A
bool realtime(int box, uint8_t status);

struct Stats {
  uint32_t channel[kBoxes];   // channel messages that went out, per box
  uint32_t refused;           // channel() calls refused or dropped
  uint32_t clock[kBoxes];     // realtime bytes that went out, per box
  uint32_t held_both;         // realtime bytes held: both boxes send
  uint32_t held_none;         // realtime bytes held: their box does not send (no box, or only the other)
};
Stats stats();
void reset();   // tests: senders, outputs and stats cleared
}  // namespace usbaout
}  // namespace core
