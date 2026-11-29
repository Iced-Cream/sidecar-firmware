// core/devmidi/devmidi.cpp - see devmidi.h.
#include "devmidi/devmidi.h"

#include <string.h>

#include "core_port.h"
#include "platform.h"
#include "noteroute/noteroute.h"
#include "proc/proc.h"

namespace core {
namespace devmidi {
namespace {
constexpr int kListeners = 4;
struct Src {
  bool on;
  char name[kNameLen + 1];
  uint32_t held[16][4];   // per channel, the notes held (sent on, not yet off): 128 bits
};
Src g_src[kSrcs];
ForwardFn g_fwd;
ListenFn g_ln[kListeners];
bool g_thru = true;
Stats g_st;

void deliver(int src, uint8_t s, uint8_t a, uint8_t b, bool to_rytm) {
  if (to_rytm && g_thru && g_fwd) g_fwd(s, a, b), ++g_st.forwarded;
  if (proc::any() && proc::midi(src, s, a, b)) ++g_st.to_slots;
  if (s < 0xF0) noteroute::feed(src, -1, s, a, b);   // the boxes' note routes (core/noteroute), into their own slots
  for (ListenFn f : g_ln) if (f) f(src, s, a, b);
}
// every held note's note-off: to the Rytm (rytm), to the slots and listeners (all)
void release(int src, bool rytm, bool all) {
  Src& x = g_src[src];
  for (int ch = 0; ch < 16; ++ch)
    for (int n = 0; n < 128; ++n) {
      if (!(x.held[ch][n >> 5] & 1u << (n & 31))) continue;
      uint8_t s = (uint8_t)(0x80 | ch);
      if (all) deliver(src, s, (uint8_t)n, 0, rytm);
      else if (rytm && g_fwd) g_fwd(s, (uint8_t)n, 0), ++g_st.forwarded;
      ++g_st.released;
      if (all) x.held[ch][n >> 5] &= ~(1u << (n & 31));
    }
}
}  // namespace

void set_forward(ForwardFn f) { g_fwd = f; }
bool on_midi(ListenFn f) {
  if (!f) return false;
  for (ListenFn& g : g_ln) if (g == f) return true;
  for (ListenFn& g : g_ln) if (!g) { g = f; return true; }
  return false;
}
void set_thru(bool on) {
  if (on == g_thru) return;
  if (!on)
    for (int i = 0; i < kSrcs; ++i) if (g_src[i].on) release(i, true, false);   // the Rytm's held notes end
  g_thru = on;
  log("devmidi: thru %s", on ? "on (the USB-A devices' MIDI goes to the Rytm)" : "off");
}
bool thru() { return g_thru; }

void plugged(int src, bool on, const char* nm) {
  if (src < 0 || src >= kSrcs) return;
  Src& x = g_src[src];
  if (!on) {
    if (x.on) release(src, true, true);
    log("devmidi: %d %s gone", src + 1, x.name);
    x.on = false;
    x.name[0] = 0;
    noteroute::gone(src, -1);   // anything the routes still hold from it (its note-offs above came through deliver)
    noteroute::plugged();       // 6A to both boxes
    return;
  }
  memset(x.held, 0, sizeof x.held);
  x.on = true;
  sniprintf(x.name, sizeof x.name, "%s", nm && *nm ? nm : "USB MIDI");
  log("devmidi: %d %s: %s", src + 1, x.name, g_thru ? "its MIDI goes to the Rytm" : "thru off");
  noteroute::plugged();
}

void midi(int src, uint8_t s, uint8_t a, uint8_t b) {
  if (src < 0 || src >= kSrcs || !g_src[src].on || s < 0x80) { ++g_st.ignored; return; }
  bool rt = s == 0xF8 || s == 0xFA || s == 0xFB || s == 0xFC;
  if (s >= 0xF0 && !rt) { ++g_st.ignored; return; }
  ++g_st.messages;
  if (!rt) {
    a &= 0x7F, b &= 0x7F;
    uint8_t k = s & 0xF0, ch = s & 0x0F;
    uint32_t& w = g_src[src].held[ch][a >> 5];
    if (k == 0x90 && b) w |= 1u << (a & 31);
    else if (k == 0x80 || k == 0x90) w &= ~(1u << (a & 31));
  }
  deliver(src, s, a, b, true);
}

bool present(int src) { return src >= 0 && src < kSrcs && g_src[src].on; }
const char* name(int src) { return present(src) ? g_src[src].name : ""; }
Stats stats() { return g_st; }
}  // namespace devmidi
}  // namespace core
