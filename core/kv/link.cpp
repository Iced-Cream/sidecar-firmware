// core/kv/link.cpp - see link.h.
#include "link.h"

#include <string.h>

#include "../hooks.h"
#include "../msamp/cardq.h"
#include "../locks/locks.h"
#include "../dsp/dsp.h"
#include "../code/code.h"
#include "../bulk/bulk.h"
#include "../webmods/webmods.h"
#include "../bundle/service.h"
#include "../route/route.h"
#include "../samples/samples.h"
#include "../device/device.h"
#include "kv.h"
#include "kv_card.h"
#include <string.h>
#include "../generic/generic.h"

namespace core {
namespace kv {
namespace link {

#ifndef ARDUINO   // Sidecar Mini (Teensy): no record store (its 51 messages are dropped; the Rytm sees no HELLO answer)
namespace {
// box: the link slot it came in on (its store, its sample pool, its shipped code, BULK transfers and bundle jobs: S8);
// flags: kClose (no message: the box's store closes, its slot's box left)
enum : uint8_t { kClose = 2 };
struct Msg { uint16_t n; uint8_t box, flags; uint8_t d[kMsgMax]; };
// a single-producer single-consumer ring (acquire/release on the indices, as pi/engine/spsc.h)
template <uint32_t N>
struct Ring {
  Msg buf[N];
  alignas(64) uint32_t wr = 0;
  alignas(64) uint32_t rd = 0;
  bool push(const uint8_t* m, int n, int box, uint8_t flags = 0) {
    uint32_t w = __atomic_load_n(&wr, __ATOMIC_RELAXED), r = __atomic_load_n(&rd, __ATOMIC_ACQUIRE);
    if (w - r >= N || n > kMsgMax) return false;
    buf[w & (N - 1)].n = (uint16_t)n;
    buf[w & (N - 1)].box = (uint8_t)box;
    buf[w & (N - 1)].flags = flags;
    memcpy(buf[w & (N - 1)].d, m, (size_t)n);
    __atomic_store_n(&wr, w + 1, __ATOMIC_RELEASE);
    return true;
  }
  Msg* front() {
    uint32_t r = __atomic_load_n(&rd, __ATOMIC_RELAXED), w = __atomic_load_n(&wr, __ATOMIC_ACQUIRE);
    return r == w ? nullptr : &buf[r & (N - 1)];
  }
  void pop() { __atomic_store_n(&rd, __atomic_load_n(&rd, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE); }
};
Ring<64> s_in;    // control -> card: 64 x 160 B (a 4 KB record is 37 WRITE chunks)
Ring<64> s_out;   // card -> control: a 4 KB READ is 37 DATA messages (box: whose answer)
Stats s_st;
CardBackend s_card;
// each box's store and service (S8a): the same paths, each run in its box's CardScope, so in its box's own folder
Store s_store[kBoxes] = {Store(&s_card), Store(&s_card)};
template <int B> void out(const uint8_t* m, int n) {
  if (!s_out.push(m, n, B)) ++s_st.dropped_out;
}
Service s_svc[kBoxes] = {Service(&s_store[0], out<0>), Service(&s_store[1], out<1>)};
static_assert(kBoxes == device::kLinks, "a store per box slot");
inline int box_of(int b) { return b >= 0 && b < kBoxes ? b : 0; }
}  // namespace

namespace {
char s_name[kBoxes][kNameMax + 1];
uint32_t s_name_project[kBoxes];
NameFn s_name_fn[2];

// 04 NAME <project 5> <len> <name>: kept if well formed (7-bit, len <= 16, printable; a NUL ends it early)
bool name(const uint8_t* m, int n) {
  const uint8_t* b = m + 7;
  int bn = n - 8;
  if (bn < 6 || b[0] > 0x0F || b[5] > kNameMax || bn != 6 + b[5] || m[n - 1] != 0xF7) return false;
  for (int i = 0; i < bn; ++i) if (b[i] & 0x80) return false;
  char nm[kNameMax + 1];
  int k = 0;
  for (int i = 0; i < b[5] && b[6 + i]; ++i) nm[k++] = b[6 + i] >= 0x20 ? (char)b[6 + i] : '?';
  nm[k] = 0;
  uint32_t p = (uint32_t)b[0] << 28 | (uint32_t)b[1] << 21 | (uint32_t)b[2] << 14 | (uint32_t)b[3] << 7 | b[4];
  ++s_st.names;
  const int box = box_of(device::cur().index);
  samples::on_project(box, p);   // the box's sample pool (core/samples), read on the card core
  if (p == s_name_project[box] && !strcmp(nm, s_name[box])) return true;
  memcpy(s_name[box], nm, (size_t)k + 1);
  s_name_project[box] = p;
  for (NameFn f : s_name_fn) if (f) f(s_name[box], p, box);
  return true;
}
}  // namespace

const char* project_name(int box, uint32_t* project) {
  box = box_of(box);
  if (project) *project = s_name_project[box];
  return s_name[box];
}
const char* project_name(uint32_t* project) { return project_name(device::g_base ? device::g_base->index : 0, project); }
bool on_name(NameFn f) {
  for (NameFn& g : s_name_fn) if (!g || g == f) { g = f; return true; }
  return false;
}

namespace {
struct OpHandler { uint8_t first, last; OpFn fn; };
OpHandler s_ops[4];
}  // namespace
bool on_ops(uint8_t first, uint8_t last, OpFn fn) {
  for (OpHandler& h : s_ops)
    if (!h.fn || (h.first == first && h.last == last)) { h = OpHandler{first, last, fn}; return true; }
  return false;
}

bool from_host(const uint8_t* m, int n) {
  if (n < 8 || m[4] != kCmd) return false;
  ++s_st.in;
  const int box = box_of(device::cur().index);   // the box in hand (core/generic's Scope): its locks, its store
  if (locks::is_lock_op(m[6])) return locks::sysex(box, m, n);   // the control core's own: the ticks arrive here too
  if (route::is_route_op(m[6])) return route::sysex(device::cur().index, m, n);   // the box in hand's route: answers in host_step
  if (dsp::is_dsp_op(m[6])) return dsp::sysex(device::cur().index, m, n);         // its graphs' blocks (core/dsp)
  if (code::is_code_op(m[6])) {                              // shipped code (core/code): the card core's but the fast path
    int r = code::from_host(box, m, n);   // the asking box's owners (S8)
    if (r != 1) return r == 0;
    if (!s_in.push(m, n, box)) { ++s_st.dropped_in; return false; }
    return true;
  }
  for (const OpHandler& h : s_ops)                           // services that registered ops (the screen stack, the
    if (h.fn && m[6] >= h.first && m[6] <= h.last) return h.fn(m, n);   // status: S8h), the control core's too
  if (bulk::is_bulk_op(m[6])) {                              // bulk transfers (core/bulk): the card core's
    if (bulk::from_host(m, n) != 1) return false;
    if (!s_in.push(m, n, box)) { ++s_st.dropped_in; return false; }
    return true;
  }
  if (webmods::is_web_op(m[6])) {                           // mods' web bundles (core/webmods, S8j): the card core's
    int r = webmods::from_host(box, m, n);
    if (r != 1) return r == 0;
    if (!s_in.push(m, n, box)) { ++s_st.dropped_in; return false; }
    return true;
  }
  if (bundle::service::is_bundle_op(m[6])) {                 // bundles (core/bundle/service): the card core's
    if (bundle::service::from_host(m, n) != 1) return false;
    if (!s_in.push(m, n, box)) { ++s_st.dropped_in; return false; }   // the asking box's pool
    return true;
  }
  if (samples::is_samples_op(m[6])) {                        // the box's sample pool (core/samples): the card core's
    if (!s_in.push(m, n, box)) { ++s_st.dropped_in; return false; }
    return true;
  }
  if (m[6] == kOpName) return name(m, n);                    // the control core's too: nothing on the card
  // the companion's HELLO starts its session: the sets it declared before are gone with it (it declares them again
  // once answered). Here and not at the screen's 35, which may come after the HELLO and would wipe the new sets. The box's
  // own: its sets, route points, graphs, and its owners of shipped code (S8: code per box, either slot alike).
  if (m[6] == kOpHello) locks::reset(box), route::reset(box), dsp::reset(box), code::hello(box);
  if (!s_in.push(m, n, box)) { ++s_st.dropped_in; return false; }   // its store, in its folder
  return true;
}

int card_step(int max_ops) {
  int k = 0;
  while (k < max_ops) {
    Msg* m = s_in.front();
    if (!m) break;
    if (m->flags & kClose) {   // its slot's box left: nothing refers to its project any more
      device::CardScope cs(box_of(m->box));
      s_store[box_of(m->box)].open(0);
      webmods::card_slot_gone(box_of(m->box));   // its mods' pages leave its list
    } else if (code::is_code_op(m->d[6])) {
      if (!code::card_can_take(m->d, m->n)) break;   // the load buffer is still the control core's: next time
      code::card_op(box_of(m->box), m->d, m->n);
    } else if (bulk::is_bulk_op(m->d[6])) {
      bulk::card_op(box_of(m->box), m->d, m->n);
    } else if (webmods::is_web_op(m->d[6])) {
      webmods::card_op(box_of(m->box), m->d, m->n);
    } else if (bundle::service::is_bundle_op(m->d[6])) {
      bundle::service::card_op(m->box, m->d, m->n);
    } else if (samples::is_samples_op(m->d[6])) {
      samples::card_op(m->box, m->d, m->n);
    } else {
      const int b = box_of(m->box);
      device::CardScope cs(b);   // "/.rytm/store/..." in the box's own folder (core/device state_path)
      // a box's HELLO: its own transfer under way goes with its session (code, BULK and bundles per box, S8)
      if (m->d[6] == kOpHello) code::card_hello(b), bulk::card_hello(b), bundle::service::card_hello(b), webmods::card_hello(b);
      s_svc[b].sysex(m->d, m->n);
    }
    s_in.pop();
    ++k;
    ++s_st.ops;
  }
  code::card_poll();
  bulk::card_poll();
  webmods::card_poll();   // after BULK's: an upload's 7B goes after its 6E DONE
  bundle::service::card_poll();
  samples::card_poll();
  return k;
}

int host_step(int max_msgs) {
  if (!cardq::worker()) card_step(4);   // no card core (the Mac core, tests): the ops run here
  int k = 0;
  uint8_t a[160];   // a bulk 6D CHUNK
  dsp::poll();   // FREEs move on: fade, release, destroy
  code::poll();  // blobs the card core read are loaded; drops, crash marks
  for (int b = 0; b < route::kBoxes; ++b) {   // each box's route and DSP answers, to that box (device::Scope)
    device::Scope sc(device::g_links[b]);
    for (int an; k < max_msgs && (an = route::take_answer(b, a, sizeof a)) > 0; ++k, ++s_st.out) core::to_rytm(a, an);
    for (int an; k < max_msgs && (an = dsp::take_answer(b, a, sizeof a)) > 0; ++k, ++s_st.out) core::to_rytm(a, an);
    for (int an; k < max_msgs && (an = samples::take_answer(b, a, sizeof a)) > 0; ++k, ++s_st.out) core::to_rytm(a, an);
  }
  // bulk before code: an upload's 6E DONE goes out before the 74 / 75 its blob's load brings (core/code). Each answer to
  // the box that asked (S8: its owner's link slot), in that box's Scope
  const auto to_box = [](int b, const uint8_t* d, int n) {
    device::Scope sc(device::g_links[box_of(b)]);
    core::to_rytm(d, n);
  };
  int ab = 0;
  for (int an; k < max_msgs && (an = bulk::take_answer(a, sizeof a, &ab)) > 0; ++k, ++s_st.out) to_box(ab, a, an);
  for (int an; k < max_msgs && (an = code::take_answer(a, sizeof a, &ab)) > 0; ++k, ++s_st.out) to_box(ab, a, an);
  for (int an; k < max_msgs && (an = webmods::take_answer(a, sizeof a, &ab)) > 0; ++k, ++s_st.out) to_box(ab, a, an);
  for (int an; k < max_msgs && (an = bundle::service::take_answer(a, sizeof a, &ab)) > 0; ++k, ++s_st.out) to_box(ab, a, an);
  while (k < max_msgs) {
    Msg* m = s_out.front();
    if (!m) break;
    {
      device::Scope sc(device::g_links[box_of(m->box)]);   // a store's answer to its own box
      core::to_rytm(m->d, m->n);
    }
    s_out.pop();
    ++k;
    ++s_st.out;
  }
  return k;
}

void hello() {
  const int box = box_of(device::cur().index);
  locks::reset(box);
  route::reset(box);
  dsp::reset(box);
  code::hello(box);
}
Stats stats() { return s_st; }
StoreStats store_stats(int box) {
  box = box_of(box);
  const Service::Counts c = s_svc[box].counts();
  return StoreStats{s_store[box].project(), s_store[box].records(), c.hellos, c.reads, c.writes, c.keeps, c.refused,
                    c.refused ? (int)c.last_refused : -1};
}
StoreStats store_stats() { return store_stats(device::g_base ? device::g_base->index : 0); }

static bool store_fn(const uint8_t* d, int len) { return d[4] == kCmd && (from_host(d, len), true); }
// A link reset (the Rytm's 35 is not the store session's start: the HELLO is; a base move changes no box): shipped code's
// owners go. The lock sets are per box (S8a): a new holder of the base slot ("device", in its Scope) forgets that slot's;
// a box leaving its slot forgets its own (slot_fn); its companion's HELLO too (from_host). The route points and DSP slots
// are per box (S8d) and reset elsewhere: a box's own companion HELLO, a new box in its slot (core/generic sync_boxes), or
// its link gone (core::slot_gone).
static void link_fn(const char* why) {
  if (why && (!strcmp(why, "hello") || !strcmp(why, "base"))) return;
  if (why && !strcmp(why, "device")) locks::reset(box_of(device::cur().index));
  code::hello(box_of(device::cur().index));   // the box whose link it is (in its Scope; the base box's outside any)
}
// A box left slot s (core/generic slot_left): its sets go, its name, and its store closes on the card core (a box that
// takes the slot next opens its own with its HELLO, in its own folder)
static void slot_fn(int s) {
  const int b = box_of(s);
  locks::reset(b);
  s_name[b][0] = 0, s_name_project[b] = 0;
  static const uint8_t kNoMsg[1] = {0};
  if (!s_in.push(kNoMsg, 0, b, kClose)) ++s_st.dropped_in;
}
bool attach_generic() {
  gen::set_store(store_fn);
  bool ok = gen::on_link(link_fn);
  ok = gen::on_slot_left(slot_fn) && ok;
  return locks::attach() && ok;
}
#else
bool from_host(const uint8_t*, int) { return false; }
bool on_ops(uint8_t, uint8_t, OpFn) { return false; }
int card_step(int) { return 0; }
int host_step(int) { return 0; }
void hello() {}
Stats stats() { return Stats{}; }
StoreStats store_stats(int) { return StoreStats{0, 0, 0, 0, 0, 0, 0, -1}; }
StoreStats store_stats() { return StoreStats{0, 0, 0, 0, 0, 0, 0, -1}; }
bool attach_generic() { return false; }
const char* project_name(int, uint32_t* project) { if (project) *project = 0; return ""; }
const char* project_name(uint32_t* project) { if (project) *project = 0; return ""; }
bool on_name(NameFn) { return false; }
#endif

}  // namespace link
}  // namespace kv
}  // namespace core
