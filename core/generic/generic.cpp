// core/generic/generic.cpp - see generic.h.
#include "generic/generic.h"

#include "browse/browse.h"
#include "clock/clock.h"
#include "core_port.h"
#include "device/device.h"
#include "fmt/fmt.h"
#include "hooks.h"
#include "platform.h"
#include "proc/proc.h"
#include "screen/screen.h"

namespace core {
// core/host_link.h's link reset, which core/device calls when another box takes the link: here, the generic listeners
void link_reset(const char* why);

namespace gen {
namespace {
constexpr int kListeners = 4;
LinkFn g_link_fn[kListeners];
StoreFn g_store;
Stats g_st;
uint32_t g_reset_ms;
bool g_reset_any;
template <class F> bool add(F* tab, F f) {
  if (!f) return false;
  for (int i = 0; i < kListeners; ++i) if (tab[i] == f) return true;
  for (int i = 0; i < kListeners; ++i) if (!tab[i]) { tab[i] = f; return true; }
  return false;
}
}  // namespace

bool begin() {
  Fs fs;
  bool card = fs.begin();
  browse::begin(card);
  if (!card) return false;
  device::boot();      // first: every read below is of this box's state folder (core/device/device.h)
  fmt::sweep_boot();   // every atomic write's .prev / .tmp left by a power cut
  return true;
}

// Transport t's whole SysEx (generic.h): its slot (a box's hello moves t to slot 1, core/device/device.h slot_of), then
// handled as that slot's, its answers to that slot's box (device::Scope)
void sysex_link(int t, const uint8_t* d, int len) {
  int slot = device::slot_of(t, d, len);
  if (slot < 0) {   // a box's hello while slot 1 is another box's: it waits
    ++g_st.messages;
    const uint8_t a[10] = {0xF0, 0x7D, 0x52, 0x54, device::kCmdHello, 1, d[6], d[7], device::kWait, 0xF7};
    if (auto* out = device::tx(t)) out(a, (int)sizeof a);
    return;
  }
  device::Scope s(device::g_links[slot]);
  sysex_slot(d, len);
}

void sysex(const uint8_t* d, int len) { sysex_link(0, d, len); }

void sysex_slot(const uint8_t* d, int len) {
  ++g_st.messages;
  uint8_t box[device::kMaxMessage];
  if (device::foreign() && !device::translate(device::cur(), d, len, box)) return;
  if (len < 6 || d[0] != 0xF0 || d[1] != 0x7D || d[2] != 0x52 || d[3] != 0x54) {
    ++g_st.foreign;   // (T118 [hw]: 6239 of these, counted as dropped then, were the Rytm's answers to elkbench)
    return;
  }
  uint8_t cmd = d[4];
  if (cmd == device::kCmdHello) { device::hello(device::cur(), d, len); return; }
  // Until the services are per box (port plan S8, S8a, S8d), only the base slot's box reaches them (device::g_base: the Rytm
  // while it is on USB, else slot 1's box): the other box's messages are counted here, so its records, clock and screen
  // never land in the base box's state or folder
  if (&device::cur() != device::g_base) {
    ++g_st.other_slot;
    return;
  }
  if (cmd == browse::kCmdList && browse::sysex(d, len)) return;
  if (cmd == 0x35) {
    ++g_st.hellos;
    link_reset("hello");
  }
  if (screen::sysex(d, len)) return;
  if (clock::sysex(d, len)) return;
  if (cmd >= kStoreFirst && cmd <= kStoreLast && g_store && g_store(d, len)) return;
  ++g_st.dropped;
  g_st.last_dropped = cmd;
}

void tick(uint32_t ms) { screen::tick(ms); }

bool idle_save() {
  if (browse::host_step(8)) return true;   // a folder's listing for the Rytm (read on the card core)
  if (fmt::post_step()) return true;
  return device::step(true);
}

bool on_link(LinkFn f) { return add(g_link_fn, f); }
void set_store(StoreFn f) { g_store = f; }
Stats stats() { return g_st; }
}  // namespace gen

// Rate-limited as the engine's was (100 ms): an attach's several edges reset once
void link_reset(const char* why) {
  uint32_t ms = now_ms();
  if (gen::g_reset_any && ms - gen::g_reset_ms < 100) return;
  gen::g_reset_any = true, gen::g_reset_ms = ms;
  clock::reset();
  proc::link_reset();
  for (gen::LinkFn f : gen::g_link_fn) if (f) f(why);
}
}  // namespace core
