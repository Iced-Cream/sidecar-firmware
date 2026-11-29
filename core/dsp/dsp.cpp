// core/dsp/dsp.cpp - see dsp.h.
#include "dsp.h"

#include <string.h>

#include <new>

#include "../noteroute/noteroute.h"
#include "../route/route.h"
#include "blocks.h"

namespace core {
namespace dsp {

namespace {
// ---- the library: one entry per primitive (blocks.h) ----
template <class T>
proc::Proc* make(void* mem, const void*) { return new (mem) T(); }

const ParamInfo kDelayP[] = {{"TIME", 11000}, {"FEEDBACK", 6000}, {"DAMP", 16383}, {"TONE", 0},
                             {"DRIVE", 0},    {"MODDEPTH", 0},   {"MODRATE", 6000}, {"SPREAD", 0}};
const ParamInfo kFilterP[] = {{"MODE", 0}, {"CUTOFF", 16383}, {"RESO", 2000}, {"DRIVE", 0}};
const ParamInfo kShaperP[] = {{"MODE", 0}, {"DRIVE", 0}, {"BITS", 16383}, {"RATE", 16383}, {"LEVEL", 8192}};
const ParamInfo kModP[] = {{"MODE", 0}, {"RATE", 9000}, {"DEPTH", 16383}, {"SHAPE", 0}, {"PHASE", 0}};
const ParamInfo kWidthP[] = {{"WIDTH", 8192}, {"BALANCE", 8192}, {"GAIN", 8192}};

const BlockInfo kLibrary[] = {
    {"DELAY", 8, kDelayP, sizeof(Delay), make<Delay>},
    {"FILTER", 4, kFilterP, sizeof(Filter), make<Filter>},
    {"SHAPER", 5, kShaperP, sizeof(Shaper), make<Shaper>},
    {"MOD", 5, kModP, sizeof(Modulator), make<Modulator>},
    {"WIDTH", 3, kWidthP, sizeof(Width), make<Width>},
};
constexpr int kLibSize = (int)(sizeof kLibrary / sizeof kLibrary[0]);
// the shipped blocks (core/code), in load order
const BlockInfo* s_ship[kShipped];
int s_nship;

// ---- a box's slots (control side): one table a box, over its own core/proc instance and route ----
struct Slot {
  State state;
  uint8_t owner;
  const BlockInfo* info;
  proc::Proc* p;
};
struct Answer { uint8_t n; uint8_t d[32]; };
constexpr int kAnswers = 16;
struct Box {
  Slot slot[kSlots];
  Stats st;
  Answer ans[kAnswers];
  int ans_rd, ans_wr;
};
Box s_box[kBoxes];
uint8_t* s_arena;
int s_arena_boxes;   // the boxes the arena has room for (begin)
Box* at(int b) { return b >= 0 && b < kBoxes ? &s_box[b] : nullptr; }
uint8_t* slot_mem(int box, int slot) {
  return box < s_arena_boxes ? s_arena + ((size_t)box * kSlots + (size_t)slot) * kSlotBytes : nullptr;
}

void answer(Box& B, const uint8_t* body, int n) {
  if ((B.ans_wr - B.ans_rd) >= kAnswers || n > 32 - 7) return;
  Answer& a = B.ans[B.ans_wr % kAnswers];
  static const uint8_t hdr[] = {0xF0, 0x7D, 0x52, 0x54, 0x51, 0x01};
  memcpy(a.d, hdr, 6);
  memcpy(a.d + 6, body, (size_t)n);
  a.d[6 + n] = 0xF7;
  a.n = (uint8_t)(7 + n);
  ++B.ans_wr;
}
bool refuse(Box& B, int seq, int owner, int code) {
  const uint8_t b[] = {kRefused, (uint8_t)seq, (uint8_t)owner, (uint8_t)code};
  answer(B, b, 4);
  ++B.st.refused;
  B.st.last_refused = code;
  return false;
}
int count_used(const Box& B) {
  int n = 0;
  for (const Slot& s : B.slot) n += s.state != kEmpty;
  return n;
}

// FREE: the slot's points fade out first (the box's route close_slot), so its block goes without a click
void start_free(int box, int i) {
  Slot& s = s_box[box].slot[i];
  if (s.state != kPlacedState) return;
  route::close_slot(box, i);
  s.state = kFading;
  ++s_box[box].st.freed;
}
void poll_box(int box) {
  Box& B = s_box[box];
  for (int i = 0; i < kSlots; ++i) {
    Slot& s = B.slot[i];
    if (s.state == kFading && route::slot_quiet(box, i)) {
      proc::clear_slot(box, i);
      noteroute::slot_freed(box, i);   // notes routed into it are gone with its processor; the routes stay
      s.state = kReleasing;
    }
    if (s.state == kReleasing && proc::released(box, i)) {
      s.p->~Proc();
      s = Slot{};
      B.st.used = count_used(B);
    }
  }
}

int text(uint8_t* b, const char* name) {
  int n = 0;
  while (name[n] && n < 16) { b[1 + n] = (uint8_t)(name[n] & 0x7F); ++n; }
  b[0] = (uint8_t)n;
  return 1 + n;
}
}  // namespace

int library_size() { return kLibSize + s_nship; }
const BlockInfo* library(int i) {
  if (i >= 0 && i < kLibSize) return &kLibrary[i];
  if (i >= kLibSize && i < kLibSize + s_nship) return s_ship[i - kLibSize];
  return nullptr;
}
bool builtin(const char* name) {
  for (const BlockInfo& b : kLibrary) if (!strcmp(b.name, name)) return true;
  return false;
}
const BlockInfo* find(const char* name) {
  for (const BlockInfo& b : kLibrary) if (!strcmp(b.name, name)) return &b;
  for (int i = 0; i < s_nship; ++i) if (!strcmp(s_ship[i]->name, name)) return s_ship[i];
  return nullptr;
}
bool add_block(const BlockInfo* b) {
  if (!b || !b->name || find(b->name) || s_nship >= kShipped || b->bytes > kSlotBytes) return false;
  s_ship[s_nship++] = b;
  return true;
}
void remove_block(const BlockInfo* b) {
  for (int i = 0; i < s_nship; ++i)
    if (s_ship[i] == b) {
      for (int k = i; k + 1 < s_nship; ++k) s_ship[k] = s_ship[k + 1];
      s_ship[--s_nship] = nullptr;
      return;
    }
}
int users(const BlockInfo* b) {
  int n = 0;
  for (const Box& B : s_box)
    for (const Slot& s : B.slot) n += s.state != kEmpty && s.info == b;
  return n;
}

bool begin(void* arena, size_t bytes) {
  for (const BlockInfo& b : kLibrary) if (b.bytes > kSlotBytes) return false;
  const size_t box_bytes = (size_t)kSlots * kSlotBytes;
  if (!arena || bytes < box_bytes || ((uintptr_t)arena & 63)) return false;
  s_arena = (uint8_t*)arena;
  s_arena_boxes = bytes / box_bytes >= (size_t)kBoxes ? kBoxes : (int)(bytes / box_bytes);
  return true;
}

bool is_dsp_op(uint8_t op) { return op >= kPlace && op <= kInfo; }

bool sysex(int box, const uint8_t* m, int n) {
  Box* x = at(box);
  if (!x) return false;
  Box& B = *x;
  if (n < 8 || m[0] != 0xF0 || m[4] != 0x51 || m[n - 1] != 0xF7 || !is_dsp_op(m[6])) { ++B.st.ops_bad; return false; }
  const uint8_t* b = m + 7;
  int bn = n - 8;
  for (int i = 0; i < bn; ++i) if (b[i] & 0x80) { ++B.st.ops_bad; return false; }
  if (m[5] != 1) {
    ++B.st.ops_bad;
    return m[6] == kPlace && bn >= 2 ? refuse(B, b[0], b[1], kBad) : false;
  }
  switch (m[6]) {
    case kPlace: {   // <seq> <owner> <slot | 7F> <name 1..8>
      if (bn < 4 || bn > 3 + kNameMax) { ++B.st.ops_bad; return bn >= 2 ? refuse(B, b[0], b[1], kBad) : false; }
      int seq = b[0], owner = b[1], want = b[2];
      char name[kNameMax + 1];
      int k = 0;
      for (int i = 3; i < bn; ++i) name[k++] = (char)b[i];
      name[k] = 0;
      const BlockInfo* info = find(name);
      if (!info || (info->owner != -1 && info->owner != owner)) return refuse(B, seq, owner, kUnknown);
      if (!slot_mem(box, 0)) return refuse(B, seq, owner, kFull);
      int slot = -1;
      if (want == 0x7F) {
        for (int i = 0; i < kSlots && slot < 0; ++i) if (B.slot[i].state == kEmpty) slot = i;
        if (slot < 0) return refuse(B, seq, owner, kFull);
      } else {
        if (want >= kSlots) return refuse(B, seq, owner, kBad);
        if (B.slot[want].state != kEmpty) return refuse(B, seq, owner, kFull);
        slot = want;
      }
      Slot& s = B.slot[slot];
      proc::Proc* p = info->make(slot_mem(box, slot), info->ctx);
      if (!p) return refuse(B, seq, owner, kBad);
      if (!proc::register_slot(box, slot, p)) { p->~Proc(); return refuse(B, seq, owner, kFull); }
      s = Slot{kPlacedState, (uint8_t)owner, info, p};
      ++B.st.placed;
      B.st.used = count_used(B);
      const uint8_t a[] = {kPlaced, (uint8_t)seq, (uint8_t)owner, (uint8_t)slot};
      answer(B, a, 4);
      return true;
    }
    case kFree: {    // <owner> <slot | 7F>
      if (bn != 2) { ++B.st.ops_bad; return false; }
      bool any = false;
      for (int i = 0; i < kSlots; ++i) {
        const Slot& s = B.slot[i];
        if (s.state != kPlacedState || s.owner != b[0] || (b[1] != 0x7F && b[1] != i)) continue;
        start_free(box, i);
        any = true;
      }
      if (!any) ++B.st.ops_bad;
      poll_box(box);
      return any;
    }
    case kInfo: {    // <seq> <what> <a> <b>
      if (bn != 4) { ++B.st.ops_bad; return false; }
      uint8_t a[24] = {kText, b[0], b[1], b[2], b[3]};
      int len = 5;
      const BlockInfo* info = library(b[2]);
      if (b[1] == 0) {
        len += text(a + len, info ? info->name : "");
        a[len++] = (uint8_t)(info ? info->nparams : 0);
      } else if (b[1] == 1) {
        const ParamInfo* p = info && b[3] < info->nparams ? &info->params[b[3]] : nullptr;
        len += text(a + len, p ? p->name : "");
        a[len++] = (uint8_t)(p ? p->def >> 7 : 0);
        a[len++] = (uint8_t)(p ? p->def & 0x7F : 0);
      } else {
        ++B.st.ops_bad;
        return false;
      }
      ++B.st.infos;
      answer(B, a, len);
      return true;
    }
  }
  return false;
}

int take_answer(int box, uint8_t* out, int cap) {
  Box* x = at(box);
  if (!x || x->ans_rd == x->ans_wr) return 0;
  const Answer& a = x->ans[x->ans_rd % kAnswers];
  if (a.n > cap) return 0;
  memcpy(out, a.d, a.n);
  ++x->ans_rd;
  return a.n;
}

void poll() {
  for (int b = 0; b < kBoxes; ++b) poll_box(b);
}

void reset(int box) {
  if (!at(box)) return;
  for (int i = 0; i < kSlots; ++i) start_free(box, i);
  poll_box(box);
}

SlotView slot(int box, int i) {
  Box* x = at(box);
  if (!x || i < 0 || i >= kSlots) return SlotView{kEmpty, 0, ""};
  const Slot& s = x->slot[i];
  return SlotView{s.state, s.owner, s.info ? s.info->name : ""};
}
Stats stats(int box) { Box* x = at(box); return x ? x->st : Stats{}; }

}  // namespace dsp
}  // namespace core
