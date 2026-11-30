// core/generic/generic.cpp - see generic.h.
#include "generic/generic.h"

#include <string.h>

#include "browse/browse.h"
#include "clock/clock.h"
#include "core_port.h"
#include "device/audio.h"
#include "device/device.h"
#include "device/sidecar_dir.h"
#include "devmidi/devmidi.h"
#include "dsp/dsp.h"
#include "fmt/fmt.h"
#include "hooks.h"
#include "noteroute/noteroute.h"
#include "platform.h"
#include "proc/proc.h"
#include "route/route.h"
#include "samples/samples.h"
#include "pistatus/pistatus.h"
#include "screen/screen.h"
#include "usbaout/usbaout.h"

namespace core {
// core/host_link.h's link reset, which core/device calls when another box takes the link: here, the generic listeners
void link_reset(const char* why);
void slot_gone(int slot);   // a slot's box went: its route, DSP slots and processors reset (below)

namespace gen {
namespace {
constexpr int kListeners = 4;
LinkFn g_link_fn[kListeners];
SlotFn g_slot_fn[kListeners];
StoreFn g_store;
Stats g_st;
uint32_t g_reset_ms;
bool g_reset_any;
static_assert(clock::kSlots == device::kLinks, "a step clock per box slot");
const device::Profile* g_clock_box[clock::kSlots];   // the box each slot's clock last had (null: the Rytm, or none yet)
// The slot in hand's clock, its track count following the box in it (a new box there: its clock starts unknown)
clock::Clock& clock_slot() {
  const device::Link& l = device::cur();
  const int i = l.index < clock::kSlots ? l.index : 0;
  clock::Clock& c = clock::slot(i);
  if (l.box != g_clock_box[i]) {
    g_clock_box[i] = l.box;
    c.reset();
    c.set_tracks(clock::tracks_for(l.box));
  }
  return c;
}
static_assert(device::kLinks == route::kBoxes && device::kLinks == proc::kBoxes, "a route and processor slots per link slot");

// A box with no audio row (a profile without Overbridge audio): its route has no channel to take or give
constexpr out::Device kNoAudio = {"no audio", 0, {0, 0}, {0, 0}, {0}, {0}, {}, {out::kNoChannel, out::kNoChannel}, 0, 0, out::kPerVoice};
// The box each slot's route and processor slots are for (S8d): a new box in a slot (a hello, the slot left) closes that
// slot's points, frees its DSP slots and resets its processors, and gives its route the box's channels.
const device::Profile* g_seen[device::kLinks];
bool g_seen_any[device::kLinks];
void sync_boxes() {
  for (int b = 0; b < device::kLinks; ++b) {
    const device::Profile* p = device::g_links[b].box;
    if (g_seen_any[b] && p == g_seen[b]) continue;
    const bool had = g_seen_any[b];
    g_seen[b] = p, g_seen_any[b] = true;
    route::set_device(b, !p ? &out::kRytmMk2 : p->audio ? p->audio : &kNoAudio);
    if (!had) continue;   // (boot: nothing open yet)
    route::reset(b);
    dsp::reset(b);
    proc::link_reset(b);
  }
}
template <class F> bool add(F* tab, F f) {
  if (!f) return false;
  for (int i = 0; i < kListeners; ++i) if (tab[i] == f) return true;
  for (int i = 0; i < kListeners; ++i) if (!tab[i]) { tab[i] = f; return true; }
  return false;
}
}  // namespace

void box_hello(int b);   // (below)

// A box left its slot (core/device release, in that slot's Scope): what its slot's services held for it goes, so the next box
// there starts clean. The base box's single-instance services are reset when the base moves (core/device rebase), not here:
// the other slot's box leaving leaves the base box's state alone (S4, attach order; S2's rule).
void slot_left(int s) {
  if (s < 0 || s >= device::kLinks) return;
  clock::slot(s < clock::kSlots ? s : 0).reset();
  noteroute::reset(s);
  browse::slot_left(s);   // its card browse ask, unanswered (S8 gap 3)
  screen::slot_left();   // its screen's open clients closed, as at boot (S8h: one screen a slot)
  slot_gone(s);   // its route points, DSP slots and processors (S8d)
  for (SlotFn f : g_slot_fn) if (f) f(s);   // its locks and STORE (S8a)
}

// note routes (core/noteroute): routed messages to one processor slot of the box, devmidi's device names for 6A
void route_note(int box, int slot, int src, uint8_t s, uint8_t a, uint8_t b) { proc::midi_to(box, slot, src, s, a, b); }

bool begin() {
  device::g_slot_left = slot_left;
  noteroute::set_sink(route_note);
  noteroute::set_names(devmidi::name);
  Fs fs;
  bool card = fs.begin();
  browse::begin(card);
  if (!card) return false;
  sidecar_dir::migrate();   // first: the Pi's own files out of /.rytm into /.sidecar, once (core/device/sidecar_dir.h)
  device::boot();      // first: every read below is of this box's state folder (core/device/device.h)
  fmt::sweep_boot();   // every atomic write's .prev / .tmp left by a power cut
  return true;
}

// Transport t's whole SysEx (generic.h): its slot (a box's hello moves t to slot 1, core/device/device.h slot_of), then
// handled as that slot's, its answers to that slot's box (device::Scope)
void sysex_link(int t, const uint8_t* d, int len) {
  // the MIDI RPC's DeviceUID answer (0x83) to device::ask_uid: the box's UID, not a message for any service (S6)
  if (len >= 8 && d[1] == 0x00 && d[2] == 0x20 && device::take_answer(t, d, len)) return;
  int slot = device::slot_of(t, d, len);
  if (slot < 0) {   // a transport that goes nowhere (attach order: until its box's hello or 35), or a hello refused
    ++g_st.messages;
    if (len >= 10 && d[4] == device::kCmdHello && d[5] == 1) {   // answered on its own transport: kUnknown, kBadProto, kWait
      const uint8_t a[10] = {0xF0, 0x7D, 0x52, 0x54, device::kCmdHello, 1, d[6], d[7], device::hello_status(d, len), 0xF7};
      if (auto* out = device::tx(t)) out(a, (int)sizeof a);
    } else {
      ++g_st.unrouted;
    }
    return;
  }
  device::Scope s(device::g_links[slot]);
  sysex_slot(d, len);
}

void sysex(const uint8_t* d, int len) { sysex_link(0, d, len); }

void sysex_slot(const uint8_t* d, int len) {
  ++g_st.messages;
  uint8_t box[device::kMaxMessage];
  // a hello (4F): answered here, a box's too (attach order: slot_of has already made the slot the box's, so it would otherwise
  // only reach translate's answer), and its slot's clock takes the box's track count
  if (len >= 6 && d[0] == 0xF0 && d[1] == 0x7D && d[2] == 0x52 && d[3] == 0x54 && d[4] == device::kCmdHello) {
    device::hello(device::cur(), d, len);
    sync_boxes();   // (the route's device follows the box, S8d)
    clock_slot();
    return;
  }
  if (device::foreign() && !device::translate(device::cur(), d, len, box)) return;
  if (len < 6 || d[0] != 0xF0 || d[1] != 0x7D || d[2] != 0x52 || d[3] != 0x54) {
    ++g_st.foreign;   // (T118 [hw]: 6239 of these, counted as dropped then, were the Rytm's answers to elkbench)
    return;
  }
  uint8_t cmd = d[4];
  int nbox = device::cur().index;   // the slot in hand: its box index for the per-box services
  // The step clock is per box (S8a): each box's 2C / 2D go to its own slot's clock, base slot or not
  if (cmd == clock::kTickCmd || cmd == clock::kStateCmd) {
    clock_slot().sysex(d, len);
    return;
  }
  // Note routes are per box already (S8l): each box's 51 note-route ops reach its own table and its answers go back on its
  // own link (tick), whether or not its slot is the base slot. Routes belong to the box's store session, as its lock sets,
  // route points and DSP slots do: its store HELLO (51 00) closes them, and the box leaving its slot (slot_left). Its 35
  // screen hello does not (S9C, run C: the Rytm companion's 35 comes about 0.5 s after the port-up's store HELLO, so it
  // closed the route a client had just made in that session; an A4's 36 is its screen's 35 and would have done the same).
  if (cmd == kStoreFirst && len > 7 && d[5] == 1) {
    if (noteroute::is_op(d[6])) { noteroute::sysex(nbox, d, len); return; }
    if (d[6] == 0x00) noteroute::reset(nbox);
  }
  sync_boxes();
  // Every service per box, either slot alike (port plan S8; slot 0 / slot 1 symmetric, decided 2026-11-26): the card
  // browse (its answer to the asking box), the 35 hello (that box's clock, its processors' tails), the screen (S8h: its own
  // instance), the step clock (above), and every 51 op through kv::link in the box's Scope: its STORE and lock sets (S8a),
  // its route and DSP slots (S8d), its sample pool (S8f), shipped code, BULK and bundles (S8: owners keyed by box), the screen
  // stack and status asks (S8h). What no service takes is counted dropped (other_slot too when it is not the base slot's).
  if (cmd == browse::kCmdList && browse::sysex(d, len)) return;
  if (cmd == 0x35) {
    ++g_st.hellos;
    box_hello(nbox);
  }
  if (screen::sysex(d, len)) return;
  if (cmd >= kStoreFirst && cmd <= kStoreLast && g_store && g_store(d, len)) return;
  ++g_st.dropped;
  g_st.last_dropped = cmd;
  if (&device::cur() != device::g_base) ++g_st.other_slot;
}

void tick(uint32_t ms) {
  sync_boxes();
  screen::tick(ms);
  // the note routes' answers, each on its own box's link (device::Scope: hooks.to_rytm sends to the link in hand)
  uint8_t a[160];
  for (int b = 0; b < noteroute::kBoxes && b < device::kLinks; ++b)
    for (int n; (n = noteroute::take_answer(b, a, (int)sizeof a)) > 0;) {
      device::Scope s(device::g_links[b]);
      to_rytm(a, n);
    }
}

bool idle_save() {
  if (browse::host_step(8)) return true;   // a folder's listing for the Rytm (read on the card core)
  if (fmt::post_step()) return true;
  return device::step(true);
}

bool on_link(LinkFn f) { return add(g_link_fn, f); }
bool on_slot_left(SlotFn f) { return add(g_slot_fn, f); }
void set_store(StoreFn f) { g_store = f; }
Stats stats() { return g_st; }
}  // namespace gen

// A slot's box went (its transport gone): its route points close, its DSP slots are freed, its processors' tails cleared
// (per box, S8d). Not rate-limited: core/device and the platform call it once per loss, for the slot whose link went.
void slot_gone(int slot) {
  if (slot < 0 || slot >= device::kLinks) return;
  route::reset(slot);
  dsp::reset(slot);
  proc::link_reset(slot);
  usbaout::gone(slot);          // its MIDIOUTs send no more (S8b rule 4)
}

namespace gen {
// A box's own 35 (it restarted, or its screen said hello), either slot alike (S8): its own clock and its processors' tails,
// then the link listeners in its Scope (kv::link: nothing for "hello", its HELLO is the store session's start). Rate-limited
// per box as the engine's link reset was (100 ms): an attach's several edges reset once.
void box_hello(int b) {
  if (b < 0 || b >= device::kLinks) return;
  static uint32_t s_ms[device::kLinks];
  static bool s_any[device::kLinks];
  const uint32_t ms = now_ms();
  if (s_any[b] && ms - s_ms[b] < 100) return;
  s_any[b] = true, s_ms[b] = ms;
  clock::slot(b < clock::kSlots ? b : 0).reset();
  proc::link_reset(b);
  for (LinkFn f : g_link_fn) if (f) f("hello");
}
}  // namespace gen

// Rate-limited as the engine's was (100 ms): an attach's several edges reset once
void link_reset(const char* why) {
  uint32_t ms = now_ms();
  if (gen::g_reset_any && ms - gen::g_reset_ms < 100) return;
  gen::g_reset_any = true, gen::g_reset_ms = ms;
  clock::reset();
  if (!why || strcmp(why, "base")) proc::link_reset(device::cur().index);   // (a base move: no box's link changed)
  for (gen::LinkFn f : gen::g_link_fn) if (f) f(why);
}
}  // namespace core
