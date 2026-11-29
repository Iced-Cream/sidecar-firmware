// core/screen/screen.h - the remote screen as a generic transport (2026-11-04, the engine strip-down): the Rytm's 128x64
// panel driven over 30..3F (rytm-mods 0026's screen part, unchanged on the wire; sim/protocol.py, core/ui/README.md),
// with no page of its own. What the engine itself shows is the connect splash at the Rytm's hello and short popups
// (the pairing code); everything else is a client's: one Client draws a frame into a ui::Canvas and takes the keys and
// encoders while the page is open. With no client, a page the Rytm opens is closed again at once (3A 0 0: stock).
// core/ui/remote.cpp's pages stay in the tree, unwired.
//
// Wire (the 0026 subset this uses):
//   Rytm -> host  30 <page> <on> <reason>   31 <key hi> <key lo> <down>   32 <enc> <delta + 64> <func>
//                 35 <uptime hi> <uptime lo> <caps>   (3B <kit> and the rest: ignored)
//   host -> Rytm  38 tiles, 3D / 3E text, 39 commit, 3A <page> <on>, 3C keepalive, 37 the catch mask, 36 <ticks> splash
// One screen a slot (S8h, design section 6): every call below is for the slot in hand (core/device's device::cur(): the box
// whose message is being handled, device::g_base outside any Scope), except where it says Pi-wide. Each box has its own
// registered clients, stack, page, hello, splash and popups, and its frames go to its own box. A client's callbacks run
// in its slot's Scope (device::cur().index says whose screen it is). As S8h decided, a client for both boxes registers
// one Client struct per slot (docs/pi-display.md), since both boxes may have it open at once. Each box's panel (canvas
// size, encoders, key codes, the default catch mask) is screen/panel.h's: the box's 1B table, else its profile. key() and
// enc() get the box's raw code and index; screen::key_of(code) names the key on the slot in hand's box (YES, TRACK3 ..).
// Threads: sysex() and tick() on the control side (the Pi's core 3). Portable.
#pragma once
#include <stdint.h>

#include "ui/ui.h"

namespace core {
namespace screen {

struct Client {
  const char* name;
  void (*draw)(ui::Canvas& c, uint32_t ms);       // the whole frame (the transport diffs it against what was sent)
  void (*key)(int code, bool down);               // 31 (only while the page is open)
  void (*enc)(int e, int delta, bool func);       // 32
  void (*opened)(bool on, int page);              // 30: the Rytm opened (page) / closed it
  // the catch mask (37, kMaskBytes): which keys and encoders the page takes; null: the box's default (panel.h
  // default_mask: navigation, the keys that open stock pages, every encoder of that box)
  const uint8_t* mask;
  // the screen stack (below): the client's page came on top (true) or was covered by another page (false); it keeps its
  // state either way. Optional.
  void (*shown)(bool on);
};
constexpr int kMaskBytes = 3 + 37;
void set_client(const Client* c);   // null: none (a page the Rytm opens goes back to stock); also registers it (below)
const Client* client();             // the one drawing now: the stack's top client, else set_client's
void request(bool open);            // 3A 0 <open>: the host opens / closes the page; with the stack, want(set_client's)
void redraw();                      // the client's frame changed: drawn at the next tick (at most every 25 ms)
bool open();

// The screen stack (S8h; sim/protocol.py 51 ops 18-1C / 58-5C). A box whose hello (35) has caps bit 4 holds a stack of
// open pages, box-drawn and Pi-drawn, and tells the Pi which Pi client is on top (19); the Pi draws only that one and
// gives it the keys. Clients register here and get an id 0..15 the box lists: 58 unsolicited (7F) in answer to the hello's
// bit 4 (so the box knows this Pi runs the stack: an older Pi gets nothing of 18..1C) and on a change, and 18 -> 58.
// A top client gets opened(true) the first time and shown(true); covered, shown(false) and nothing more (no frames, no
// keys, state kept); its entry leaving the box's stack (1A) gives opened(false). A box without bit 4: set_client's
// client alone, through 30 / 3A as before. A new hello closes every client (opened(false)); the box sends its stack
// again, bottom to top.
constexpr int kMaxClients = 16, kNameLen = 8;
constexpr uint8_t kNone = 0x7F;
constexpr uint8_t kCapsStack = 1u << 4;
constexpr uint8_t kOnPiDisplay = 1;   // 19 / 1A flags bit 0: the Pi display (S8k), not this box's screen
// Where 19 / 1A with kOnPiDisplay go: the registered client to open (true) or close on the Pi display, for the box whose
// message it is (the platform: core/pidisplay, slot device::cur()). Null: counted and dropped. Not kept by reset().
using PiDisplayFn = void (*)(const Client* c, bool open);
void set_pi_display(PiDisplayFn f);
int register_client(const Client* c);   // its id, the same one again if already registered; -1: full or null
int register_client_at(int slot, const Client* c);   // the same, for that slot's box (-1 also: no such slot)
void unregister_client(const Client* c);
bool stack();                           // the box runs the stack (its last hello said bit 4)
int top();                              // the client on top, kNone: a box-drawn page or nothing
bool want(const Client* c, bool open);  // 5A: the client opens its own page (pushed on top) or closes it; false: no
                                        // stack on this box, or the client is not registered. The box opening pages
                                        // (a box mod's sc_screen_open_pi) is the recommended way; this is for a page
                                        // no box action can start, since it takes the screen and keys from the user.
uint8_t box_keys();                     // 1B: the box's key-code table (1 Rytm MKII, 2 A4 MKII), 0 not said yet; the
                                        // panel in use is screen::panel() (panel.h), which falls back to the profile
bool store_op(const uint8_t* m, int n); // a whole 51 message with an op 18..1B (core/kv/link.cpp, control core)
bool is_stack_op(uint8_t op);           // 18..1B
bool attach();                          // 18..1B through core/kv/link.cpp's on_ops (boot, once)

// The Rytm's hello (35): caps (bit 0: it understands 36), how many so far
int caps();
uint32_t hellos();
bool greeted();

// The connect splash's lines (the network's address: "" none, then "USB AUDIO+MIDI")
void set_address(const char* ip);   // Pi-wide: every box's splash

// A popup on the Rytm's screen (through 36, every key and knob staying the Rytm's): hold_ms 0 = 0.8 s, at most 30 s;
// over: drawn over an open page too (the pairing code), else refused while a page is open, the splash runs or an
// `over` popup is owed. False: the Rytm cannot show one (no 36 in its hello) or it was refused.
// An `over` popup is Pi-wide (design section 3): shown on every box's screen that can (true: at least one); any other
// popup is the slot in hand's box's only. popup_end: every box's.
constexpr uint32_t kPopupMaxMs = 30000;
bool popup(const char* l1, const char* l2 = nullptr, uint32_t hold_ms = 0, bool over = false);
void popup_end();
uint32_t popups();          // shown so far
uint32_t status_popups();   // of them, not `over`

bool sysex(const uint8_t* d, int len);   // a whole 30..3F: true if it was one
void tick(uint32_t ms);                  // every slot's screen, each in its slot's Scope
void resync();                           // records lost: everything owed goes again (a whole frame, the mask)
void slot_left();                        // the slot in hand's box left (core/generic slot_left, in its Scope): its open
                                         // clients get opened(false), its screen starts as at boot; its registered
                                         // clients stay registered for the next box there
void reset();                            // every slot's (tests)

struct Stats { uint32_t opens, closes, frames, tiles, keepalives, keys, encs, hellos, splashes, bad, bytes; };
Stats stats();
struct StackStats { uint32_t tops, closed, lists, wants, mode_ignored, bad, pi_display; };
StackStats stack_stats();
// One slot's screen by its index, whichever slot is in hand (S8: /status shows every box's screen, not the base box's
// alone). Any core: plain reads of the control core's state, a stale value at worst. client: the one drawing now (the
// stack's top client, else set_client's), null none; registered: its registered clients; slot out of range: all zero.
struct View {
  bool open, greeted, stack;
  int caps, registered;
  uint8_t top, keys_table;
  const char* client;
  uint32_t hellos, opens, frames, popups, bad;
};
View view(int slot);
}  // namespace screen
}  // namespace core
