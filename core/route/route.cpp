// core/route/route.cpp - see route.h.
#include "route.h"

#include <string.h>

#include "../device/audio.h"
#include "../proc/proc.h"

namespace core {
namespace route {

namespace {
// ---- a box's channels: what its profile's audio row allows (set_device) ----
struct Geometry {
  const out::Device* dev;
  bool src_ok[kChannels];     // an IN channel the box has (MAIN never a source)
  bool dst_ok[kChannels];     // an OUT channel the box has
  int8_t src_voice[kChannels];   // the voice whose stem an IN channel is (a loop node), -1 none
  int8_t dst_voice[kChannels];   // the voice whose input an OUT channel is, -1 none
  bool rytm;                  // the Rytm's own channel names
};
// the engine's frame (ob_usb.cpp WidenIn): a box's first in_channels - 2 IN channels, then its AUDIO IN on 10-11
bool has_in(const out::Device* d, int c) {
  int in_n = d->in_channels > kChannels ? kChannels : d->in_channels;
  return c < in_n - 2 || (in_n >= 2 && c >= kChannels - 2) || c == d->audio_in[0] || c == d->audio_in[1];
}
void build(Geometry& g, const out::Device* d) {
  if (!d) d = &out::kRytmMk2;
  g.dev = d;
  g.rytm = d == &out::kRytmMk2;
  for (int c = 0; c < kChannels; ++c) {
    g.src_ok[c] = c >= 2 && has_in(d, c);
    g.dst_ok[c] = c < d->channels;
    g.src_voice[c] = g.dst_voice[c] = -1;
  }
  for (int v = 0; v < out::kVoices; ++v) {
    int o = d->voice[v], i = 2 + d->stem[v];
    if (o == out::kNoChannel || o >= kChannels || i >= kChannels || !g.src_ok[i] || !g.dst_ok[o]) continue;
    g.src_voice[i] = (int8_t)v;
    g.dst_voice[o] = (int8_t)v;
  }
}

// ---- control -> render: a single-producer single-consumer ring (one a box) ----
enum Kind : uint8_t { kAim = 0, kSetGain = 1, kClose = 2, kCloseAll = 3, kModOn = 4, kModOff = 5 };
struct Cmd { uint8_t kind, pt, src, dst; uint16_t gain; int64_t at; };   // at: the frame a stamped gain lands by, -1 now
constexpr uint32_t kQ = 256;        // room for every point opened and closed between two blocks, with gains (a power of 2)
struct Answer { uint8_t n; uint8_t d[12]; };
constexpr int kAnswers = 16;
constexpr int kWindow = 256;        // ticks a stamp window
constexpr int64_t kResync = 4800;   // an offset this far from the earliest (100 ms): a new stream, start again

// ---- the render side's view of a point ----
struct Live {
  bool on, pend, closing;
  uint8_t src, dst, psrc, pdst;
  float cur, want, goal, inc;
  int left;
  int64_t gat;      // a stamped gain waiting: it starts its ramp at gat - kRamp and lands at gat (-1: none)
  float gwant;
  uint32_t blk;     // the block it was last run in (a point re-aimed mid-block to another source waits a block)
};

bool is_slot(int c) { return c >= kChannels && c < kNodes; }
int slot_of(int c) { return (c - kChannels) / 2; }

void ramp_to(Live& l, float goal, int len = kRamp) {
  l.goal = goal;
  if (l.cur == goal) { l.left = 0; l.inc = 0; return; }
  if (len < 1) len = 1;
  l.inc = (goal - l.cur) / (float)len;
  l.left = len;
}
// the point reached its goal: a pending re-aim is applied (then up again), a close finishes
void arrived(Live& l) {
  if (l.cur != 0.0f) return;
  if (l.closing) { l.on = false; l.closing = l.pend = false; return; }
  if (l.pend) { l.src = l.psrc; l.dst = l.pdst; l.pend = false; ramp_to(l, l.want); }
}
void retarget(Live& l) {
  ramp_to(l, (l.pend || l.closing) ? 0.0f : l.want);
  if (l.left == 0) arrived(l);   // already there (a point at 0 re-aimed or closed)
}
// a gain lands: ramps from where it is to the new value over len frames (unless a re-aim or close is under way)
void land(Live& l, float want, int len) {
  l.want = want;
  if (l.pend || l.closing) { retarget(l); return; }
  ramp_to(l, want, len);
  if (l.left == 0) arrived(l);
}

uint16_t v14(const uint8_t* b) { return (uint16_t)(b[0] << 7 | b[1]); }

// one point's frames from the buffers this stage has (null: not here); a re-aim mid-block takes effect at its frame
struct Bufs { const float* const* in; const float* const* sout; float* const* out; float* const* sin; };
const float* src_buf(int c, const Bufs& b) {
  if (c < kChannels) return b.in ? b.in[c] : nullptr;
  return b.sout ? b.sout[c - kChannels] : nullptr;
}
float* dst_buf(int c, const Bufs& b) {
  if (c < kChannels) return b.out ? b.out[c] : nullptr;
  return b.sin ? b.sin[c - kChannels] : nullptr;
}

// ---- one box's route: everything a box has, nothing shared with the other ----
struct Box {
  // control side (the control core: the host link's and the lock sink's)
  Geometry geo;
  Point pt[kPoints];
  ModPoint mp[kMods];    // the box's mod points (S8f: per box, onto its own slots only)
  Stats st;
  int open_n;            // written by the control core, read by any() from the render side
  Answer ans[kAnswers];
  int ans_rd, ans_wr;
  // the ring
  Cmd q[kQ];
  alignas(64) uint32_t wr;
  alignas(64) uint32_t rd;
  uint32_t q_dropped;
  // the step clock's stamp (control side): the box's audio blocks -> its render side's frame count
  alignas(64) int64_t frames_n;   // frames process() has rendered (render side writes, control side reads)
  int64_t at1;                    // the frame the gains set now land by, plus 1 (0: at once; zero-initialised, no
                                  // constructor needed on the Pi)
  int64_t min, min_prev, max;     // the earliest a tick has arrived (frames - 32 x block): this window and the last
  int win_n;
  bool have;
  // render side
  uint32_t blk;          // blocks begun (process_in)
  uint32_t live_slots;   // bit s, a live point (on or fading) touches slot s; read by slot_quiet()
  uint32_t late;         // stamped gains that came too late for a whole ramp
  Live live[kPoints];
  struct ModEdge { bool on; uint8_t src, dst; };
  ModEdge medge[kMods];  // the mod points' edges, for order()
  int live_n;            // points on (render side), read by any()

  bool push(const Cmd& c) {
    uint32_t w = __atomic_load_n(&wr, __ATOMIC_RELAXED), r = __atomic_load_n(&rd, __ATOMIC_ACQUIRE);
    if (w - r >= kQ) { ++q_dropped; return false; }
    q[w & (kQ - 1)] = c;
    __atomic_store_n(&wr, w + 1, __ATOMIC_RELEASE);
    return true;
  }
  bool pop(Cmd* c) {
    uint32_t r = __atomic_load_n(&rd, __ATOMIC_RELAXED), w = __atomic_load_n(&wr, __ATOMIC_ACQUIRE);
    if (r == w) return false;
    *c = q[r & (kQ - 1)];
    __atomic_store_n(&rd, r + 1, __ATOMIC_RELEASE);
    return true;
  }
  void set_open_n(int n) { __atomic_store_n(&open_n, n, __ATOMIC_RELEASE); st.open = n; }
  int count_open() const {
    int n = 0;
    for (const Point& p : pt) n += p.open;
    return n;
  }

  // loop nodes: the box's voices 0..7 (a stem on IN / the voice's input on OUT, from its profile) and its processor
  // slots 8.. (a slot's input and output are one node: the processor joins them); -1 for a channel that cannot be part
  // of a loop (MAIN, MAIN FX, AUDIO IN)
  // the box's channels: built on first use (the Rytm until set_device says otherwise)
  const Geometry& g() { if (!geo.dev) build(geo, nullptr); return geo; }
  int64_t target() const { return at1 - 1; }

  int src_node(int c) const { return c < kChannels ? geo.src_voice[c] : is_slot(c) ? out::kVoices + slot_of(c) : -1; }
  int dst_node(int c) const { return c < kChannels ? geo.dst_voice[c] : is_slot(c) ? out::kVoices + slot_of(c) : -1; }
  // does node `from` feed node `to` through open points (skipping point `skip`)?
  bool reaches(int from, int to, int skip, int depth = 0) const {
    if (from == to) return true;
    if (depth > kPoints) return false;
    for (int i = 0; i < kPoints; ++i) {
      const Point& p = pt[i];
      if (!p.open || i == skip) continue;
      int a = src_node(p.src), b = dst_node(p.dst);
      if (a == from && b >= 0 && reaches(b, to, skip, depth + 1)) return true;
    }
    for (const ModPoint& m : mp)   // mod points: slot src's node feeds slot dst's
      if (m.open && out::kVoices + m.src == from && reaches(out::kVoices + m.dst, to, skip, depth + 1)) return true;
    return false;
  }
  // 0: fine; else the refusal code for src -> dst (point `skip` left out of the loop check: the one being re-aimed)
  int check(int src, int dst, int skip) {
    g();
    if (src < 2 || src >= kNodes || dst < 0 || dst >= kNodes) return kBad;   // MAIN (IN 0-1) is never a source
    if (src < kChannels && !geo.src_ok[src]) return kBad;   // a channel the box does not have
    if (dst < kChannels && !geo.dst_ok[dst]) return kBad;
    int a = src_node(src), b = dst_node(dst);
    if (a >= 0 && b >= 0 && reaches(b, a, skip)) return kLoop;   // the new edge a -> b closes a cycle back to a
    return 0;
  }

  void answer(const uint8_t* body, int n) {
    if ((ans_wr - ans_rd) >= kAnswers) return;
    Answer& a = ans[ans_wr % kAnswers];
    static const uint8_t hdr[] = {0xF0, 0x7D, 0x52, 0x54, 0x51, 0x01};
    memcpy(a.d, hdr, 6);
    memcpy(a.d + 6, body, (size_t)n);
    a.d[6 + n] = 0xF7;
    a.n = (uint8_t)(7 + n);
    ++ans_wr;
  }
  void routed(int seq, int owner, int p) { const uint8_t b[] = {kRouted, (uint8_t)seq, (uint8_t)owner, (uint8_t)p}; answer(b, 4); }
  bool refuse(int seq, int owner, int code) {
    const uint8_t b[] = {kRefused, (uint8_t)seq, (uint8_t)owner, (uint8_t)code};
    answer(b, 4);
    ++st.refused;
    st.last_refused = code;
    return false;
  }

  void apply(const Cmd& c, int64_t now) {
    if (c.kind == kCloseAll) {
      for (Live& l : live) if (l.on) { l.closing = true; retarget(l); }
      for (ModEdge& e : medge) e.on = false;
      return;
    }
    if (c.kind == kModOn || c.kind == kModOff) {
      if (c.pt < kMods) medge[c.pt] = ModEdge{c.kind == kModOn, c.src, c.dst};
      return;
    }
    if (c.pt >= kPoints) return;
    Live& l = live[c.pt];
    switch (c.kind) {
      case kAim:
        l.want = (float)c.gain / (float)kUnity;
        l.gat = -1;
        if (!l.on) {
          l.on = true; l.closing = l.pend = false;
          l.src = c.src; l.dst = c.dst; l.cur = 0.0f;
          ramp_to(l, l.want);
        } else if (l.src != c.src || l.dst != c.dst || l.closing) {
          l.closing = false;
          l.pend = true; l.psrc = c.src; l.pdst = c.dst;
          retarget(l);
        } else {
          retarget(l);
        }
        break;
      case kSetGain: {
        if (!l.on) break;
        float w = (float)c.gain / (float)kUnity;
        l.gat = -1;
        if (c.at < 0) { l.want = w; retarget(l); break; }
        if (c.at - kRamp > now) { l.gat = c.at; l.gwant = w; break; }   // early: wait, so it lands at its frame
        int len = (int)(c.at - now);
        if (len < kMinRamp) { len = kMinRamp; ++late; }
        land(l, w, len);
        break;
      }
      case kClose:
        l.gat = -1;
        if (l.on) { l.closing = true; retarget(l); }
        break;
    }
  }

  void run(Live& l, const Bufs& b, int64_t now, int n) {
    const float* src = src_buf(l.src, b);
    float* dst = dst_buf(l.dst, b);
    for (int f = 0; f < n; ++f) {
      if (l.gat >= 0 && now + f >= l.gat - kRamp) { l.gat = -1; land(l, l.gwant, kRamp); }
      if (l.left > 0) {
        l.cur += l.inc;
        if (--l.left == 0) {
          l.cur = l.goal;
          arrived(l);
          if (!l.on) return;
          src = src_buf(l.src, b);   // (re-aimed: a source of the other stage reads nothing here)
          dst = dst_buf(l.dst, b);
        }
      }
      if (l.cur != 0.0f && src && dst) dst[f] += l.cur * src[f];
    }
  }
  void count_live() {
    int on = 0;
    uint32_t touch = 0;
    for (const Live& l : live) {
      if (!l.on) continue;
      ++on;
      if (is_slot(l.src)) touch |= 1u << slot_of(l.src);
      if (is_slot(l.dst)) touch |= 1u << slot_of(l.dst);
      if (l.pend && is_slot(l.psrc)) touch |= 1u << slot_of(l.psrc);
      if (l.pend && is_slot(l.pdst)) touch |= 1u << slot_of(l.pdst);
    }
    __atomic_store_n(&live_slots, touch, __ATOMIC_RELEASE);
    __atomic_store_n(&live_n, on, __ATOMIC_RELEASE);
  }
  // close mod point i (control side): the render side's edge and proc's point (box b's)
  bool close_mod(int b, int i) {
    if (!mp[i].open || !push({kModOff, (uint8_t)i, 0, 0, 0, -1})) return false;
    proc::clear_mod(b, i);
    mp[i].open = false;
    ++st.closed;
    return true;
  }
  bool touches(const Point& p, int s) const {
    return (is_slot(p.src) && slot_of(p.src) == s) || (is_slot(p.dst) && slot_of(p.dst) == s);
  }
};

static_assert(kMods == proc::kMods && kSlots == proc::kSlots && kBoxes == proc::kBoxes, "route and proc agree");
static_assert(kPoints + kMods <= 0x7F, "mod point numbers stay below UNROUTE's 7F");
Box s_box[kBoxes];
int s_lead = kLead;   // locklead=, one for every box
Box* at(int b) { return b >= 0 && b < kBoxes ? &s_box[b] : nullptr; }
}  // namespace

bool is_route_op(uint8_t op) { return op >= kRoute && op <= kMod; }

void set_device(int box, const out::Device* d) {
  Box* x = at(box);
  if (!x) return;
  if (!d) d = &out::kRytmMk2;
  if (x->g().dev == d) return;
  reset(box);   // the old channels' points go (they fade out on the render side)
  build(x->geo, d);
}
const out::Device* device(int box) { Box* x = at(box); return x ? x->g().dev : nullptr; }

bool sysex(int box, const uint8_t* m, int n) {
  Box* x = at(box);
  if (!x) return false;
  Box& B = *x;
  if (n < 8 || m[0] != 0xF0 || m[4] != 0x51 || m[n - 1] != 0xF7 || !is_route_op(m[6])) { ++B.st.ops_bad; return false; }
  const uint8_t* b = m + 7;
  int bn = n - 8;
  for (int i = 0; i < bn; ++i) if (b[i] & 0x80) { ++B.st.ops_bad; return false; }
  bool asks = m[6] == kRoute || m[6] == kMove || m[6] == kMod;   // these three are answered, refusals too (when seq and owner came)
  if (m[5] != 1) { ++B.st.ops_bad; return asks && bn >= 2 ? B.refuse(b[0], b[1], kBad) : false; }
  switch (m[6]) {
    case kRoute: {   // <seq> <owner> <src> <dst> <hi> <lo>
      if (bn != 6) { ++B.st.ops_bad; return bn >= 2 ? B.refuse(b[0], b[1], kBad) : false; }
      int seq = b[0], c = B.check(b[2], b[3], -1);
      if (c) return B.refuse(seq, b[1], c);
      int p = -1;
      for (int i = 0; i < kPoints && p < 0; ++i) if (!B.pt[i].open) p = i;
      if (p < 0) return B.refuse(seq, b[1], kFull);
      uint16_t g = v14(b + 4);
      if (!B.push({kAim, (uint8_t)p, b[2], b[3], g, -1})) return B.refuse(seq, b[1], kFull);
      B.pt[p] = Point{true, b[1], b[2], b[3], g};
      B.set_open_n(B.count_open());
      ++B.st.routed;
      B.routed(seq, b[1], p);
      return true;
    }
    case kMove: {    // <seq> <owner> <point> <src> <dst>
      if (bn != 5) { ++B.st.ops_bad; return bn >= 2 ? B.refuse(b[0], b[1], kBad) : false; }
      int seq = b[0], p = b[2];
      if (p >= kPoints || !B.pt[p].open || B.pt[p].owner != b[1]) return B.refuse(seq, b[1], kBad);
      int c = B.check(b[3], b[4], p);
      if (c) return B.refuse(seq, b[1], c);
      if (!B.push({kAim, (uint8_t)p, b[3], b[4], B.pt[p].gain, -1})) return B.refuse(seq, b[1], kFull);
      B.pt[p].src = b[3];
      B.pt[p].dst = b[4];
      ++B.st.moved;
      B.routed(seq, b[1], p);
      return true;
    }
    case kMod: {     // <seq> <owner> <src slot> <ctl> <dst slot> <param> <hi> <lo>
      if (bn != 8) { ++B.st.ops_bad; return bn >= 2 ? B.refuse(b[0], b[1], kBad) : false; }
      int seq = b[0], src = b[2], ctl = b[3], dst = b[4], param = b[5];
      if (src >= kSlots || dst >= kSlots || ctl >= proc::kCtls || param >= proc::kParams) return B.refuse(seq, b[1], kBad);
      if (B.reaches(out::kVoices + dst, out::kVoices + src, -1)) return B.refuse(seq, b[1], kLoop);   // (src = dst too)
      int i = -1;
      for (int k = 0; k < kMods && i < 0; ++k) if (!B.mp[k].open) i = k;
      if (i < 0) return B.refuse(seq, b[1], kFull);
      uint16_t d = v14(b + 6);
      if (!B.push({kModOn, (uint8_t)i, (uint8_t)src, (uint8_t)dst, 0, -1})) return B.refuse(seq, b[1], kFull);
      if (!proc::set_mod(box, i, src, ctl, dst, param, d)) { B.push({kModOff, (uint8_t)i, 0, 0, 0, -1}); return B.refuse(seq, b[1], kFull); }
      B.mp[i] = ModPoint{true, b[1], (uint8_t)src, (uint8_t)ctl, (uint8_t)dst, (uint8_t)param, d};
      ++B.st.routed;
      B.routed(seq, b[1], kPoints + i);
      return true;
    }
    case kUnroute: { // <owner> <point | 7F>
      if (bn != 2) { ++B.st.ops_bad; return false; }
      bool any_closed = false;
      for (int i = 0; i < kMods; ++i)
        if (B.mp[i].open && B.mp[i].owner == b[0] && (b[1] == 0x7F || b[1] == kPoints + i)) any_closed |= B.close_mod(box, i);
      for (int i = 0; i < kPoints; ++i) {
        Point& p = B.pt[i];
        if (!p.open || p.owner != b[0] || (b[1] != 0x7F && b[1] != i)) continue;
        if (!B.push({kClose, (uint8_t)i, 0, 0, 0, -1})) break;
        p.open = false;
        ++B.st.closed;
        any_closed = true;
      }
      B.set_open_n(B.count_open());
      if (!any_closed) ++B.st.ops_bad;
      return any_closed;
    }
    case kGain: {    // <owner> <point> <hi> <lo>
      if (bn == 4 && b[1] >= kPoints && b[1] < kPoints + kMods) {   // a mod point's depth
        ModPoint& mp = B.mp[b[1] - kPoints];
        if (!mp.open || mp.owner != b[0] || !proc::set_mod_depth(box, b[1] - kPoints, v14(b + 2))) { ++B.st.ops_bad; return false; }
        mp.depth = v14(b + 2);
        return true;
      }
      if (bn != 4 || b[1] >= kPoints || !B.pt[b[1]].open || B.pt[b[1]].owner != b[0]) { ++B.st.ops_bad; return false; }
      int64_t t = B.at1;
      B.at1 = 0;   // GAIN itself is never stamped
      bool ok = set_gain(box, b[1], v14(b + 2));
      B.at1 = t;
      return ok;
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

bool set_gain(int box, int p, int v) {
  Box* x = at(box);
  if (!x || p < 0 || p >= kPoints || !x->pt[p].open || v < 0 || v > 16383) return false;
  if (!x->push({kSetGain, (uint8_t)p, 0, 0, (uint16_t)v, x->target()})) return false;
  x->pt[p].gain = (uint16_t)v;
  ++x->st.gains;
  if (x->at1 > 0) ++x->st.timed;
  return true;
}

void reset(int box) {
  Box* x = at(box);
  if (!x) return;
  bool had = x->count_open() > 0;
  for (Point& p : x->pt) p.open = false;
  for (int i = 0; i < kMods; ++i) if (x->mp[i].open) { proc::clear_mod(box, i); x->mp[i].open = false; had = true; }
  x->set_open_n(0);
  if (had || __atomic_load_n(&x->live_n, __ATOMIC_ACQUIRE)) x->push({kCloseAll, 0, 0, 0, 0, -1});
  x->have = false;   // the next stream's ticks start the stamp's estimate again
  x->at1 = 0;
}

void stamp(int box, int64_t block) {
  Box* x = at(box);
  if (!x) return;
  Box& B = *x;
  if (block < 0) { B.at1 = 0; return; }
  int64_t now = __atomic_load_n(&B.frames_n, __ATOMIC_ACQUIRE);
  int64_t off = now - (int64_t)kBlockFrames * block;
  if (!B.have || off < B.min - kResync || off > B.min + kResync) {
    B.have = true;
    B.min = B.min_prev = B.max = off;
    B.win_n = 0;
    ++B.st.resyncs;
  }
  if (off < B.min) B.min = off;
  if (off > B.max) B.max = off;
  int64_t earliest = B.min < B.min_prev ? B.min : B.min_prev;
  B.st.spread = (int)(B.max - earliest);
  if (++B.win_n >= kWindow) { B.min_prev = B.min; B.min = B.max = off; B.win_n = 0; }
  B.at1 = (int64_t)kBlockFrames * block + earliest + s_lead + 1;
}

int64_t frames(int box) { Box* x = at(box); return x ? __atomic_load_n(&x->frames_n, __ATOMIC_ACQUIRE) : 0; }
void set_lead(int frames) { s_lead = frames < 0 ? 0 : frames > 4800 ? 4800 : frames; }

bool any(int box) {
  Box* x = at(box);
  return x && (__atomic_load_n(&x->open_n, __ATOMIC_ACQUIRE) > 0 || __atomic_load_n(&x->live_n, __ATOMIC_ACQUIRE) > 0);
}

void process_in(int box, const float* const* in, float* const* out, float* const* sin, int n) {
  Box* x = at(box);
  if (!x) return;
  int64_t now = __atomic_load_n(&x->frames_n, __ATOMIC_RELAXED);
  Cmd c;
  while (x->pop(&c)) x->apply(c, now);
  ++x->blk;
  for (Live& l : x->live) {
    if (!l.on || is_slot(l.src)) continue;
    l.blk = x->blk;
    x->run(l, Bufs{in, nullptr, out, sin}, now, n);
  }
}

void order(int box, uint8_t* slots) {
  Box* x = at(box);
  if (!x) { for (int s = 0; s < kSlots; ++s) slots[s] = (uint8_t)s; return; }
  // Kahn's algorithm over the live points between slots; whatever a (fading) cycle leaves goes last, in slot order
  int indeg[kSlots] = {};
  for (const Live& l : x->live)
    if (l.on && is_slot(l.src) && is_slot(l.dst) && slot_of(l.src) != slot_of(l.dst)) ++indeg[slot_of(l.dst)];
  for (const Box::ModEdge& e : x->medge) if (e.on && e.src != e.dst) ++indeg[e.dst];
  bool done[kSlots] = {};
  int n = 0;
  for (bool progress = true; progress && n < kSlots;) {
    progress = false;
    for (int s = 0; s < kSlots; ++s) {
      if (done[s] || indeg[s]) continue;
      done[s] = true;
      slots[n++] = (uint8_t)s;
      progress = true;
      for (const Live& l : x->live)
        if (l.on && is_slot(l.src) && is_slot(l.dst) && slot_of(l.src) == s && slot_of(l.dst) != s) --indeg[slot_of(l.dst)];
      for (const Box::ModEdge& e : x->medge) if (e.on && e.src == s && e.dst != s) --indeg[e.dst];
    }
  }
  for (int s = 0; s < kSlots; ++s) if (!done[s]) slots[n++] = (uint8_t)s;
}

void process_slot(int box, int s, const float* const* sout, float* const* out, float* const* sin, int n) {
  Box* x = at(box);
  if (!x) return;
  int64_t now = __atomic_load_n(&x->frames_n, __ATOMIC_RELAXED);
  for (Live& l : x->live) {
    if (!l.on || !is_slot(l.src) || slot_of(l.src) != s || l.blk == x->blk) continue;
    l.blk = x->blk;
    x->run(l, Bufs{nullptr, sout, out, sin}, now, n);
  }
}

void end_block(int box, int n) {
  Box* x = at(box);
  if (!x) return;
  int64_t now = __atomic_load_n(&x->frames_n, __ATOMIC_RELAXED);
  // points from slots that did not run this block (no sout given): their ramps still move on
  for (Live& l : x->live) {
    if (!l.on || l.blk == x->blk) continue;
    l.blk = x->blk;
    x->run(l, Bufs{nullptr, nullptr, nullptr, nullptr}, now, n);
  }
  x->count_live();
  __atomic_store_n(&x->frames_n, now + n, __ATOMIC_RELEASE);
}

void process(int box, const float* const* in, float* const* out, int n) {
  process_in(box, in, out, nullptr, n);
  end_block(box, n);
}

void close_slot(int box, int s) {
  Box* x = at(box);
  if (!x || s < 0 || s >= kSlots) return;
  for (int i = 0; i < kPoints; ++i) {
    Point& p = x->pt[i];
    if (!p.open || !x->touches(p, s)) continue;
    if (!x->push({kClose, (uint8_t)i, 0, 0, 0, -1})) break;
    p.open = false;
    ++x->st.closed;
  }
  for (int i = 0; i < kMods; ++i)
    if (x->mp[i].open && (x->mp[i].src == s || x->mp[i].dst == s)) x->close_mod(box, i);
  x->set_open_n(x->count_open());
}

bool slot_quiet(int box, int s) {
  Box* x = at(box);
  if (!x || s < 0 || s >= kSlots) return true;
  for (const Point& p : x->pt)
    if (p.open && x->touches(p, s)) return false;
  // the render side has taken every queued change and no live point touches it
  return __atomic_load_n(&x->rd, __ATOMIC_ACQUIRE) == __atomic_load_n(&x->wr, __ATOMIC_ACQUIRE) &&
         !(__atomic_load_n(&x->live_slots, __ATOMIC_ACQUIRE) & (1u << s));
}

Point point(int box, int p) { Box* x = at(box); return x && p >= 0 && p < kPoints ? x->pt[p] : Point{}; }
ModPoint mod_point(int box, int i) { Box* x = at(box); return x && i >= 0 && i < kMods ? x->mp[i] : ModPoint{}; }
Stats stats(int box) {
  Box* x = at(box);
  if (!x) return Stats{};
  Stats s = x->st;
  s.late = __atomic_load_n(&x->late, __ATOMIC_RELAXED);
  s.lead = s_lead;
  return s;
}

namespace {
const char* slot_name(int c) {
  static char names[kSlotChans][8];
  char* n = names[c - kChannels];
  if (!n[0]) {   // "S0 L" .. "S3 R"
    int s = slot_of(c), i = 0;
    n[i++] = 'S';
    if (s >= 10) n[i++] = (char)('0' + s / 10);
    n[i++] = (char)('0' + s % 10);
    n[i++] = ' ';
    n[i++] = (c - kChannels) & 1 ? 'R' : 'L';
    n[i] = 0;
  }
  return n;
}
const char* const kTrack[out::kVoices] = {"T1", "T2", "T3", "T4", "T5", "T6", "T7", "T8"};
}  // namespace

uint16_t in_mask_of(const out::Device* d) {
  if (!d) d = &out::kRytmMk2;
  uint16_t m = 0;
  for (int c = 0; c < kChannels; ++c) if (has_in(d, c)) m |= (uint16_t)(1u << c);
  return m;
}
uint16_t in_mask(int box) {   // the profile pointer only (never builds the geometry: the render side asks too)
  Box* x = at(box);
  return x ? in_mask_of(__atomic_load_n(&x->geo.dev, __ATOMIC_ACQUIRE)) : 0;
}

const char* in_name(int box, int c) {
  static const char* const n[kChannels] = {"MAIN L", "MAIN R", "BD", "SD", "RS/CP", "BT", "LT", "MT/HT", "CH/OH", "CY/CB",
                                           "IN L", "IN R"};
  Box* x = at(box);
  if (is_slot(c)) return slot_name(c);
  if (!x || c < 0 || c >= kChannels) return "?";
  x->g();
  if (x->geo.rytm) return n[c];
  const out::Device& d = *x->geo.dev;
  if (c < 2) return n[c];
  if (c == d.audio_in[0]) return "IN L";
  if (c == d.audio_in[1]) return "IN R";
  if (x->geo.src_voice[c] >= 0) return kTrack[x->geo.src_voice[c]];
  return x->geo.src_ok[c] ? "IN" : "-";
}
const char* out_name(int box, int c) {
  static const char* const n[kChannels] = {"MAIN L", "MAIN R", "FX L", "FX R", "BD", "SD", "RS/CP", "BT", "LT", "MT/HT",
                                           "CH/OH", "CY/CB"};
  Box* x = at(box);
  if (is_slot(c)) return slot_name(c);
  if (!x || c < 0 || c >= kChannels) return "?";
  x->g();
  if (x->geo.rytm) return n[c];
  const out::Device& d = *x->geo.dev;
  if (c == d.post[0]) return "MAIN L";
  if (c == d.post[1]) return "MAIN R";
  if (c == d.pre[0]) return "FX L";
  if (c == d.pre[1]) return "FX R";
  if (x->geo.dst_voice[c] >= 0) return kTrack[x->geo.dst_voice[c]];
  return x->geo.dst_ok[c] ? "OUT" : "-";
}

}  // namespace route
}  // namespace core
