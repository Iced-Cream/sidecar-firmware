// core/tests/test_route_slots.cpp - the route, the DSP slots and the processor slots wired per link slot (S8d, after S2's
// two links; attach order from S4): a Rytm on the host link (slot 0, the base slot) and an A4 on the second box's USB MIDI
// (slot 1). Each box's
// 51 route / DSP ops reach its own instances and are answered on its own transport; the A4's route takes the A4's
// channels (its profile's audio row) from its hello; its companion HELLO and its leaving close its points and free its
// slots, never the Rytm's; the Rytm's link going closes only its own; the lock service's values go to the box whose sets they are.
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>   // mkdtemp
#include <vector>

#include "check.h"
#include "device/a4.h"
#include "device/audio.h"
#include "device/device.h"
#include "dsp/dsp.h"
#include "generic/generic.h"
#include "hooks.h"
#include "kv/link.h"
#include "platform.h"
#include "proc/proc.h"
#include "route/route.h"

namespace core { void host_fake_time(bool on, uint64_t us); void slot_gone(int slot); }
using namespace core;

static std::vector<std::vector<uint8_t>> g_out0, g_out1;   // what goes back on the host link / the second box's MIDI
static void out0(const uint8_t* m, int n) { g_out0.emplace_back(m, m + n); }
static void out1(const uint8_t* m, int n) { g_out1.emplace_back(m, m + n); }
static uint64_t g_us = 1000000;
static void run(uint32_t ms) {
  for (uint32_t t = 0; t < ms; t += 5) g_us += 5000, host_fake_time(true, g_us), gen::tick((uint32_t)(g_us / 1000));
}
static void drain() { for (int i = 0; i < 64 && kv::link::host_step(8); ++i) {} }
static std::vector<uint8_t> msg(std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  return m;
}
static void in(int t, std::vector<uint8_t> body) {
  auto m = msg(body);
  gen::sysex_link(t, m.data(), (int)m.size());
  drain();
}
// the one 51 answer on that transport's list: [op, seq, owner, value]
static std::vector<uint8_t> answer(std::vector<std::vector<uint8_t>>& out) {
  std::vector<uint8_t> a;
  int k = 0;
  for (auto& m : out)
    if (m.size() >= 11 && m[4] == 0x51 && (m[6] == 0x60 || m[6] == 0x61 || m[6] == 0x70 || m[6] == 0x71)) a = {m[6], m[7], m[8], m[9]}, ++k;
  CHECK(k == 1);
  out.clear();
  return a;
}
static std::vector<uint8_t> hello_a4() {
  return {device::kCmdHello, 1, (uint8_t)(device::kIdA4 >> 7), (uint8_t)(device::kIdA4 & 0x7F), device::kProto, 'A', '4'};
}
static std::vector<uint8_t> route_op(int seq, int owner, int src, int dst) {
  return {0x51, 1, 0x20, (uint8_t)seq, (uint8_t)owner, (uint8_t)src, (uint8_t)dst, 0x40, 0};
}
static std::vector<uint8_t> place_op(int seq, int owner, const char* name) {
  std::vector<uint8_t> b = {0x51, 1, 0x30, (uint8_t)seq, (uint8_t)owner, 0x7F};
  for (const char* c = name; *c; ++c) b.push_back((uint8_t)*c);
  return b;
}

struct Probe : proc::Proc {
  void process(const proc::Block&) override {}
  void set_param(int, int) override {}
  const char* name() const override { return "PROBE"; }
};

int main() {
  host_fake_time(true, g_us);
  char tmpl[] = "/tmp/core-routeslots-XXXXXX";
  CHECK(mkdtemp(tmpl));
  const std::string card = tmpl;
  host_set_card(tmpl);
  mkdir((card + "/.rytm").c_str(), 0755);
  hooks.to_rytm = out0;
  CHECK(gen::begin());
  CHECK(kv::link::attach_generic());
  void* arena = std::aligned_alloc(64, dsp::kArenaSlots * dsp::kSlotBytes);
  CHECK(dsp::begin(arena, dsp::kArenaSlots * dsp::kSlotBytes));
  run(10);

  // the Rytm on the host link (on USB: the base slot), an A4 on the second box's USB MIDI (slot 1, its own folder)
  device::rytm_on_usb(true);
  in(0, {0x35, 1, 0, 100, 3});
  device::set_out(1, out1);
  in(1, hello_a4());
  CHECK(device::g_links[1].box == &device::kA4 && device::g_base == &device::g_links[0]);
  CHECK(route::device(0) == &out::kRytmMk2 && route::device(1) == device::kA4.audio);   // each route the box's channels
  run(200);
  g_out0.clear(), g_out1.clear();

  // the A4's route ops reach slot 1's route, answered on its own transport; the A4's channels (T1 stem -> T1 input loops)
  in(1, route_op(1, 9, 2, 2));
  CHECK(answer(g_out1) == (std::vector<uint8_t>{0x61, 1, 9, route::kLoop}) && g_out0.empty());
  in(1, route_op(2, 9, 6, 0));   // IN 6: not an A4 channel
  CHECK(answer(g_out1)[3] == route::kBad);
  in(1, route_op(3, 9, 2, 3));   // T1 stem -> T2 input
  CHECK(answer(g_out1) == (std::vector<uint8_t>{0x60, 3, 9, 0}) && g_out0.empty());
  CHECK(route::point(1, 0).open && !route::point(0, 0).open);
  // the Rytm's on the host link: slot 0's route, answered there; the same owner and point numbers
  in(0, route_op(4, 9, 3, 0));
  CHECK(answer(g_out0) == (std::vector<uint8_t>{0x60, 4, 9, 0}) && g_out1.empty());
  CHECK(route::point(0, 0).open && route::point(0, 0).src == 3 && route::point(1, 0).src == 2);

  // DSP slots per box: each box's PLACE takes its own slot 0
  in(1, place_op(5, 9, "WIDTH"));
  CHECK(answer(g_out1) == (std::vector<uint8_t>{0x70, 5, 9, 0}));
  in(0, place_op(6, 9, "DELAY"));
  CHECK(answer(g_out0) == (std::vector<uint8_t>{0x70, 6, 9, 0}));
  CHECK(!strcmp(proc::slot(1, 0)->name(), "WIDTH") && !strcmp(proc::slot(0, 0)->name(), "DELAY"));
  CHECK(gen::stats().other_slot == 0);   // (the route and DSP ops are not the base-slot-only services)

  // the lock service's values go to the box whose sets they are (the Rytm's here): a GAIN on point 0 reaches slot 0's only
  in(0, {0x51, 1, 0x10, 6, 1, route::kTarget, 0, 1});         // set 6: track 1, target 64 (the gains), param 0 (point 0)
  in(0, {0x51, 1, 0x11, 6, 0, 1, 1234 >> 7, 1234 & 0x7F});    // its base
  CHECK(route::point(0, 0).gain == 1234 && route::point(1, 0).gain == 8192);

  // the Rytm's stream gone (attach order, S4: her box left slot 0): her slot's points close, the A4's stay, and the A4's slot
  // is the base (the base-slot-only services); back, she takes slot 0 again and is the base, her route to be asked again
  device::rytm_on_usb(false);
  gen::idle_save();
  run(200);
  CHECK(device::g_base == &device::g_links[1] && route::point(1, 0).open && !route::point(0, 0).open);
  for (int k = 0; k < 3; ++k) device::step();
  device::rytm_on_usb(true);
  gen::idle_save();
  run(200);
  CHECK(device::g_base == &device::g_links[0] && device::rytm_slot() == 0 && route::point(1, 0).open);
  in(0, route_op(11, 9, 3, 0));
  CHECK(answer(g_out0)[0] == 0x60 && route::point(0, 0).open);
  CHECK(dsp::slot(0, 0).state != dsp::kPlacedState && dsp::slot(1, 0).state == dsp::kPlacedState);   // (her blocks went too)
  in(0, place_op(12, 9, "DELAY"));
  const std::vector<uint8_t> pa = answer(g_out0);   // (in a slot of hers not still fading out: 1 here)
  CHECK(pa[0] == 0x70 && pa[1] == 12 && pa[2] == 9);
  const int ds = pa[3];
  run(200);
  g_out0.clear(), g_out1.clear();

  // the A4 companion's HELLO (51 00): slot 1's points close and its slots are freed; the Rytm's stay
  in(1, {0x51, 1, 0x00, 0, 0, 0, 0, 0x2A});
  CHECK(!route::point(1, 0).open && route::point(0, 0).open);
  CHECK(dsp::slot(1, 0).state != dsp::kPlacedState && dsp::slot(0, ds).state == dsp::kPlacedState);
  // (the rest of it is the A4's own STORE since S8a: answered on its own link, nothing counted as another slot's)
  CHECK(gen::stats().other_slot == 0);
  CHECK(!g_out1.empty() && g_out1.back()[4] == 0x51 && g_out1.back()[6] == 0x40 && g_out0.empty());
  g_out1.clear();

  // the Rytm's link gone (the Pi's bridge::rytm_gone: a link reset of slot 0): slot 0's points close and its blocks are
  // freed; the A4's stay
  in(1, route_op(8, 9, 2, 3));
  CHECK(answer(g_out1)[0] == 0x60);
  run(200);
  slot_gone(0);   // (bridge::rytm_gone's)
  CHECK(!route::point(0, 0).open && route::stats(0).open == 0 && dsp::slot(0, 0).state != dsp::kPlacedState);
  CHECK(route::stats(1).open == 1);

  // the A4 leaving: slot 1's route back to the Rytm's channels, everything of it closed
  in(1, route_op(7, 9, 2, 3));
  CHECK(answer(g_out1)[0] == 0x60);
  device::set_out(1, nullptr);
  run(10);
  CHECK(route::device(1) == &out::kRytmMk2 && route::stats(1).open == 0);

  // the other order (a lone A4 first as the host link: slot 0 by attach order; the Rytm then on the second box's USB MIDI,
  // her 35 there: slot 1): the Rytm's link going closes slot 1's points, the A4's stay
  device::reset();
  run(200);
  in(0, hello_a4());
  CHECK(device::g_links[0].box == &device::kA4);
  device::set_out(1, out1);
  in(1, {0x35, 1, 0, 100, 3});
  CHECK(device::rytm_slot() == 1 && device::route_of(1) == 1);
  run(200);
  g_out0.clear(), g_out1.clear();
  in(1, route_op(9, 9, 3, 4));
  CHECK(answer(g_out1)[0] == 0x60 && route::stats(1).open == 1);
  in(0, route_op(10, 9, 2, 3));
  CHECK(answer(g_out0)[0] == 0x60 && route::stats(0).open == 1);
  device::set_out(1, nullptr);
  CHECK(route::stats(1).open == 0 && route::stats(0).open == 1);

  std::free(arena);
  printf("test_route_slots: PASS\n");
  return 0;
}
