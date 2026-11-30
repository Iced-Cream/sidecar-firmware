// core/tests/test_noteroute_wiring.cpp - note routes wired into the generic engine (S8l after S2): each box's 51
// note-route ops reach its own table through core/generic, base slot or not, and the answers go back on its own link
// (the Rytm on the host link, slot 0; an A4 on the second box's USB MIDI, slot 1); a USB-A device's notes reach the
// routed processor slot of the right box through core/devmidi and proc::midi_to; 6A after a plug; a box's store HELLO /
// device hello closes its routes and no other box's, its 35 screen hello (or an A4's 36) none (S9C: a route made after
// the port-up's store HELLO stays when the screen's hello comes later); a freed processor (core/dsp) loses its held notes.
#include <cstring>
#include <string>
#include <vector>

#include "check.h"
#include "devmidi/devmidi.h"
#include "device/a4.h"
#include "device/device.h"
#include "generic/generic.h"
#include "hooks.h"
#include "noteroute/noteroute.h"
#include "platform.h"
#include "proc/proc.h"

using namespace core;
namespace nr = core::noteroute;

static std::vector<std::vector<uint8_t>> g_out0, g_out1;   // what goes back on the host link / the second box's link
static void out0(const uint8_t* m, int n) { g_out0.emplace_back(m, m + n); }
static void out1(const uint8_t* m, int n) { g_out1.emplace_back(m, m + n); }

static std::vector<uint8_t> sc(std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  return m;
}
static std::vector<uint8_t> store(std::vector<uint8_t> body) {
  body.insert(body.begin(), {0x51, 1});
  return sc(body);
}
static void send(int t, const std::vector<uint8_t>& m) { gen::sysex_link(t, m.data(), (int)m.size()); }
static std::vector<uint8_t> a4_hello() {
  return sc({device::kCmdHello, 1, (uint8_t)(device::kIdA4 >> 7), (uint8_t)(device::kIdA4 & 0x7F), device::kProto, 'A', '4'});
}

struct Rec { int src; uint8_t s, a, b; };
struct TestProc : proc::Proc {
  std::vector<Rec> got;
  void process(const proc::Block&) override {}
  void set_param(int, int) override {}
  void midi(int src, uint8_t s, uint8_t a, uint8_t b) override { got.push_back({src, s, a, b}); }
  const char* name() const override { return "test"; }
};

static void dump(const std::vector<std::vector<uint8_t>>& o, const char* t) {
  for (auto& m : o) { fprintf(stderr, "%s:", t); for (auto c : m) fprintf(stderr, " %02x", c); fputc(10, stderr); }
}
// the last answer on a link: 68 route / -69 code
static int answer(std::vector<std::vector<uint8_t>>& out) {
  CHECK(!out.empty());
  auto a = out.back();
  out.clear();
  CHECK(a.size() == 11 && a[4] == 0x51 && a[5] == 1);
  return a[6] == nr::kNoted ? a[9] : -a[9];
}

int main() {
  char tmpl[] = "/tmp/core-noteroute-XXXXXX";
  CHECK(mkdtemp(tmpl));
  host_set_card(tmpl);
  hooks.to_rytm = out0;
  CHECK(gen::begin());
  device::set_out(1, out1);
  device::rytm_on_usb(true);   // the Rytm streams on USB: slot 0 is the base slot

  // the Rytm on the host link (slot 0, the base slot), an A4 on transport 1 (slot 1)
  send(0, sc({0x35, 1, 0, 100, 3}));
  send(1, a4_hello());
  CHECK(device::g_links[1].box == &device::kA4 && !device::g_links[0].box);
  g_out0.clear(), g_out1.clear();

  static TestProc p0, p0b, p1, p1b;   // box 0 slots 2 and 0; box 1 slots 1 and 3
  CHECK(proc::register_slot(0, 2, &p0) && proc::register_slot(0, 0, &p0b) && proc::register_slot(1, 1, &p1) &&
        proc::register_slot(1, 3, &p1b));

  // ---- each box's ops reach its own table, the answers its own link; slot 1 is not the base slot, still served ----
  send(0, store({nr::kNotes, 1, 7, 0, nr::kAnyChan, 2}));
  gen::tick(0);
  CHECK(g_out1.empty() && answer(g_out0) == 0);
  send(1, store({nr::kNotes, 2, 8, nr::kUsbAAny, 0, 1}));
  gen::tick(0);
  CHECK(g_out0.empty() && answer(g_out1) == 0);
  CHECK(nr::route(0, 0).open && nr::route(0, 0).slot == 2 && nr::route(1, 0).open && nr::route(1, 0).slot == 1);
  CHECK(gen::stats().other_slot == 0);   // the A4's note-route op was not dropped as another slot's

  // ---- a USB-A device's notes through devmidi into each box's routed slot only ----
  static std::vector<std::vector<uint8_t>> thru;
  devmidi::set_forward([](uint8_t s, uint8_t a, uint8_t b) { thru.push_back({s, a, b}); });
  devmidi::plugged(0, true, "KEYSTEP");
  gen::tick(0);   // 6A unasked to both boxes, each on its own link
  CHECK(!g_out0.empty() && g_out0.back()[6] == nr::kDeviceList && g_out0.back()[7] == nr::kUnasked);
  CHECK(!g_out1.empty() && g_out1.back()[6] == nr::kDeviceList && g_out1.back()[9] == 0 &&
        std::string(g_out1.back().begin() + 11, g_out1.back().begin() + 18) == "KEYSTEP");
  g_out0.clear(), g_out1.clear();

  devmidi::midi(0, 0x90, 60, 100);   // channel 1: box 0's route (any channel) and box 1's (channel 1)
  devmidi::midi(0, 0x91, 62, 100);   // channel 2: box 0's only
  proc::begin(0), proc::begin(1);
  CHECK(thru.size() == 2);           // thru as ever
  // box 0's slot 2 got both, once each: only through its route (no every-slot delivery, decided 2026-11-29)
  CHECK(p0.got.size() == 2 && p0.got[0].s == 0x90 && p0.got[0].a == 60 && p0.got[1].s == 0x91 && p0.got[1].a == 62);
  CHECK(devmidi::stats().to_slots == 2);   // messages a route took (the first to both boxes)
  CHECK(p1.got.size() == 1 && p1.got[0].s == 0x90 && p1.got[0].a == 60 && p1.got[0].src == 0);   // box 1: channel 1 only
  CHECK(p1b.got.empty() && p0b.got.empty());   // a filled slot with no route: nothing (box 0's included)
  p0.got.clear(), p1.got.clear();

  // ---- RENOTE on box 1 moves its held note's end to the old slot ----
  send(1, store({nr::kRenote, 3, 8, 0, nr::kUsbAAny, 0, 3}));
  gen::tick(0);
  CHECK(answer(g_out1) == 0);
  proc::begin(1);
  CHECK(p1.got.size() == 1 && p1.got[0].s == 0x80 && p1.got[0].a == 60);
  p1.got.clear();
  devmidi::midi(0, 0x90, 64, 90);
  proc::begin(1);
  CHECK(p1.got.empty() && p1b.got.size() == 1 && p1b.got[0].a == 64);
  p1b.got.clear();

  // ---- a box's hello closes its own routes only ----
  send(1, store({0x00, 0, 0, 0, 0, 1}));   // the A4's store HELLO (51 00)
  CHECK(!nr::route(1, 0).open && nr::route(0, 0).open);
  proc::begin(1);
  CHECK(p1b.got.size() == 1 && p1b.got[0].s == 0x80 && p1b.got[0].a == 64);   // its held note ended
  send(1, store({nr::kNotes, 4, 8, 0, 0, 1}));
  gen::tick(0);
  CHECK(answer(g_out1) == 0);
  send(1, a4_hello());                      // its periodic device hello: the routes stay
  CHECK(nr::route(1, 0).open && nr::route(0, 0).open);
  send(1, store({nr::kUnnote, 8, nr::kEvery}));
  send(0, sc({0x35, 1, 0, 100, 3}));        // the Rytm's 35: its screen's hello, not a store session; the route stays
  CHECK(nr::route(0, 0).open);
  send(0, store({0x00, 0, 0, 0, 1, 1}));    // the Rytm's store HELLO: a new session, its routes close
  CHECK(!nr::route(0, 0).open);

  // ---- S9C: a port-up in the companion's order (store HELLO, a client's NOTES, the screen's hello ~0.5 s later) keeps
  // the route, on either box: the Rytm's 35, the A4's 36 (core/device translate makes it its screen's 35) ----
  send(0, store({0x00, 0, 0, 0, 1, 1}));
  send(0, store({nr::kNotes, 6, 9, nr::kUsbC, nr::kAnyChan, 0}));
  gen::tick(0);
  CHECK(answer(g_out0) >= 0 && nr::route(0, 0).open);
  send(0, sc({0x35, 1, 0, 100, 0x13}));
  CHECK(nr::route(0, 0).open);
  send(1, store({0x00, 0, 0, 0, 0, 1}));
  send(1, store({nr::kNotes, 7, 9, nr::kUsbC, nr::kAnyChan, 0}));
  gen::tick(0);
  CHECK(answer(g_out1) >= 0 && nr::route(1, 0).open);
  send(1, sc({0x36, 1, 0, 100, 0x13}));
  CHECK(nr::route(1, 0).open && nr::route(0, 0).open);
  send(0, store({nr::kUnnote, 9, nr::kEvery}));
  send(1, store({nr::kUnnote, 9, nr::kEvery}));
  CHECK(!nr::route(0, 0).open && !nr::route(1, 0).open);
  g_out0.clear(), g_out1.clear();

  // ---- unplug: devmidi's note-offs reach the routed slot, 6A to both ----
  send(1, store({nr::kNotes, 5, 8, 0, nr::kAnyChan, 1}));
  gen::tick(0);
  CHECK(answer(g_out1) == 0);
  devmidi::midi(0, 0x95, 70, 100);
  proc::begin(1);
  p1.got.clear();
  devmidi::plugged(0, false, "");
  proc::begin(1);
  CHECK(p1.got.size() == 1 && p1.got[0].s == 0x85 && p1.got[0].a == 70 && nr::route(1, 0).held == 0);
  gen::tick(0);
  CHECK(!g_out0.empty() && !g_out1.empty() && g_out1.back()[6] == nr::kDeviceList && g_out1.back()[8] == 0);

  printf("test_noteroute_wiring: ok\n");
  return 0;
}
