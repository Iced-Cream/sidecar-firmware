// core/proc/proc.cpp - see proc.h.
#include "proc.h"

namespace core {
namespace proc {
namespace {
// what a queued message does (kind); slot the target slot (-1 none)
enum Kind : uint8_t { kSet = 0, kDefault, kNote, kMidiAll, kMidiTo, kReset, kModSet, kModDepth, kModEnd, kResetTo };
// kSet / kDefault: param, value; kNote / kMidiAll / kMidiTo: m (status, d1, d2), param the src; kModSet: m[0] the id,
// m[1] src << 4 | dst, m[2] ctl, param, value the depth; kModDepth: m[0], value; kModEnd: m[0]
struct Msg { int8_t slot; uint8_t kind; uint8_t param; uint16_t value; uint8_t m[3]; };
constexpr uint32_t kQ = 256;

// one box's instance: nothing here is shared with the other box
struct Inst {
  Proc* volatile slot[kSlots];
  Msg q[kQ];
  alignas(64) uint32_t wr;
  alignas(64) uint32_t rd;
  Stats st;
  alignas(64) uint32_t busy;    // render side: 1 inside a block (begin .. end)
  uint32_t cleared[kSlots];     // control side: the block count when the slot was cleared while a block ran
  bool wait[kSlots];
  // render side: the box's mod points, each slot's params' bases and what was last given, and which params a point moved
  struct Mod { bool on; uint8_t src, dst, ctl, param; float depth; };
  Mod mod[kMods];
  uint16_t base[kSlots][kParams];
  uint16_t given[kSlots][kParams];
  uint64_t moved[kSlots][kParams / 64];   // the params a mod point moved last block (bits)
  int mods_on;
  uint32_t serial[kSlots];      // registrations (serial())

  bool push(const Msg& m) {
    uint32_t w = __atomic_load_n(&wr, __ATOMIC_RELAXED), r = __atomic_load_n(&rd, __ATOMIC_ACQUIRE);
    if (w - r >= kQ) return false;
    q[w & (kQ - 1)] = m;
    __atomic_store_n(&wr, w + 1, __ATOMIC_RELEASE);
    return true;
  }
  bool pop(Msg* m) {
    uint32_t r = __atomic_load_n(&rd, __ATOMIC_RELAXED), w = __atomic_load_n(&wr, __ATOMIC_ACQUIRE);
    if (r == w) return false;
    *m = q[r & (kQ - 1)];
    __atomic_store_n(&rd, r + 1, __ATOMIC_RELEASE);
    return true;
  }
  Proc* get(int s) { return s >= 0 && s < kSlots ? __atomic_load_n(&slot[s], __ATOMIC_ACQUIRE) : nullptr; }
  bool filled() {
    for (int s = 0; s < kSlots; ++s) if (get(s)) return true;
    return false;
  }
};
static_assert(kParams % 64 == 0, "moved's words");
constexpr int kWords = kParams / 64;
Inst g_box[kBoxes];
Inst* at(int b) { return b >= 0 && b < kBoxes ? &g_box[b] : nullptr; }
volatile int g_cur_box = -1, g_cur_slot = -1;   // current(): the render side's block in hand
}  // namespace

bool register_slot(int box, int s, Proc* p) {
  Inst* x = at(box);
  if (!x || s < 0 || s >= kSlots || !p || x->get(s)) return false;
  p->bind(box, s);   // before the render side can see it
  __atomic_fetch_add(&x->serial[s], 1u, __ATOMIC_RELEASE);
  __atomic_store_n(&x->slot[s], p, __ATOMIC_RELEASE);
  return true;
}
void clear_slot(int box, int s) {
  Inst* x = at(box);
  if (!x || s < 0 || s >= kSlots) return;
  __atomic_store_n(&x->slot[s], (Proc*)nullptr, __ATOMIC_SEQ_CST);
  // a block under way may have read the pointer already: released() waits for it to end
  x->wait[s] = __atomic_load_n(&x->busy, __ATOMIC_SEQ_CST) != 0;
  x->cleared[s] = __atomic_load_n(&x->st.blocks, __ATOMIC_ACQUIRE);
}
bool released(int box, int s) {
  Inst* x = at(box);
  if (!x || s < 0 || s >= kSlots || x->get(s)) return false;
  if (!x->wait[s]) return true;
  if (!__atomic_load_n(&x->busy, __ATOMIC_SEQ_CST) || __atomic_load_n(&x->st.blocks, __ATOMIC_ACQUIRE) - x->cleared[s] >= 2)
    x->wait[s] = false;
  return !x->wait[s];
}
Proc* slot(int box, int s) { Inst* x = at(box); return x ? x->get(s) : nullptr; }
bool any(int box) { Inst* x = at(box); return x && x->filled(); }
bool set_param(int box, int s, int param, int value14) {
  Inst* x = at(box);
  if (!x) return false;
  if (!x->get(s) || param < 0 || param >= kParams || value14 < 0 || value14 > 16383 ||
      !x->push({(int8_t)s, kSet, (uint8_t)param, (uint16_t)value14, {0, 0, 0}})) {
    ++x->st.dropped;
    return false;
  }
  ++x->st.params;
  return true;
}
void link_reset(int box) {
  Inst* x = at(box);
  if (x && !x->push({-1, kReset, 0, 0, {0, 0, 0}})) ++x->st.dropped;
}
bool midi(int box, int src, uint8_t status, uint8_t d1, uint8_t d2) {
  Inst* x = at(box);
  if (!x || !x->filled()) return false;
  if (!x->push({-1, kMidiAll, (uint8_t)src, 0, {status, d1, d2}})) {
    ++x->st.dropped;
    return false;
  }
  ++x->st.midi;
  return true;
}

bool midi_to(int box, int s, int src, uint8_t status, uint8_t d1, uint8_t d2) {
  Inst* x = at(box);
  if (!x || s < 0 || s >= kSlots || !slot(box, s)) return false;
  if (!x->push({(int8_t)s, kMidiTo, (uint8_t)src, 0, {status, d1, d2}})) {
    ++x->st.dropped;
    return false;
  }
  ++x->st.midi;
  return true;
}

bool note(int box, int s, uint8_t status, uint8_t d1, uint8_t d2) {
  Inst* x = at(box);
  if (!x) return false;
  if (!x->get(s) || !(status & 0x80) || !x->push({(int8_t)s, kNote, (uint8_t)kSrcBox, 0, {status, (uint8_t)(d1 & 0x7F), (uint8_t)(d2 & 0x7F)}})) {
    ++x->st.dropped;
    return false;
  }
  ++x->st.notes;
  return true;
}
bool set_default(int box, int s, int param, int value14) {
  Inst* x = at(box);
  if (!x || !x->get(s) || param < 0 || param >= kParams || value14 < 0 || value14 > 16383) return false;
  return x->push({(int8_t)s, kDefault, (uint8_t)param, (uint16_t)value14, {0, 0, 0}});
}
bool reset_slot(int box, int s) {
  Inst* x = at(box);
  if (!x || !x->get(s) || !x->push({(int8_t)s, kResetTo, 0, 0, {0, 0, 0}})) { if (x) ++x->st.dropped; return false; }
  return true;
}
bool drained(int box) {
  Inst* x = at(box);
  return !x || __atomic_load_n(&x->rd, __ATOMIC_ACQUIRE) == __atomic_load_n(&x->wr, __ATOMIC_ACQUIRE);
}
bool set_mod(int box, int id, int src, int ctl, int dst, int param, int depth14) {
  Inst* x = at(box);
  if (!x) return false;
  if (id < 0 || id >= kMods || src < 0 || src >= kSlots || dst < 0 || dst >= kSlots || ctl < 0 || ctl >= kCtls ||
      param < 0 || param >= kParams || depth14 < 0 || depth14 > 16383 ||
      !x->push({-1, kModSet, (uint8_t)param, (uint16_t)depth14, {(uint8_t)id, (uint8_t)(src << 4 | dst), (uint8_t)ctl}})) {
    ++x->st.dropped;
    return false;
  }
  ++x->st.mods;
  return true;
}
bool set_mod_depth(int box, int id, int depth14) {
  Inst* x = at(box);
  if (!x) return false;
  if (id < 0 || id >= kMods || depth14 < 0 || depth14 > 16383 || !x->push({-1, kModDepth, 0, (uint16_t)depth14, {(uint8_t)id, 0, 0}})) {
    ++x->st.dropped;
    return false;
  }
  return true;
}
bool clear_mod(int box, int id) {
  Inst* x = at(box);
  if (!x) return false;
  if (id < 0 || id >= kMods || !x->push({-1, kModEnd, 0, 0, {(uint8_t)id, 0, 0}})) { ++x->st.dropped; return false; }
  return true;
}

void begin(int box) {
  Inst* x = at(box);
  if (!x) return;
  __atomic_store_n(&x->busy, 1u, __ATOMIC_SEQ_CST);
  Msg m;
  while (x->pop(&m)) {
    switch (m.kind) {
      case kModSet: case kModDepth: case kModEnd: {
        Inst::Mod& d = x->mod[m.m[0] % kMods];
        if (m.kind == kModSet) x->mods_on += !d.on, d = Inst::Mod{true, (uint8_t)(m.m[1] >> 4), (uint8_t)(m.m[1] & 15), m.m[2], m.param, 0.0f};
        if (m.kind == kModEnd) x->mods_on -= d.on, d.on = false;
        else d.depth = ((float)m.value - 8192.0f) / 8192.0f;
        break;
      }
      case kMidiAll:
        for (int s = 0; s < kSlots; ++s) if (Proc* p = x->get(s)) p->midi(m.param, m.m[0], m.m[1], m.m[2]);
        break;
      case kReset:
        for (int s = 0; s < kSlots; ++s) if (Proc* p = x->get(s)) p->link_reset();
        break;
      case kResetTo:
        if (Proc* p = x->get(m.slot)) p->link_reset();
        break;
      case kMidiTo: case kNote:
        if (Proc* p = x->get(m.slot)) p->midi(m.param, m.m[0], m.m[1], m.m[2]);
        break;
      case kSet: case kDefault:
        if (Proc* p = x->get(m.slot)) {
          x->base[m.slot][m.param] = x->given[m.slot][m.param] = m.value;
          if (m.kind == kSet) p->set_param(m.param, m.value);   // (a default: the block has it already)
        }
        break;
    }
  }
}
namespace {
// slot s's modulated params, before it runs: base + the sum of its points' ctl x depth (see proc.h)
void modulate(Inst& x, int s, Proc* p) {
  float off[kParams];
  uint64_t now[kWords] = {};
  for (const Inst::Mod& d : x.mod) {
    if (!d.on || d.dst != s) continue;
    Proc* src = x.get(d.src);
    float c = src ? src->ctl(d.ctl) : 0.0f;
    uint64_t bit = 1ull << (d.param & 63);
    uint64_t& w = now[d.param >> 6];
    if (!(w & bit)) off[d.param] = 0.0f, w |= bit;
    off[d.param] += c * d.depth * 16383.0f;
  }
  for (int m = 0; m < kWords; ++m) {
    uint64_t all = now[m] | x.moved[s][m];
    for (int j = 0; all; ++j, all >>= 1) {
      if (!(all & 1)) continue;
      int k = 64 * m + j;
      int v = x.base[s][k] + ((now[m] >> j & 1) ? (int)(off[k] + (off[k] < 0 ? -0.5f : 0.5f)) : 0);
      v = v < 0 ? 0 : v > 16383 ? 16383 : v;
      if (v != x.given[s][k]) { x.given[s][k] = (uint16_t)v; p->set_param(k, v); }
    }
    x.moved[s][m] = now[m];
  }
}
bool moved_any(const Inst& x, int s) {
  for (int m = 0; m < kWords; ++m) if (x.moved[s][m]) return true;
  return false;
}
}  // namespace

void run(int box, int s, const Block& b0, float* const* slot_in, float* const* slot_out) {
  Inst* x = at(box);
  Proc* p = x ? x->get(s) : nullptr;
  if (!p || b0.frames <= 0 || b0.frames > kMaxFrames) return;
  if (x->mods_on || moved_any(*x, s)) modulate(*x, s, p);
  Block b = b0;
  for (int k = 0; k < kSlotIO; ++k) {
    b.sin[k] = slot_in ? slot_in[kSlotIO * s + k] : nullptr;
    b.sout[k] = slot_out ? slot_out[kSlotIO * s + k] : nullptr;
  }
  g_cur_box = box, g_cur_slot = s;
  p->process(b);
  g_cur_box = g_cur_slot = -1;
}
bool current(int* box, int* slot) {
  int b = g_cur_box, s = g_cur_slot;
  if (b < 0 || s < 0) return false;
  if (box) *box = b;
  if (slot) *slot = s;
  return true;
}
uint32_t serial(int box, int s) {
  Inst* x = at(box);
  return x && s >= 0 && s < kSlots ? __atomic_load_n(&x->serial[s], __ATOMIC_ACQUIRE) : 0;
}
void end(int box) {
  Inst* x = at(box);
  if (!x) return;
  __atomic_fetch_add(&x->st.blocks, 1u, __ATOMIC_ACQ_REL);
  __atomic_store_n(&x->busy, 0u, __ATOMIC_SEQ_CST);
}
void process(int box, const Block& b, float* const* slot_in, float* const* slot_out) {
  begin(box);
  if (b.frames > 0 && b.frames <= kMaxFrames)
    for (int s = 0; s < kSlots; ++s) run(box, s, b, slot_in, slot_out);
  end(box);
}
Stats stats(int box) { Inst* x = at(box); return x ? x->st : Stats{}; }
}  // namespace proc
}  // namespace core
