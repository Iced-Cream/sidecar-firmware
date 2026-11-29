// core/noteroute/noteroute.h - note routes (port plan S8l, decided 2026-11-28, scope section 8 "Keyboards (keys-in)"):
// a box's mod asks for a keyboard's notes - a USB-A MIDI device (core/devmidi) or the computer's MIDI on the box's own
// USB-C port - by device and channel, to go to one of its own box's processor slots (core/proc: an instrument, a
// TRIG -> MIDIOUT graph). sidecar-main rebuilds the old SELECTED / CHANNEL keys-in by moving its route. Nothing else
// changes: thru to both boxes (devmidi's step 1, usba=thru|off) stays as it is, this service only reads what the
// platform feeds it and never consumes, delays or alters what thru forwards.
//
// What a route carries: the channel voice messages (8x note off, 9x note on, Ax poly pressure, Bx control change, Cx
// program, Dx channel pressure, Ex pitch bend) of its source and channel, so bend, the mod wheel and sustain play with
// the notes. Not realtime (clock, transport: core/clock and the USB-A output rules), no SysEx.
//
// Decisions (2026-11-28, S8l):
//   - "its own box's slots" = the asking box's processor slots, numbered 0..kSlots-1 (0..3) in that box. A route can only name a slot
//     of the box that asked: the box is the link the request came on, never a field of the request.
//   - Sources: 0..3 a USB-A device in plug order (devmidi's src), 0F any USB-A device, 10 the asking box's own USB-C
//     MIDI port. Another box's USB-C port cannot be routed (the S8c rule: the computer's MIDI reaches only that port's
//     box). 2B DEVICES names the USB-A devices, so a mod can pick a keyboard by name.
//   - Channel 0..15, or 7F any channel.
//   - One message reaches a slot once, however many of the box's routes match it (no doubled note-ons).
//   - Held notes: a note-on a route delivered is remembered (per route, per source, per channel); its note-off goes to
//     the slot that got the note-on, and only there. When a route moves (29), closes (2A), its box's link resets (a
//     box HELLO / another box) or its source goes (unplug, USB-C port gone), every note it still holds gets its
//     note-off (8x n 0) and every channel it left sustained a CC 64 0, at once. A slot that was freed (core/dsp FREE)
//     loses its held notes without note-offs (no processor to tell); its routes stay open for a new processor.
//   - Both boxes keep their own table of kRoutes routes; route numbers are per box.
//   - A link reset also drops the box's queued answers.
// Open (the owner's, asked 2026-11-29): whether a processor slot gets keyboard notes only through a note route. Until
// then devmidi still gives every USB-A message to every filled slot of box 0 as well, so a routed slot of box 0 hears it
// twice.
//
// Host link (51 STORE, version 1, box <-> Pi; sim/protocol.py "note routes"):
//   box -> Pi  28 NOTES   <seq> <owner> <src> <chan> <slot>            a new route; answer 68 or 69
//              29 RENOTE  <seq> <owner> <route> <src> <chan> <slot>    re-aim an owned route; answer 68 or 69
//              2A UNNOTE  <owner> <route | 7F every route of owner>    no answer
//              2B DEVICES <seq>                                        answer 6A
//   Pi -> box  68 NOTED   <seq> <owner> <route>
//              69 REFUSED <seq> <owner> <code>      3 full, 5 bad (a field out of range, not the owner, no such route)
//              6A DEVICES <seq | 7F> <n> {<src 0..3> <len> <name, up to 24>} x n   the USB-A devices present; also
//                         unasked (seq 7F) to every box after a plug or unplug
//   6B is kept free for the service.
//
// Wiring (2026-11-29, after S2):
//   - core/generic: a box's 51 note-route ops reach sysex(box) before the base-slot gate (both boxes served); tick() sends
//     each box's answers on its own link (device::Scope). Its 35, its store HELLO (51 00) and another profile taking its
//     slot (4F) -> reset(box); a periodic 4F keeps the routes.
//   - sink: proc::midi_to(box, slot, src, ...); names: devmidi::name.
//   - core/devmidi: every channel message -> feed(src, -1, ...) (its unplug note-offs too); plug / unplug -> plugged(),
//     unplug -> gone(src).
//   - core/dsp: a freed processor -> slot_freed(box, slot).
//   - Not yet: the USB-C feed, the gadget's per-cable MIDI OUT path with the cable's box (S8c); gone(kUsbC, box) when
//     that port goes. A box whose slot simply frees keeps its routes until the next box's hello or its own.
//
// Threads: everything on the control side (the Pi's core 3), one producer; the sink is called from feed / the
// releases on that side (core/proc queues to the render side). Portable (Pi, Mac core, Linux tests).
#pragma once
#include <stdint.h>

#include "../proc/proc.h"

namespace core {
namespace noteroute {

constexpr int kBoxes = proc::kBoxes;   // the Pi's box slots
constexpr int kRoutes = 8;       // per box
constexpr int kSlots = proc::kSlots;   // a box's processor slots (core/proc kSlots: 4 a box, S8d)
constexpr int kUsbADevices = 4;  // core/devmidi kSrcs
constexpr int kNameLen = 24;     // core/devmidi kNameLen
constexpr uint8_t kUsbAAny = 0x0F, kUsbC = 0x10, kAnyChan = 0x7F, kEvery = 0x7F, kUnasked = 0x7F;
enum Op : uint8_t { kNotes = 0x28, kRenote = 0x29, kUnnote = 0x2A, kDevices = 0x2B,
                    kNoted = 0x68, kRefused = 0x69, kDeviceList = 0x6A };
enum Code : uint8_t { kFull = 3, kBad = 5 };

// box, its processor slot, the source, one channel voice message (proc::midi_to)
using SinkFn = void (*)(int box, int slot, int src, uint8_t status, uint8_t d1, uint8_t d2);   // src: 0..3 or kUsbC
using NameFn = const char* (*)(int src);   // a USB-A device's name, "" or null when none (devmidi::name)

void set_sink(SinkFn f);
void set_names(NameFn f);

bool is_op(uint8_t op);
// a whole 51 message with a note-route op from box `box`; false: malformed, refused or not ours (answers queued
// for NOTES / RENOTE / DEVICES either way)
bool sysex(int box, const uint8_t* m, int n);
// box's next queued answer, whole F0..F7; 0: none (or it was longer than cap: dropped, counted in ops_bad)
int take_answer(int box, uint8_t* out, int cap);

// one message from a source: src 0..3 a USB-A device (box ignored), kUsbC the USB-C port of `box`
void feed(int src, int box, uint8_t status, uint8_t d1, uint8_t d2);
void gone(int src, int box);        // the source left: its held notes released on every route
void plugged();                     // a USB-A device came or went: 6A (unasked) queued for every box
void reset(int box);                // the box's link reset / store HELLO: its routes released and closed
void slot_freed(int box, int slot); // the processor went: held notes into it forgotten, routes kept

// tests / /status / console
struct Route { bool open; uint8_t owner, src, chan, slot; int held; };   // held: notes held now
Route route(int box, int r);
struct Stats { uint32_t opened, moved, closed, refused, delivered, released, ops_bad; int open; int last_refused; };
Stats stats(int box);
void clear_all();                   // every box's routes closed without note-offs, answers and stats dropped (tests)

}  // namespace noteroute
}  // namespace core
