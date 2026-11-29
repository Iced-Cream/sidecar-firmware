// pi/engine/audio_return.cpp - see audio_return.h.
#include "audio_return.h"

#include "proc/proc.h"
#include "route/route.h"
#include "spsc.h"

namespace aret {
namespace {
static_assert(kBoxes == core::route::kBoxes && kBoxes == core::proc::kBoxes, "a route and processor slots per box");
static_assert(core::route::kSlots == core::proc::kSlots && core::route::kSlotChans == core::proc::kSlots * core::proc::kSlotIO,
              "the route's slot channels are the processor slots'");
// Each IN frame carries the stream it came in (Reset counts them): the OUT fill drops what an earlier stream left
struct Frame { int32_t c[kChannels]; uint32_t gen; };
// one box's: its IN ring and the fill's buffers (the two boxes' fills may both run on core 0; each has its own)
struct Box {
  Spsc<Frame, 1024> in;
  volatile uint32_t gen;
  uint32_t dropped, missing;
  float I[kChannels][kMaxFrames], O[kChannels][kMaxFrames];
  // the processor slots' own channels (core/route slot channels 12..19): inputs summed by the route, outputs the slots write
  float SI[core::route::kSlotChans][kMaxFrames], SO[core::route::kSlotChans][kMaxFrames];
  float* si[core::route::kSlotChans];
  float* so[core::route::kSlotChans];
};
Box s_box[kBoxes];
inline Box* at(int b) { return b >= 0 && b < kBoxes ? &s_box[b] : nullptr; }
// a slot is filled or a route point is open (or still fading out): the IN frames are needed
inline bool active(int b) { return core::proc::any(b) || core::route::any(b); }
inline int32_t sat(float x) {
  float v = x * 2147483648.0f;
  if (v >= 2147483647.0f) return 2147483647;
  if (v <= -2147483648.0f) return -2147483647 - 1;
  return (int32_t)v;
}
}  // namespace

bool Wanted(int b) { return at(b) && active(b); }
void Reset(int b) { if (Box* x = at(b)) x->gen = x->gen + 1; }

void In(int b, const int32_t (*in)[kChannels], int n) {
  Box* x = at(b);
  if (!x || !active(b)) return;
  for (int f = 0; f < n; ++f) {
    Frame fr;
    fr.gen = x->gen;
    for (int c = 0; c < kChannels; ++c) fr.c[c] = in[f][c];
    if (!x->in.push(fr)) ++x->dropped;
  }
}

void Fill(int b, int32_t (*out)[kChannels], int n) {
  Box* x = at(b);
  if (!x) return;
  Frame fr;
  if (!active(b)) {
    while (x->in.pop(&fr)) {}   // (a slot emptied, the last point closed: nothing kept for it)
    return;
  }
  if (n > kMaxFrames) n = kMaxFrames;
  if (!x->si[0]) for (int k = 0; k < core::route::kSlotChans; ++k) x->si[k] = x->SI[k], x->so[k] = x->SO[k];
  for (int k = 0; k < core::route::kSlotChans; ++k)
    for (int f = 0; f < n; ++f) x->SI[k][f] = x->SO[k][f] = 0.0f;
  for (int f = 0; f < n; ++f) {
    bool got;
    while ((got = x->in.pop(&fr)) && fr.gen != x->gen) {}   // (an earlier stream's: dropped)
    if (!got) {
      ++x->missing;
      for (int c = 0; c < kChannels; ++c) fr.c[c] = 0;
    }
    for (int c = 0; c < kChannels; ++c) x->I[c][f] = (float)fr.c[c] * (1.0f / 2147483648.0f), x->O[c][f] = 0.0f;
  }
  core::proc::Block blk;
  for (int c = 0; c < kChannels; ++c) blk.in[c] = x->I[c], blk.out[c] = x->O[c];
  blk.frames = n;
  // the box's route points from IN first (onto OUT and its slots' inputs), then each of its slots in graph order followed
  // by the points from its outputs (core/route), then the block's end
  for (int k = 0; k < core::proc::kSlotIO; ++k) blk.sin[k] = nullptr, blk.sout[k] = nullptr;   // (run() sets them a slot at a time)
  core::route::process_in(b, blk.in, blk.out, x->si, n);
  core::proc::begin(b);
  uint8_t order[core::route::kSlots];
  core::route::order(b, order);
  for (int i = 0; i < core::route::kSlots; ++i) {
    core::proc::run(b, order[i], blk, x->si, x->so);
    core::route::process_slot(b, order[i], x->so, blk.out, x->si, n);
  }
  core::proc::end(b);
  core::route::end_block(b, n);
  for (int f = 0; f < n; ++f)
    for (int c = 0; c < kChannels; ++c) {
      if (x->O[c][f] == 0.0f) continue;
      int64_t v = (int64_t)out[f][c] + sat(x->O[c][f]);
      out[f][c] = v > 2147483647 ? 2147483647 : v < -2147483648LL ? (int32_t)(-2147483647 - 1) : (int32_t)v;
    }
}

uint32_t InDropped(int b) { Box* x = at(b); return x ? x->dropped : 0; }
uint32_t InMissing(int b) { Box* x = at(b); return x ? x->missing : 0; }
}  // namespace aret
