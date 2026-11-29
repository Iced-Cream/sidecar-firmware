// core/kv/link.cpp - see link.h.
#include "link.h"

#include <string.h>

#include "../hooks.h"
#include "../msamp/cardq.h"
#include "../locks/locks.h"
#include "../dsp/dsp.h"
#include "../code/code.h"
#include "../bulk/bulk.h"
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
struct Msg { uint16_t n; uint8_t box; uint8_t d[kMsgMax]; };   // box: the link slot it came in on (the sample pool's)
// a single-producer single-consumer ring (acquire/release on the indices, as pi/engine/spsc.h)
template <uint32_t N>
struct Ring {
  Msg buf[N];
  alignas(64) uint32_t wr = 0;
  alignas(64) uint32_t rd = 0;
  bool push(const uint8_t* m, int n, int box = 0) {
    uint32_t w = __atomic_load_n(&wr, __ATOMIC_RELAXED), r = __atomic_load_n(&rd, __ATOMIC_ACQUIRE);
    if (w - r >= N || n > kMsgMax) return false;
    buf[w & (N - 1)].n = (uint16_t)n;
    buf[w & (N - 1)].box = (uint8_t)box;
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
Ring<64> s_out;   // card -> control: a 4 KB READ is 37 DATA messages
Stats s_st;
CardBackend s_card;
Store s_store(&s_card);
void out(const uint8_t* m, int n) {
  if (!s_out.push(m, n)) ++s_st.dropped_out;
}
Service s_svc(&s_store, out);
}  // namespace

namespace {
char s_name[kNameMax + 1];
uint32_t s_name_project;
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
  samples::on_project(device::cur().index, p);   // the box's sample pool (core/samples), read on the card core
  if (&device::cur() != device::g_base) return true;   // another box's NAME: its pool only (the rest is the base box's)
  if (p == s_name_project && !strcmp(nm, s_name)) return true;
  memcpy(s_name, nm, (size_t)k + 1);
  s_name_project = p;
  for (NameFn f : s_name_fn) if (f) f(s_name, p);
  return true;
}
}  // namespace

const char* project_name(uint32_t* project) {
  if (project) *project = s_name_project;
  return s_name;
}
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
  if (locks::is_lock_op(m[6])) return locks::sysex(m, n);   // the control core's own: the ticks arrive here too
  if (route::is_route_op(m[6])) return route::sysex(device::cur().index, m, n);   // the box in hand's route: answers in host_step
  if (dsp::is_dsp_op(m[6])) return dsp::sysex(device::cur().index, m, n);         // its graphs' blocks (core/dsp)
  if (code::is_code_op(m[6])) {                              // shipped code (core/code): the card core's but the fast path
    int r = code::from_host(m, n);
    if (r != 1) return r == 0;
    if (!s_in.push(m, n)) { ++s_st.dropped_in; return false; }
    return true;
  }
  for (const OpHandler& h : s_ops)                           // services that registered ops (the screen stack, the
    if (h.fn && m[6] >= h.first && m[6] <= h.last) return h.fn(m, n);   // status: S8h), the control core's too
  if (bulk::is_bulk_op(m[6])) {                              // bulk transfers (core/bulk): the card core's
    if (bulk::from_host(m, n) != 1) return false;
    if (!s_in.push(m, n)) { ++s_st.dropped_in; return false; }
    return true;
  }
  if (bundle::service::is_bundle_op(m[6])) {                 // bundles (core/bundle/service): the card core's
    if (bundle::service::from_host(m, n) != 1) return false;
    if (!s_in.push(m, n, device::cur().index)) { ++s_st.dropped_in; return false; }   // the asking box's pool
    return true;
  }
  if (samples::is_samples_op(m[6])) {                        // the box's sample pool (core/samples): the card core's
    if (!s_in.push(m, n, device::cur().index)) { ++s_st.dropped_in; return false; }
    return true;
  }
  if (m[6] == kOpName) return name(m, n);                    // the control core's too: nothing on the card
  // the companion's HELLO starts its session: the sets it declared before are gone with it (it declares them again
  // once answered). Here and not at the screen's 35, which may come after the HELLO and would wipe the new sets.
  if (m[6] == kOpHello) locks::reset(), route::reset(device::cur().index), dsp::reset(device::cur().index), code::hello();   // route points, graphs, code owners too
  if (!s_in.push(m, n)) { ++s_st.dropped_in; return false; }
  return true;
}

int card_step(int max_ops) {
  int k = 0;
  while (k < max_ops) {
    Msg* m = s_in.front();
    if (!m) break;
    if (code::is_code_op(m->d[6])) {
      if (!code::card_can_take(m->d, m->n)) break;   // the load buffer is still the control core's: next time
      code::card_op(m->d, m->n);
    } else if (bulk::is_bulk_op(m->d[6])) {
      bulk::card_op(m->d, m->n);
    } else if (bundle::service::is_bundle_op(m->d[6])) {
      bundle::service::card_op(m->box, m->d, m->n);
    } else if (samples::is_samples_op(m->d[6])) {
      samples::card_op(m->box, m->d, m->n);
    } else {
      if (m->d[6] == kOpHello) code::card_hello(), bulk::card_hello(), bundle::service::card_hello();   // a transfer under way goes with the session
      s_svc.sysex(m->d, m->n);
    }
    s_in.pop();
    ++k;
    ++s_st.ops;
  }
  code::card_poll();
  bulk::card_poll();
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
  // bulk before code: an upload's 6E DONE goes out before the 74 / 75 its blob's load brings (core/code)
  for (int an; k < max_msgs && (an = bulk::take_answer(a, sizeof a)) > 0; ++k, ++s_st.out) core::to_rytm(a, an);
  for (int an; k < max_msgs && (an = code::take_answer(a, sizeof a)) > 0; ++k, ++s_st.out) core::to_rytm(a, an);
  for (int an; k < max_msgs && (an = bundle::service::take_answer(a, sizeof a)) > 0; ++k, ++s_st.out) core::to_rytm(a, an);
  while (k < max_msgs) {
    Msg* m = s_out.front();
    if (!m) break;
    core::to_rytm(m->d, m->n);
    s_out.pop();
    ++k;
    ++s_st.out;
  }
  return k;
}

void hello() { locks::reset(); route::reset(device::cur().index); dsp::reset(device::cur().index); code::hello(); }
Stats stats() { return s_st; }
StoreStats store_stats() {
  const Service::Counts c = s_svc.counts();
  return StoreStats{s_store.project(), s_store.records(), c.hellos, c.reads, c.writes, c.keeps, c.refused,
                    c.refused ? (int)c.last_refused : -1};
}

static bool store_fn(const uint8_t* d, int len) { return d[4] == kCmd && (from_host(d, len), true); }
// a link reset for another box: the sets go; the Rytm's 35 is not the store session's start (the HELLO is)
// A link reset: the lock sets go (the Rytm's 35 is not the store session's start: the HELLO is). The route points and DSP
// slots are per box (S8d) and reset elsewhere: a box's own companion HELLO, a new box in its slot (core/generic
// sync_boxes), or its link gone (core::slot_gone).
static void link_fn(const char* why) {
  if (why && !strcmp(why, "hello")) return;
  locks::reset();
  code::hello();
}
bool attach_generic() {
  gen::set_store(store_fn);
  bool ok = gen::on_link(link_fn);
  return locks::attach() && ok;
}
#else
bool from_host(const uint8_t*, int) { return false; }
bool on_ops(uint8_t, uint8_t, OpFn) { return false; }
int card_step(int) { return 0; }
int host_step(int) { return 0; }
void hello() {}
Stats stats() { return Stats{}; }
StoreStats store_stats() { return StoreStats{0, 0, 0, 0, 0, 0, 0, -1}; }
bool attach_generic() { return false; }
const char* project_name(uint32_t* project) { if (project) *project = 0; return ""; }
bool on_name(NameFn) { return false; }
#endif

}  // namespace link
}  // namespace kv
}  // namespace core
