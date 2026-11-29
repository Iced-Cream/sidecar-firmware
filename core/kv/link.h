// core/kv/link.h - 51 STORE in the engine: the host link's messages arrive on the control core (the Pi's core 3),
// the records live on the card, which only the card core (core 0) touches. from_host() queues a store op to the card
// core and runs a lock op (core/locks) at once; card_step() runs queued store ops against the card (core 0's loop,
// beside cardq::service); host_step() sends the answers to the Rytm (the control core's idle, core::to_rytm).
// Without a card core (the Mac core, a test) card_step() is called from the same loop. Portable.
//
// Per box (S8a, Q1a decided 2026-11-28): each box slot has its own record store (kv::Store and kv::Service, its own
// project and index) in its own folder - "/.rytm/store/..." run in the slot's CardScope, so /.rytm/<uid>/store, /.a4/...,
// /.dt/... (core/device state_path) - its own lock sets (core/locks) and its own project name. A message is the box's in
// hand (device::cur(), core/generic's Scope); the answers go back to that box (host_step, device::Scope).
#pragma once
#include <stdint.h>

namespace core {
namespace kv {
namespace link {

constexpr int kMsgMax = 160;   // a WRITE chunk: 8 header + 6 + 128 data + F7
bool from_host(const uint8_t* m, int n);   // control core: a 51 message; false: not 51 / queue full (counted)
// Another service's 51 ops (first..last), run on the control core in from_host before the card queue: the screen stack
// (18..1B) and the status (1C) since S8h. fn gets the whole message; its result is from_host's. False: no room (4).
using OpFn = bool (*)(const uint8_t* m, int n);
bool on_ops(uint8_t first, uint8_t last, OpFn fn);
int card_step(int max_ops);                // card core: up to max_ops queued ops run; returns how many
int host_step(int max_msgs);               // control core: answers sent; returns how many
void hello();                              // the link restarted: the box in hand's lock sets forgotten, its store index
                                           // kept (a store HELLO does the same in from_host; the Rytm's 35 does not)
// The generic engine: 51..53 through core::gen::set_store, a link reset (another box, not the Rytm's
// 35) through gen::on_link, the locks on
// the clock and the processor slots (locks::attach), a box leaving its slot through gen::on_slot_left (its locks, its
// store closed, its name). The platform then calls card_step (card core) and host_step (control idle). Boot, once,
// after gen::begin(). False: a listener had no room.
bool attach_generic();

// The project's name as the box's companion last sent it (04 NAME, control core): "" before one; *project its ID (may be
// 0). Box-less: the base box's (device::g_base). on_name: called (control core) each time a box's changes, with its slot;
// false: no room (2 listeners).
constexpr int kNameMax = 16;
constexpr int kBoxes = 2;   // box slots (core/device kLinks)
const char* project_name(int box, uint32_t* project = nullptr);
const char* project_name(uint32_t* project = nullptr);
using NameFn = void (*)(const char* name, uint32_t project, int box);
bool on_name(NameFn f);

struct Stats { uint32_t in, out, dropped_in, dropped_out, ops, names; };
Stats stats();
// A box's store (the card core's, read from any core): the open project, its records, what its service answered.
// Box-less: the base box's.
struct StoreStats { uint32_t project; int records; uint32_t hellos, reads, writes, keeps, refused; int last_refused; };
StoreStats store_stats(int box);
StoreStats store_stats();

}  // namespace link
}  // namespace kv
}  // namespace core
