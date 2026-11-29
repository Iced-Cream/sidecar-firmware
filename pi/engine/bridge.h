// pi/engine/bridge.h - the engine core as plain functions for the kernel's Circle-compiled files (kernel, cores,
// guard, console): bridge.cpp is compiled hosted, with the core, onto core/generic, core/screen, core/clock, core/proc,
// core/kv, core/browse and core/devmidi (docs/pi-engine.md "Generic engine").
#pragma once
#include <stdint.h>

namespace core { namespace code { struct Board; } }

namespace bridge {
// shipped code's board (code_mmu.h on the Pi; null in host tests): before begin(), which carves the code arena
void set_code_board(const core::code::Board* b);
bool begin(void (*to_host)(const uint8_t* m, int n));   // core::hooks.to_rytm = to_host; the card's state (false: no card)
void sysex(const uint8_t* d, int len);                  // a whole F0 .. F7 from the Rytm (core::gen::sysex)
void sysex_link(int t, const uint8_t* d, int len);      // from transport t: 1 the second box's USB MIDI (link1.h; core::gen::sysex_link)
bool idle_save();                                       // one step of the card's writes and the answers owed (true: work)
bool take_restart();                       // another box needs its state folder (core/device/device.h): reboot
void tick();                               // the control core's loop, every pass: the queues below, then core::gen::tick

// Popups on the Rytm's own screen (core/screen): dropped when the Rytm cannot take one. rui_popup and screen_address are
// core 0's (the stats tick): they queue, and tick() hands them to the screen, which is the control core's alone.
// rui_popups counts the status popups shown.
void rui_popup(const char* line1, const char* line2);
uint32_t rui_popups();
void screen_address(const char* ip);       // the network's address for the connect splash
// The Pi-wide part of the status reply (core/pistatus, 51 1C / 5C; S8h), from core 0's stats tick once a second:
// handed over as the address is. wifi 0 off, 1 joining, 2 up, 3 own access point; temp_c 0 unknown. link: each slot's
// route to the computer (core/pistatus kLink*: 0 USB-C, 1 the Teensy relay, 2 USB-A only), -1 not known (the slot's
// transport then says it).
struct PiStatus { uint8_t wifi; uint8_t temp_c; char ip[24]; int8_t link[2]; };
void status_pi(const PiStatus& s);
// The pairing code on the Rytm's screen (pi/engine/paircode.h, paircode_pi.h): a 30 s popup, over an open page too
bool pair_popup(const char* line);         // FALSE: the Rytm would not take it (paircode_pi::ShowFailed)
void pair_popup_end();                     // a device paired: take it off now
uint32_t rytm_hellos();                    // the Rytm's hellos so far (a new one: paircode_pi::RytmHello)
bool rytm_greeted();
void rytm_gone();                          // the Rytm's USB MIDI removed: the link reset
void rytm_resync();                        // records for the Rytm were lost: the screen sends what it owes again
void screen_test();                        // scrtest=1: a test Pi client "SCRTEST" a box slot (QEMU gates only)
uint32_t scrtest_keys(int slot);           // its keys and turns so far (/status boxes[].screen.testKeys)

// The Pi-attached display (core/pidisplay, S8k; pi_display.h): the panel and its touch source from core 0 at boot, taken
// over by tick() on the control core, which then reads the touches (at most a few a pass) and draws. The pairing code's
// popup and the network's address (above) go to the display too.
using PanelPut = void (*)(void* ctx, int x, int y, int w, int h, const uint16_t* px, int stride);
using TouchTake = bool (*)(int* x, int* y, bool* down);   // the next touch event, false: none
void pidisplay_attach(int w, int h, PanelPut put, void* ctx, TouchTake take);
// core 0 (the stats tick): a Rytm is in slot 0 (its stream or its USB MIDI as the host link). tick() names the slots on
// the display from it and the slots' boxes (core/device), and a box leaving its slot closes its pages there.
void rytm_present(bool on);

// The card queue (core/msamp/cardq.h): card_worker(true) at boot (cmdline cardq=1, the default): core 0's loop runs the
// card requests (card_service, at most n a call: the count run; 51 STORE's ops and the card browse's reads too) while
// card_busy() holds uploads off. Off: the control core runs them itself.
void card_worker(bool on);
int card_service(int n);
bool card_busy();

// The USB-A MIDI devices (core/devmidi.h), from the control core: a plug / unplug, a message, the way to the Rytm
void devmidi_plugged(int src, bool on, const char* name);
void devmidi(int src, uint8_t st, uint8_t d1, uint8_t d2);
void devmidi_set_forward(int box, void (*f)(uint8_t, uint8_t, uint8_t));   // box slot box's way out (S8b)
// The computer's channel messages on the USB-C MIDI port of the box in slot `box` (S8c part 2), from the control core: to
// that box's note routes (core/noteroute kUsbC); st 0: that port went (held notes released)
void usbc_note(int box, uint8_t st, uint8_t d1, uint8_t d2);
// The voice graphs' Pi wiring (S8f, after S6). box_realtime: one realtime byte (F8 FA FB FC, F2 with spp in 16ths) of the box
// in slot `slot`, from the control core (cores.cpp RealtimeIn): onto that slot's MIDI clock (core/clock Clock::realtime: CLFO's
// clock) and through S8b's USB-A rule 3 (core/usbaout realtime). usba_realtime_out: where rule 3's bytes go (cores.cpp: a
// queue to core 0's USB-A loop); set before the first box_realtime. MIDIOUT's channel messages need nothing here:
// begin() points usbaout's ChannelFn at devmidi::out, which kernel.cpp's USB-A loop drains (devmidi::take_out).
void box_realtime(int slot, uint8_t st, uint16_t spp);
void usba_realtime_out(void (*f)(uint8_t st));
// /status "samples" (each box's pool, core/samples) and "usbaOut" (core/usbaout's senders and counts, devmidi's out queue);
// the console's samples (the control core; any core reads the counts: a stale value at worst). 0: no room.
int voice_json(char* out, int cap);

// "store":{files,bytes,ready,unwritten,oldestMs,held,heapFree} (docs/pi-engine.md); heap_free: the kernel's
// CMemorySystem::GetHeapFreeSpace(HEAP_LOW)
int store_json(char* out, int cap, unsigned long heap_free);
const char* project();                     // the Rytm's project name ("" none yet)
uint32_t to_host_dropped();
// The guard's fault and overrun lines name a voice's machine: none renders in this engine ("-", 0)
const char* machine_name(int voice);
uint32_t machine_gen(int voice);
// /status's generic members ("generic", "clock", "proc", "screen", "devmidi", "browse", "dsp", "code"); the console's
// gen, clock, proc, dsp, dsp?, code, samples, rec, rectest=<box>[:off], rui, rui=on|off, usba, usba=thru|off, browse
// (the control core; false: not one of them)
int generic_json(char* out, int cap);
// /status "slots" (core/device/device.h, port plan S2): the two box slots as [{"slot","box","name","hello","folder","stream",
// "base","dropped"}]. box / name: the box's short and full name (its hello's profile; slot 0 with no hello: the Rytm when it
// is there, rytm; a stock box that streams without a hello: the profile of its stream), null none; stream[k]: the name of slot k's Overbridge stream (CObUsb), null
// none. Plain reads of the control core's state (core 0, a web task): a stale value at worst.
int slots_json(char* out, int cap, const char* const stream[2], bool rytm);
// /status "boxes" (S8): per slot its box (as "slots"), its clock, screen (core::screen::view), store, lock sets, route,
// DSP and processor slots, and whether the MIDI bridge serves it (bridge_slot, -1 none), each slot in the same shape.
// Plain reads (core 0, a web task). 0: no room
int boxes_json(char* out, int cap, const char* const stream[2], bool rytm, int bridge_slot);
// One slot's entry of "boxes" (no comma, no brackets): also the /ws topic box@k (S8i). stream: slot k's stream name, null none
int box_json(int k, char* out, int cap, const char* stream, bool rytm, int bridge_slot);
// The /ws topic "boxes" (S8i): {"slots":[{"slot","box","name","uid","label","folder"} or null per slot]}
int box_list_json(char* out, int cap, bool rytm);
// The /ws topic clock@k (S8i): {"tracks","transport","pattern","bpm10","ticks"}, slot k's own clock (core/clock)
int clock_json(int k, char* out, int cap);
bool generic_command(const char* p, char* out, int cap);
// The console's box selector (core/device/device.h box_prefix): "box=S:<command>" runs <command> through run(ctx, command)
// inside slot S's Scope (S 0..1, or rytm / a4 / dt). False: no selector (p is the base box's, as ever). A selector naming
// no box attached is logged and taken. The control core (CEngineCores::Command).
bool box_command(const char* p, void (*run)(void* ctx, const char* cmd), void* ctx);
int transport_slot(int t);   // the slot transport t's box is (core::device::route_of), -1 none; any core (two loads)
// /status "rec" (core/recstream, S8g): each box's streams [{"ready","transport","starts", counts, "streams":[["path",
// state, slot, channels, bits, frames, lost]]}]; plain reads (core 0, a web task). 0: no room
int rec_json(char* out, int cap);
// A Pi hook for a box leaving its slot (core::device::g_slot_left), run after the generic services' own reset, in that slot's
// Scope on the control core: its PLAY no longer holds the card's waits (S6, #48). Once, after begin()
void on_slot_left(void (*f)(int slot));
}  // namespace bridge
