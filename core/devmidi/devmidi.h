// core/devmidi/devmidi.h - the MIDI devices in the Pi's USB-A ports (2026-11-04, the engine strip-down): a keyboard, a
// controller, an interface, anything that is not the Rytm and not another Elektron box. A generic service: no routing
// of its own (the full engine's core/keys picked the Rytm's selected track, played the poly voices and recorded into the
// Pi's sequencer: cut). Each device's messages go
//   1. to every connected box, unchanged (thru, on by default): the Sidecar as a USB MIDI hub. Two boxes hear the same
//      stream, like a MIDI thru chain; each box's own channel and clock-receive settings decide what it acts on. No
//      per-box choice and no new setting: usba=thru|off is Pi-wide (S8b, scope section 8, decided 2026-11-28). One
//      forward per box slot (set_forward(box, f)); a slot without one hears nothing;
//   2. to the processor slots (core/proc: Proc::midi) only through a box's note routes (core/noteroute; decided
//      2026-11-29: a slot gets keyboard notes only through a route, never every USB-A message);
//   3. to the listeners (on_midi), on the control side: what a later service wants of them.
// Channel messages and the one-byte realtime ones (clock, start, continue, stop); no SysEx, no song position. A device
// pulled out (or thru turned off) with notes still held: their note-offs go everywhere the note-ons went (every box's
// forward; a box that came after the note-on gets a note-off it never needed, which is harmless).
//
// Threads: the control side (the Pi's core 3) for everything here; the platform queues the USB packets to it and sends
// what goes to each box (set_forward) between that box's own messages. Portable.
#pragma once
#include <stdint.h>

namespace core {
namespace devmidi {

constexpr int kSrcs = 4;   // devices, in plug order
constexpr int kNameLen = 24;
constexpr int kBoxes = 2;  // the Pi's box slots (device::kLinks, proc::kBoxes)
using ForwardFn = void (*)(uint8_t status, uint8_t d1, uint8_t d2);
using ListenFn = void (*)(int src, uint8_t status, uint8_t d1, uint8_t d2);

void set_forward(int box, ForwardFn f);   // the platform's way to box slot box (null: nothing goes to that box)
void set_forward(ForwardFn f);            // box slot 0's (the Pi's one forward, to the Rytm, until the per-box wiring after S6)
bool on_midi(ListenFn f);        // 4 listeners; false: no room
void set_thru(bool on);          // to the boxes or not (off: the held notes' note-offs sent to every box first)
bool thru();

void plugged(int src, bool on, const char* name);              // a device came (on) or went
void midi(int src, uint8_t status, uint8_t d1, uint8_t d2);    // one message from device src

bool present(int src);
const char* name(int src);       // "" when none
// forwarded: messages sent to a box (one per box: a message to two boxes counts 2); to_slots: messages a note route
// delivered
// Out to the devices (2026-11-10, MIDIOUT on the library; S8f: core/usbaout's ChannelFn, so every box's sends pass S8b's
// rules first): channel messages queued for the USB-A devices (one producer: the boxes' render sides, one context on
// the Pi, usbaout.h; one consumer: the platform's USB loop, core 0 on the Pi, which sends them without waiting:
// pi/engine/midiout_q.h). dst 0 every device, 1..kSrcs device dst. False: the queue is full (dropped, counted). take_out:
// the next as a USB MIDI event packet word (little-endian: CIN in the low nibble, the dst in the cable nibble, the bytes
// above; the platform sends it on cable 0).
bool out(int dst, uint8_t status, uint8_t d1, uint8_t d2);
bool take_out(uint32_t* w);
struct Stats { uint32_t messages, forwarded, to_slots, released, ignored, out, out_dropped; };
Stats stats();
}  // namespace devmidi
}  // namespace core
