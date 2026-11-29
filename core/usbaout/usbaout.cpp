// core/usbaout/usbaout.cpp - see usbaout.h.
#include "usbaout/usbaout.h"

#include <string.h>

#include "proc/proc.h"

namespace core {
namespace usbaout {
namespace {
static_assert(kBoxes == proc::kBoxes, "usbaout::kBoxes follows the box slots");
static_assert(kSenders == proc::kSlots, "usbaout::kSenders follows a box's processor slots");
static_assert(kBoxes * kSenders <= 32, "the senders fit one word");
constexpr uint32_t kBoxMask = (1u << kSenders) - 1;

uint32_t g_senders;   // changed with the __atomic builtins only
ChannelFn g_chan;
RealtimeFn g_rt;
Stats g_st;

uint32_t load() { return __atomic_load_n(&g_senders, __ATOMIC_ACQUIRE); }
uint32_t box_bits(int box) { return kBoxMask << (box * kSenders); }
int sole_of(uint32_t s) {
  int who = -1;
  for (int b = 0; b < kBoxes; ++b) {
    if (!(s & box_bits(b))) continue;
    if (who >= 0) return -1;   // a second box sends too
    who = b;
  }
  return who;
}
}  // namespace

void set_channel_out(ChannelFn f) { g_chan = f; }
void set_realtime_out(RealtimeFn f) { g_rt = f; }

void set_sender(int box, int slot, bool on) {
  if (box < 0 || box >= kBoxes || slot < 0 || slot >= kSenders) return;
  const uint32_t bit = 1u << (box * kSenders + slot);
  if (on) __atomic_fetch_or(&g_senders, bit, __ATOMIC_ACQ_REL);
  else __atomic_fetch_and(&g_senders, ~bit, __ATOMIC_ACQ_REL);
}
void gone(int box) {
  if (box < 0 || box >= kBoxes) return;
  __atomic_fetch_and(&g_senders, ~box_bits(box), __ATOMIC_ACQ_REL);
}
uint32_t senders() { return load(); }
bool sends(int box) { return box >= 0 && box < kBoxes && (load() & box_bits(box)); }
int sole_box() { return sole_of(load()); }

bool channel(int box, int dst, uint8_t s, uint8_t a, uint8_t b) {
  if (box < 0 || box >= kBoxes || dst < kAll || dst > 4 || s < 0x80 || s >= 0xF0 || !g_chan ||
      !g_chan(dst, s, (uint8_t)(a & 0x7F), (uint8_t)(b & 0x7F))) {
    ++g_st.refused;
    return false;
  }
  ++g_st.channel[box];
  return true;
}

bool realtime(int box, uint8_t s) {
  if (box < 0 || box >= kBoxes || !(s == 0xF8 || s == 0xFA || s == 0xFB || s == 0xFC)) return false;
  const uint32_t now = load();
  if (sole_of(now) != box) {
    if (now & box_bits(box)) ++g_st.held_both;   // it sends, and so does another box
    else ++g_st.held_none;
    return false;
  }
  if (!g_rt) return false;
  g_rt(s);
  ++g_st.clock[box];
  return true;
}

Stats stats() { return g_st; }
void reset() {
  __atomic_store_n(&g_senders, 0u, __ATOMIC_RELEASE);
  g_chan = nullptr;
  g_rt = nullptr;
  memset(&g_st, 0, sizeof g_st);
}
}  // namespace usbaout
}  // namespace core
