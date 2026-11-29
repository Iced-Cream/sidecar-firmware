// core/proc/proc.cpp - see proc.h.
#include "proc.h"

namespace core {
namespace proc {
namespace {
struct Msg { int8_t slot; uint8_t param; uint16_t value; uint8_t m[3]; };   // slot -1: link_reset; -2: MIDI (param: src);
                                                                            // -3 - s: MIDI to slot s only (core/noteroute)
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
Inst g_box[kBoxes];
Inst* at(int b) { return b >= 0 && b < kBoxes ? &g_box[b] : nullptr; }
}  // namespace

bool register_slot(int box, int s, Proc* p) {
  Inst* x = at(box);
  if (!x || s < 0 || s >= kSlots || !p || x->get(s)) return false;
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
      !x->push({(int8_t)s, (uint8_t)param, (uint16_t)value14, {0, 0, 0}})) {
    ++x->st.dropped;
    return false;
  }
  ++x->st.params;
  return true;
}
void link_reset(int box) {
  Inst* x = at(box);
  if (x && !x->push({-1, 0, 0, {0, 0, 0}})) ++x->st.dropped;
}
bool midi(int box, int src, uint8_t status, uint8_t d1, uint8_t d2) {
  Inst* x = at(box);
  if (!x || !x->filled()) return false;
  if (!x->push({-2, (uint8_t)src, 0, {status, d1, d2}})) {
    ++x->st.dropped;
    return false;
  }
  ++x->st.midi;
  return true;
}

bool midi_to(int box, int s, int src, uint8_t status, uint8_t d1, uint8_t d2) {
  Inst* x = at(box);
  if (!x || s < 0 || s >= kSlots || !slot(box, s)) return false;
  if (!x->push({(int8_t)(-3 - s), (uint8_t)src, 0, {status, d1, d2}})) {
    ++x->st.dropped;
    return false;
  }
  ++x->st.midi;
  return true;
}

void begin(int box) {
  Inst* x = at(box);
  if (!x) return;
  __atomic_store_n(&x->busy, 1u, __ATOMIC_SEQ_CST);
  Msg m;
  while (x->pop(&m)) {
    if (m.slot == -2) {
      for (int s = 0; s < kSlots; ++s) if (Proc* p = x->get(s)) p->midi(m.param, m.m[0], m.m[1], m.m[2]);
    } else if (m.slot <= -3) {
      if (Proc* p = x->get(-3 - m.slot)) p->midi(m.param, m.m[0], m.m[1], m.m[2]);
    } else if (m.slot < 0) {
      for (int s = 0; s < kSlots; ++s) if (Proc* p = x->get(s)) p->link_reset();
    } else if (Proc* p = x->get(m.slot)) {
      p->set_param(m.param, m.value);
    }
  }
}
void run(int box, int s, const Block& b0, float* const* slot_in, float* const* slot_out) {
  Inst* x = at(box);
  Proc* p = x ? x->get(s) : nullptr;
  if (!p || b0.frames <= 0 || b0.frames > kMaxFrames) return;
  Block b = b0;
  for (int k = 0; k < kSlotIO; ++k) {
    b.sin[k] = slot_in ? slot_in[kSlotIO * s + k] : nullptr;
    b.sout[k] = slot_out ? slot_out[kSlotIO * s + k] : nullptr;
  }
  p->process(b);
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
