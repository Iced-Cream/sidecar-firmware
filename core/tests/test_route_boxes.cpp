// core/tests/test_route_boxes.cpp - the audio route, the processor slots and the DSP slots per box (S8d, decided
// 2026-11-28, scope section 8): two boxes, each with its own 64 points, 4 processor slots, answers, stamp and render
// side; no cross-box routes; each box's channels from its profile (the Rytm's 12/12, the A4's tracks 1-4 and INPUT, the
// Digitakt's stereo return).
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "check.h"
#include "device/audio.h"
#include "device/device.h"
#include "device/a4.h"
#include "device/digitakt.h"
#include "dsp/dsp.h"
#include "proc/proc.h"
#include "route/route.h"

using namespace core;

static std::vector<uint8_t> msg(std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54, 0x51, 1};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  return m;
}
// a route op on box b's link; the answer to a ROUTE / MOVE: point (>= 0) or -code
static int answer(int b) {
  uint8_t a[16];
  int n = route::take_answer(b, a, sizeof a);
  CHECK(n == 11 && a[4] == 0x51 && a[5] == 1 && a[10] == 0xF7);
  CHECK(route::take_answer(b, a, sizeof a) == 0);   // one answer, on this box only
  if (a[6] == 0x60) return a[9];
  CHECK(a[6] == 0x61);
  return -a[9];
}
static bool send(int b, std::vector<uint8_t> body) {
  auto m = msg(body);
  return route::sysex(b, m.data(), (int)m.size());
}
static int rt(int b, int seq, int owner, int src, int dst, int gain = 8192) {
  send(b, {0x20, (uint8_t)seq, (uint8_t)owner, (uint8_t)src, (uint8_t)dst, (uint8_t)(gain >> 7), (uint8_t)(gain & 0x7F)});
  return answer(b);
}

// a box's buffers: IN c at 0.5 + c / 100 + box / 10 (to tell the boxes apart), OUT cleared
struct Bufs {
  float in[12][256], out[12][256];
  const float* ip[12];
  float* op[12];
  void fill(int box, int n) {
    for (int c = 0; c < 12; ++c) {
      for (int f = 0; f < n; ++f) in[c][f] = 0.5f + c / 100.0f + box / 10.0f, out[c][f] = 0.0f;
      ip[c] = in[c];
      op[c] = out[c];
    }
  }
};
static Bufs g_b[2];
static void render(int box, int n) {
  g_b[box].fill(box, n);
  route::process(box, g_b[box].ip, g_b[box].op, n);
}
// a block with the box's processor slots too, as the engine runs one (its queue drained: a FREE waits for its
// reset_slot, S8f)
static void render_proc(int box, int n) {
  proc::begin(box);
  render(box, n);
  proc::end(box);
}
static bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }
static bool silent(int box, int n) {
  for (int c = 0; c < 12; ++c)
    for (int f = 0; f < n; ++f) if (g_b[box].out[c][f] != 0.0f) return false;
  return true;
}

// a stand-in processor: out[ch] += k x in[2]
struct Probe : proc::Proc {
  float k = 0.0f;
  int resets = 0, params = 0;
  void process(const proc::Block& b) override {
    for (int f = 0; f < b.frames; ++f) b.out[0][f] += k * b.in[2][f];
  }
  void set_param(int, int v) override { ++params; k = (float)v / 8192.0f; }
  void link_reset() override { ++resets; }
  const char* name() const override { return "PROBE"; }
};

static void test_route_tables() {
  // 64 points a box: box 0 full at 64, box 1 still takes its own 64, with the same owner and seq numbers
  CHECK(route::kPoints == 64 && route::kBoxes == 2 && route::kSlots == 4 && route::kNodes == 20);
  for (int k = 0; k < route::kPoints; ++k) CHECK(rt(0, k, 9, 11, 2) == k);
  CHECK(rt(0, 40, 9, 11, 2) == -route::kFull);
  CHECK(route::stats(0).open == route::kPoints && route::stats(1).open == 0 && !route::any(1));
  for (int k = 0; k < route::kPoints; ++k) CHECK(rt(1, k, 9, 10, 3) == k);
  CHECK(rt(1, 41, 9, 10, 3) == -route::kFull);
  CHECK(route::point(0, 5).src == 11 && route::point(1, 5).src == 10);
  // UNROUTE every point of owner 9 on box 0: box 1's owner 9 keeps its points
  CHECK(send(0, {0x22, 9, 0x7F}));
  CHECK(route::stats(0).open == 0 && route::stats(1).open == route::kPoints);
  // a gain on box 1 does not reach box 0's (closed) point of the same number
  CHECK(send(1, {0x23, 9, 5, 0x20, 0}) && route::point(1, 5).gain == 4096);
  CHECK(!route::set_gain(0, 5, 8192) && route::set_gain(1, 5, 8192));
  // reset(1) leaves box 0
  CHECK(rt(0, 50, 4, 3, 0) == 0);
  route::reset(1);
  CHECK(route::stats(1).open == 0 && route::point(0, 0).open);
  route::reset(0);
  for (int i = 0; i < 4; ++i) render(0, route::kRamp), render(1, route::kRamp);
  CHECK(!route::any(0) && !route::any(1));
  // a box out of range: nothing
  CHECK(!send(2, {0x20, 1, 1, 3, 0, 0x40, 0}) && route::take_answer(2, nullptr, 0) == 0 && !route::any(-1));
}

static void test_route_isolation() {
  // box 0: SD (IN 3) -> MAIN L; box 1: BD (IN 2) -> MAIN R. Rendering one box never touches the other's buffers, frames
  // or ramps.
  CHECK(rt(0, 1, 6, 3, 0) == 0);
  CHECK(rt(1, 1, 6, 2, 1) == 0);
  int64_t f0 = route::frames(0), f1 = route::frames(1);
  g_b[1].fill(1, 64);
  render(0, route::kRamp);
  render(0, 64);
  CHECK(near(g_b[0].out[0][63], 0.53f) && g_b[0].out[1][63] == 0.0f);
  CHECK(silent(1, 64));                                   // box 1's OUT untouched
  CHECK(route::frames(0) == f0 + route::kRamp + 64 && route::frames(1) == f1);
  // box 1's point has not moved: its ramp starts on its own first block
  render(1, 64);
  CHECK(g_b[1].out[1][63] > 0.0f && g_b[1].out[1][63] < 0.6f * 0.5f && g_b[1].out[0][63] == 0.0f);
  render(1, route::kRamp);
  CHECK(near(g_b[1].out[1][route::kRamp - 1], 0.62f));    // BD of box 1: 0.5 + 0.02 + 0.1
  // stamps on each box's own frame count: box 0 is ahead of box 1, so the same block lands at different frames
  for (int i = 0; i < 20; ++i) render(0, 256);
  route::stamp(0, 0);
  route::stamp(1, 0);
  CHECK(route::set_gain(0, 0, 0) && route::set_gain(1, 0, 0));
  route::stamp(0, -1);
  route::stamp(1, -1);
  CHECK(route::stats(0).timed == 1 && route::stats(1).timed == 1 && route::stats(0).resyncs == 1 && route::stats(1).resyncs == 1);
  route::reset(0);
  route::reset(1);
  for (int i = 0; i < 4; ++i) render(0, route::kRamp), render(1, route::kRamp);
  CHECK(!route::any(0) && !route::any(1));
}

static void test_route_profiles() {
  // the default for every box is the Rytm
  CHECK(route::device(0) == &out::kRytmMk2 && route::device(1) == &out::kRytmMk2);
  // box 1 an A4: IN 2-5 tracks 1-4, 6-9 none, 10-11 INPUT; OUT 0-1 MAIN, 2-5 tracks 1-4, 6-11 none
  const out::Device* a4 = device::kA4.audio;
  CHECK(rt(1, 1, 6, 3, 0) == 0);
  route::set_device(1, a4);                               // another table: box 1's points close
  CHECK(route::device(1) == a4 && route::stats(1).open == 0);
  route::set_device(1, a4);                               // the same: nothing
  for (int c = 6; c <= 9; ++c) CHECK(rt(1, 10 + c, 6, c, 0) == -route::kBad);
  for (int c = 6; c <= 11; ++c) CHECK(rt(1, 20 + c, 6, 3, c) == -route::kBad);
  CHECK(rt(1, 40, 6, 2, 2) == -route::kLoop);             // T1 stem -> T1 input
  CHECK(rt(1, 41, 6, 2, 3) == 0);                         // T1 stem -> T2 input
  CHECK(rt(1, 42, 6, 3, 2) == -route::kLoop);             // T2 stem -> T1 input closes T1 > T2 > T1
  CHECK(rt(1, 43, 6, 10, 5) == 1);                        // INPUT L -> T4 input
  CHECK(rt(1, 44, 6, 11, route::slot_chan(0, 0)) == 2);   // INPUT R -> slot 0 L
  CHECK(rt(1, 45, 6, route::slot_chan(0, 0), 0) == 3);    // slot 0 -> MAIN L
  CHECK(!strcmp(route::in_name(1, 2), "T1") && !strcmp(route::out_name(1, 3), "T2") && !strcmp(route::in_name(1, 10), "IN L") &&
        !strcmp(route::out_name(1, 0), "MAIN L") && !strcmp(route::out_name(1, 7), "-") && !strcmp(route::in_name(1, 7), "-"));
  // box 0 stays the Rytm: the Rytm's channels and words
  CHECK(rt(0, 1, 6, 7, 4) == 0 && !strcmp(route::in_name(0, 3), "SD") && !strcmp(route::out_name(0, 11), "CY/CB"));
  CHECK(rt(0, 2, 6, 3, 5) == -route::kLoop);              // SD stem -> SD input, as before
  // box 1 a Digitakt: a stereo return (OUT 0-1), no voice inputs, so no voice loops; its 12 IN channels all sources
  route::set_device(1, device::kDigitakt.audio);
  CHECK(route::stats(1).open == 0);
  CHECK(rt(1, 50, 6, 3, 2) == -route::kBad);
  CHECK(rt(1, 51, 6, 3, 0) == 0 && rt(1, 52, 6, 9, 1) == 1 && rt(1, 53, 6, 11, 1) == 2);
  route::set_device(1, nullptr);                          // back to the Rytm
  route::reset(0);
  for (int i = 0; i < 4; ++i) render(0, route::kRamp), render(1, route::kRamp);
  CHECK(route::device(1) == &out::kRytmMk2 && !route::any(0) && !route::any(1));
}

static void test_proc() {
  static Probe p0, p1, extra;
  CHECK(proc::kSlots == 4 && proc::kBoxes == 2);
  CHECK(!proc::register_slot(0, proc::kSlots, &extra) && !proc::register_slot(2, 0, &extra));
  CHECK(proc::register_slot(0, 0, &p0) && proc::register_slot(1, 0, &p1));   // slot 0 on each box: two instances
  CHECK(!proc::register_slot(1, 0, &extra));
  CHECK(proc::slot(0, 0) == &p0 && proc::slot(1, 0) == &p1 && proc::any(0) && proc::any(1));
  // params, link resets and MIDI stay on their box
  CHECK(proc::set_param(1, 0, 0, 16383) && !proc::set_param(1, 1, 0, 1));
  proc::link_reset(0);
  CHECK(proc::midi(1, 0, 0x90, 60, 100));
  proc::Block b{};
  float in[12][64] = {}, out[12][64] = {};
  for (int c = 0; c < 12; ++c) b.in[c] = in[c], b.out[c] = out[c];
  for (int f = 0; f < 64; ++f) in[2][f] = 0.5f;
  b.frames = 64;
  proc::process(0, b);
  CHECK(p0.params == 0 && p0.resets == 1 && p1.params == 0 && p1.resets == 0 && out[0][63] == 0.0f);
  proc::process(1, b);
  CHECK(p1.params == 1 && p1.resets == 0 && near(out[0][63], 0.5f * 16383.0f / 8192.0f));
  CHECK(proc::stats(0).blocks == 1 && proc::stats(1).blocks == 1 && proc::stats(1).midi == 1 && proc::stats(0).midi == 0);
  // clearing box 1's slot 0 while box 0 is mid-block: box 1 is released at once (its own render side is idle)
  proc::begin(0);
  proc::clear_slot(1, 0);
  CHECK(proc::released(1, 0) && proc::slot(0, 0) == &p0);
  proc::clear_slot(0, 0);
  CHECK(!proc::released(0, 0));                           // box 0's block is under way
  proc::end(0);
  CHECK(proc::released(0, 0) && !proc::any(0) && !proc::any(1));
}

static std::vector<uint8_t> dsp_answer(int box) {
  uint8_t a[64];
  int n = dsp::take_answer(box, a, sizeof a);
  return std::vector<uint8_t>(a, a + n);
}
static int place(int box, int seq, int owner, int slot, const char* name) {
  std::vector<uint8_t> body = {0x30, (uint8_t)seq, (uint8_t)owner, (uint8_t)slot};
  for (const char* c = name; *c; ++c) body.push_back((uint8_t)*c);
  auto m = msg(body);
  dsp::sysex(box, m.data(), (int)m.size());
  auto a = dsp_answer(box);
  CHECK(a.size() == 11 && dsp_answer(box).empty());
  return a[6] == 0x70 ? a[9] : -a[9];
}

static void test_dsp() {
  // an arena with room for box 0 only: box 1's PLACE refused full
  void* arena = std::aligned_alloc(64, dsp::kArenaSlots * dsp::kSlotBytes);
  CHECK(dsp::kArenaSlots == 8 && dsp::begin(arena, (size_t)dsp::kSlots * dsp::kSlotBytes));
  CHECK(place(0, 1, 9, 0x7F, "DELAY") == 0);
  CHECK(place(1, 1, 9, 0x7F, "DELAY") == -dsp::kFull);
  // the whole arena: each box its own 4 slots
  CHECK(dsp::begin(arena, dsp::kArenaSlots * dsp::kSlotBytes));
  for (int s = 0; s < dsp::kSlots; ++s) CHECK(place(1, 10 + s, 9, 0x7F, "WIDTH") == s);
  CHECK(place(1, 20, 9, 0x7F, "WIDTH") == -dsp::kFull);
  CHECK(place(1, 21, 9, 4, "WIDTH") == -dsp::kBad);
  CHECK(place(0, 22, 9, 1, "FILTER") == 1);
  CHECK(dsp::stats(0).used == 2 && dsp::stats(1).used == 4);
  CHECK(!strcmp(dsp::slot(0, 0).block, "DELAY") && !strcmp(dsp::slot(1, 0).block, "WIDTH"));
  CHECK(!strcmp(proc::slot(0, 0)->name(), "DELAY") && !strcmp(proc::slot(1, 0)->name(), "WIDTH"));
  CHECK(dsp::users(dsp::find("WIDTH")) == 4 && dsp::users(dsp::find("DELAY")) == 1);
  // box 1's slot 2 in a box-1 route; box 0's FREE of owner 9 frees only box 0's slots
  CHECK(rt(1, 1, 9, 3, route::slot_chan(2, 0)) == 0);
  auto f = msg({0x31, 9, 0x7F});
  CHECK(dsp::sysex(0, f.data(), (int)f.size()));
  for (int i = 0; i < 3; ++i) render_proc(0, 64), dsp::poll();
  CHECK(dsp::stats(0).used == 0 && dsp::stats(1).used == 4 && route::point(1, 0).open);
  // the HELLO of box 1 (reset(1)): its slots go after its point fades
  route::reset(1);
  dsp::reset(1);
  CHECK(dsp::slot(1, 2).state == dsp::kFading);
  for (int i = 0; i < 4; ++i) render_proc(1, route::kRamp), dsp::poll();
  CHECK(dsp::stats(1).used == 0 && !proc::any(0) && !proc::any(1) && !route::any(1));
  std::free(arena);
}

int main() {
  test_route_tables();
  test_route_isolation();
  test_route_profiles();
  test_proc();
  test_dsp();
  printf("test_route_boxes: PASS\n");
  return 0;
}
