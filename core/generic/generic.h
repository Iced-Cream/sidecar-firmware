// core/generic/generic.h - the stripped engine's core (2026-11-04, docs/pi-engine.md "Generic engine"): the Rytm's
// host-link SysEx routed to the generic services and nothing else. What it keeps of the engine core:
//   4F        the device hello (core/device: the Rytm's profile; its state folder)
//   0D        a folder of the card for the Rytm's file browser (core/browse: 0E answers; rytm-mods 0023)
//   35        the Rytm's hello: the link reset (on_link) and the remote screen (core/screen)
//   2C / 2D   the Rytm's step clock (core/clock)
//   30..3F    the remote screen's transport (core/screen), no page of its own
//   51..53    STORE (core/kv: records on the card, the Pi-side locks, 04 NAME the project's name and ID)
// Every other command is counted and dropped: no Rytm mod has a Pi side of its own here (the old engine's machines,
// send FX, sequencer and pools are in git history only). The card: core/fmt's atomic writes and the boot sweep,
// core/device's state folder, the card queue (core/msamp/cardq) the platform runs.
//
// Threads: begin() once at boot; sysex(), tick() and the idle steps on the control side (the Pi's core 3). Portable.
#pragma once
#include <stdint.h>

namespace core {
namespace gen {

bool begin();                            // the card's state (false: no card)
void sysex(const uint8_t* d, int len);   // a whole F0 .. F7 from the host link (transport 0): sysex_link(0, ...)
// A whole F0 .. F7 from transport t (core/device/device.h slot_of): 0 the platform's host link (the Rytm's USB MIDI, or
// the emulator's TCP link), 1 a second Elektron box's USB MIDI (pi/engine/link1.h). Handled, and answered, as the box of
// the slot the transport is on; a box's hello takes slot 1 (answered kWait while slot 1 is another box's).
void sysex_link(int t, const uint8_t* d, int len);
void sysex_slot(const uint8_t* d, int len);   // a message of the slot in hand (device::Scope)
void tick(uint32_t ms);                  // every pass of the control loop
bool idle_save();                        // one step of the card's writes (true: it did work)

using LinkFn = void (*)(const char* why);
bool on_link(LinkFn f);                  // the link reset's listeners (4); false: no room
// A box left its slot (core/device release; slot_left, in that slot's Scope, after the slot's clock, routes and processors
// are reset): the per-box services registered here forget what they held for it (core/kv: the slot's locks and STORE).
using SlotFn = void (*)(int slot);
bool on_slot_left(SlotFn f);             // listeners (4); false: no room

constexpr uint8_t kStoreFirst = 0x51, kStoreLast = 0x53;
using StoreFn = bool (*)(const uint8_t* d, int len);
void set_store(StoreFn f);               // 51..53's handler (core/kv's attach_generic; null: dropped)

// dropped: Sidecar messages (F0 7D 52 54) no service took; foreign: other SysEx the Rytm sent (its own replies to a
// computer's requests, which the router passes on to the computer): not for the engine, so not dropped; other_slot: a box's
// messages while its slot is not the base slot (core/device/device.h g_base), whose box alone the services serve until they
// are per box (port plan S8); unrouted: messages on a transport that goes nowhere yet (attach order: before its box's
// hello or 35, or after its box left)
struct Stats { uint32_t messages, dropped, hellos; uint8_t last_dropped; uint32_t foreign, other_slot, unrouted; };
Stats stats();
}  // namespace gen
}  // namespace core
