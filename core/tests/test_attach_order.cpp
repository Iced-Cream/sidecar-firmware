// core/tests/test_attach_order.cpp - slots by attach order, folders by box type, in the generic engine (port plan S4, #30;
// design decided 2026-11-21, docs/device-profiles.md "Several devices"): slot 0 presumed the Rytm's at boot until a box says
// otherwise; the first box to attach takes slot 0, the second slot 1, any two box types in either order (an A4 and a Digitakt
// with no Rytm; the Rytm in slot 1); a third is refused (kWait, no USB slot). A box that leaves frees its slot (its slot's
// services reset through device::g_slot_left, in its Scope), the other box stays where it is and becomes the base if it was
// not; its folder stays the slot's for writes still queued. A box back while its slot is still kept takes that slot again;
// slothold= keeps a slot for its box a while. The USB enumeration (usb_attach / usb_detach) and the hellos agree. A
// transport that goes nowhere answers only a real hello.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>   // mkdtemp
#include <vector>

#include "check.h"
#include "clock/clock.h"
#include "core_port.h"
#include "device/a4.h"
#include "device/device.h"
#include "device/digitakt.h"
#include "generic/generic.h"
#include "hooks.h"
#include "platform.h"

using namespace core;

static std::vector<std::vector<uint8_t>> g_out, g_out1;
static void out0(const uint8_t* m, int n) { g_out.emplace_back(m, m + n); }
static void out1(const uint8_t* m, int n) { g_out1.emplace_back(m, m + n); }
static void send(int t, const std::vector<uint8_t>& m) { gen::sysex_link(t, m.data(), (int)m.size()); }
static std::vector<uint8_t> sidecar(std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xf0, 0x7d, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xf7);
  return m;
}
static int hello(int t, uint16_t id) {   // its answer's status on its own transport, -1 none
  std::vector<std::vector<uint8_t>>& o = t ? g_out1 : g_out;
  o.clear();
  send(t, sidecar({device::kCmdHello, 1, (uint8_t)(id >> 7), (uint8_t)(id & 0x7f), 1}));
  return o.empty() ? -1 : o.back()[8];
}
static void rytm35(int t) { send(t, sidecar({0x35, 1, 0, 100, 3})); }
static const device::Profile* held(int s) { return device::g_links[s].held; }
static const device::Profile* kRytmP() { return &device::rytm(); }
static void idle(int n = 3) { for (int i = 0; i < n; ++i) gen::idle_save(), device::step(true); }   // (idle_save steps the device only when nothing else is owed)

static void (*g_left_real)(int) = nullptr;
static std::vector<int> g_left;   // slot_left's calls, each checked to run in that slot's Scope
static void left_spy(int s) {
  CHECK(device::cur().index == s);
  g_left.push_back(s);
  g_left_real(s);
}

static std::string g_card;
static bool on_card(const char* p) { struct stat st; return stat((g_card + p).c_str(), &st) == 0; }   // (the raw card: no slot's folder)

static uint64_t g_us = 1000000;
static void at_ms(uint64_t ms) { g_us = ms * 1000, host_fake_time(true, g_us); }

static void fresh() {   // as a boot: slot 0 presumed the Rytm's, transport 1's sender set again
  device::reset();
  hooks.to_rytm = out0;
  device::set_out(1, out1);
  g_out.clear(), g_out1.clear(), g_left.clear();
}

int main() {
  char tmpl[] = "/tmp/core-attach-XXXXXX";
  CHECK(mkdtemp(tmpl));
  host_set_card(tmpl);
  g_card = tmpl;
  at_ms(1000);
  hooks.to_rytm = out0;
  CHECK(gen::begin());
  g_left_real = device::g_slot_left;
  CHECK(g_left_real);
  device::g_slot_left = left_spy;
  device::g_hold_ms = 0;
  device::set_out(1, out1);

  // ---- boot: slot 0 presumed the Rytm's (a lone stock Rytm says nothing first), slot 1 free, transport 1 goes nowhere
  CHECK(held(0) == kRytmP() && device::g_links[0].presumed && !held(1));
  CHECK(device::route_of(0) == 0 && device::route_of(1) == -1 && device::g_base == &device::g_links[0]);

  // ---- a Digitakt and an A4, no Rytm: the Digitakt's hello first (the host link) takes slot 0 from the presumed Rytm,
  // quietly (nothing of hers to reset); the A4's on transport 1 takes slot 1. Each in its type's folder
  CHECK(hello(0, device::kIdDigitakt) == device::kOk);
  CHECK(held(0) == &device::kDigitakt && !device::g_links[0].presumed && !strcmp(device::g_links[0].state, "/.dt"));
  CHECK(g_left.empty());
  g_out.clear();
  CHECK(hello(1, device::kIdA4) == device::kOk && g_out.empty());   // answered on its own transport
  CHECK(held(1) == &device::kA4 && !strcmp(device::g_links[1].state, "/.a4"));
  CHECK(clock::slot(1).tracks() == clock::tracks_for(&device::kA4));   // its slot's clock: the A4's tracks
  CHECK(device::route_of(0) == 0 && device::route_of(1) == 1 && device::g_base == &device::g_links[0]);
  CHECK(hello(1, device::kIdA4) == device::kOk && held(1) == &device::kA4);   // its periodic hello: nothing moves
  CHECK(device::usb_attach(kRytmP()) == -1);   // a third box's USB: no slot (it keeps its MIDI, no audio)

  // ---- the console's box selector (design point 8, #47): box=S: by slot or by the box's type, whatever its attach order
  {
    const char* r = nullptr;
    CHECK(device::box_prefix("clock", &r) == -1 && !strcmp(r, "clock"));   // no selector: the base box's, as ever
    CHECK(device::box_prefix("box=dt:clock", &r) == 0 && !strcmp(r, "clock"));
    CHECK(device::box_prefix("box=a4:kv", &r) == 1 && !strcmp(r, "kv"));
    CHECK(device::box_prefix("box=1:kv", &r) == 1 && !strcmp(r, "kv"));
    CHECK(device::box_prefix("box=rytm:kv", &r) == -2);   // no Rytm attached
    CHECK(device::box_prefix("box=7:kv", &r) == -2 && device::box_prefix("box=a4:", &r) == -2 && device::box_prefix("box=", &r) == -2);
    CHECK(!strcmp(device::type_word(&device::kDigitakt), "dt") && !strcmp(device::type_word(&device::kA4), "a4") &&
          !strcmp(device::type_word(kRytmP()), "rytm"));
    {   // the command runs in that slot's Scope
      device::Scope in(device::g_links[device::box_prefix("box=a4:x", &r)]);
      CHECK(device::cur().index == 1);
    }
    CHECK(device::cur().index == 0);
  }

  // ---- another box's hello on the Digitakt's transport (here a Rytm's 4F; a 35 there is dropped while a remote-UI box holds
  // it): the Digitakt left (its slot's services reset in its Scope). Its slot is no other box's until the next idle pass
  // (leaving), so the Rytm waits; then she takes it
  {
    clock::slot(0).sysex(sidecar({clock::kStateCmd, clock::kTransport, clock::kPlay}).data(), 7);
    CHECK(hello(0, device::kIdRytm) == device::kWait);
    CHECK(g_left.size() == 1 && g_left[0] == 0 && !held(0) && device::g_links[0].parting);
    idle();
    CHECK(hello(0, device::kIdRytm) == device::kOk);
    CHECK(held(0) == kRytmP() && held(1) == &device::kA4 && device::rytm_slot() == 0);
    CHECK(device::rytm_route(0) == 0 && device::rytm_route(1) < 0 && device::rytm_home() == 0);   // #36: its transport's taps
    CHECK(clock::slot(0).transport() != clock::kPlay);   // the Digitakt's clock state gone with it
  }

  // ---- the box in slot 0 leaves (its USB MIDI removed): slot 1's box stays where it is and becomes the base; slot 0's
  // folder stays its last holder's until a new one; the transport goes nowhere
  g_left.clear();
  device::transport_gone(0);
  CHECK(g_left.size() == 1 && g_left[0] == 0 && !held(0) && held(1) == &device::kA4);
  CHECK(device::route_of(0) == -1 && device::g_base == &device::g_links[1] && device::cur().index == 1);
  CHECK(device::leaving());
  idle();
  CHECK(!device::leaving() && !device::g_links[0].holding);   // (slothold 0: free at once)
  // a message on a transport that goes nowhere: no slot, no answer, counted
  uint32_t un = gen::stats().unrouted;
  g_out.clear();
  send(0, sidecar({0x51, 1, 0}));
  send(0, {0xf0, 0x7d, 0x52, 0x54, device::kCmdHello, 0xf7});   // a short "hello": no d[6] / d[7] to answer with
  CHECK(gen::stats().unrouted == un + 2 && g_out.empty());
  // a Digitakt now: the free slot 0, the A4 still slot 1 (the base back on slot 0)
  CHECK(hello(0, device::kIdDigitakt) == device::kOk && held(0) == &device::kDigitakt && device::g_base == &device::g_links[0]);

  // ---- the reverse order, with a Rytm: her 35 on the host link confirms slot 0; an A4 on transport 1 takes slot 1
  fresh();
  rytm35(0);
  CHECK(held(0) == kRytmP() && !device::g_links[0].presumed && device::route_of(0) == 0);
  CHECK(hello(1, device::kIdA4) == device::kOk && held(1) == &device::kA4);
  CHECK(device::usb_attach(kRytmP()) == 0 && device::usb_attach(&device::kA4) == 1);   // their USB: the same slots both ways
  idle();
  CHECK(held(0) == kRytmP() && held(1) == &device::kA4);
  // the Rytm leaves (her USB gone): the A4 stays slot 1 and is the base; the Rytm back takes slot 0 again
  device::usb_detach(0);
  idle(1);
  CHECK(!held(0) && held(1) == &device::kA4 && device::g_base == &device::g_links[1]);
  idle();
  CHECK(device::usb_attach(kRytmP()) == 0);
  idle(1);
  CHECK(held(0) == kRytmP() && device::route_of(0) == 0);   // her MIDI on the host link (a stock Rytm says no 35)

  // ---- USB first, an A4 before any hello: its enumeration takes slot 0 from the presumed Rytm; the Rytm's USB after it slot 1
  fresh();
  CHECK(system(("rm -rf '" + g_card + "/.rytm' '" + g_card + "/.a4'").c_str()) == 0 && !on_card("/.rytm"));
  CHECK(device::usb_attach(&device::kA4) == 0);
  idle(1);
  CHECK(held(0) == &device::kA4 && !device::g_links[0].presumed);
  CHECK(device::usb_attach(kRytmP()) == 1);
  idle(1);
  CHECK(held(1) == kRytmP() && device::rytm_slot() == 1);
  idle();
  CHECK(on_card("/.a4") && on_card("/.rytm"));   // each holder's folder made, a stock Rytm's too (nothing else makes /.rytm)
  CHECK(hello(0, device::kIdA4) == device::kOk && device::route_of(0) == 0);   // the A4's hello on the host link: its slot 0
  rytm35(1);
  CHECK(device::rytm_home() == 1 && device::rytm_route(1) == 1 && device::rytm_route(0) < 0);   // #36: the Rytm in slot 1
  CHECK(device::route_of(1) == 1 && held(1) == kRytmP());   // the relay's Rytm: her 35 finds her slot 1

  // ---- a stock Rytm in slot 1 (it says no hello and no 35), as the Pi sees it: its USB reserved slot 1 and the control
  // core took it before the Pi's MIDI scan made its USB MIDI link1 (set_midi_slot(1, 1) comes a pass or more later). Its
  // MIDI still reaches slot 1, so a 51 ROUTE from it is answered on link1 (the S8d route gate, the A4 first). Its replug too.
  fresh();
  CHECK(device::usb_attach(&device::kA4) == 0);
  device::set_midi_slot(0, 0);
  idle(1);
  CHECK(held(0) == &device::kA4 && device::route_of(0) == 0);
  CHECK(hello(0, device::kIdA4) == device::kOk && device::route_of(0) == 0);
  for (int replug = 0; replug < 2; ++replug) {
    CHECK(device::usb_attach(kRytmP()) == 1);
    idle(1);   // (its reservation taken: link1 not set yet)
    CHECK(held(1) == kRytmP() && device::route_of(1) < 0);
    device::set_midi_slot(1, 1);   // the Pi's next MIDI scan: link1 is part of slot 1's USB device
    idle(1);
    CHECK(device::route_of(1) == 1 && device::rytm_route(1) == 1 && device::route_of(0) == 0);
    CHECK(device::slot_of(1, nullptr, 0) == 1);   // its 51 ROUTE on link1: slot 1's
    printf("  stock Rytm in slot 1 (%s): its MIDI on link1 once the Pi says it is its own\n", replug ? "replugged" : "A4 first");
    device::usb_detach(1);
    device::set_midi_slot(1, -1);
    idle();
    CHECK(!held(1) && device::route_of(1) < 0 && held(0) == &device::kA4 && device::route_of(0) == 0);
  }
  // a transport already some other slot's route is not taken by a MIDI slot that disagrees (a box speaks on one transport)
  CHECK(device::usb_attach(kRytmP()) == 1);
  device::set_midi_slot(0, 1);   // (a disagreeing scan: transport 0 carries the A4's slot 0)
  idle(1);
  CHECK(device::route_of(0) == 0 && device::route_of(1) < 0);
  device::set_midi_slot(0, 0), device::set_midi_slot(1, 1);
  idle(1);
  CHECK(device::route_of(0) == 0 && device::route_of(1) == 1);

  // ---- a stock box (no hello) whose USB MIDI the Pi matches only after its stream took the slot: its transport routed then
  // (unit run CK2, T521: the A4 on link1 had no route, its clock dropped; #53, port step S7: midi_follow)
  fresh();
  CHECK(device::usb_attach(&device::kA4) == 0);
  idle(1);
  CHECK(held(0) == &device::kA4 && device::route_of(0) < 0 && device::route_of(1) < 0);   // (no MIDI matched yet)
  device::set_midi_slot(1, 0);
  device::step(true);
  CHECK(device::route_of(1) == 0 && device::g_links[0].out);   // link1 now carries slot 0
  device::step(true);
  CHECK(device::route_of(1) == 0 && device::route_of(0) < 0);   // nothing moves on later passes
  device::set_midi_slot(1, -1);
  printf("  a stock box's USB MIDI matched after its stream: its transport routed\n");

  // ---- the Rytm's USB first at boot: her presumed slot 0 confirmed (reserved, then taken), an A4's USB after her slot 1
  fresh();
  CHECK(device::usb_attach(kRytmP()) == 0);
  CHECK(device::usb_attach(&device::kA4) == 1);
  idle(1);
  CHECK(held(0) == kRytmP() && !device::g_links[0].presumed && held(1) == &device::kA4);

  // ---- slothold: a box that left keeps its slot a while; another box gets no slot meanwhile (kWait); its own comes back
  fresh();
  device::g_hold_ms = 5000;
  at_ms(10000);
  CHECK(hello(0, device::kIdA4) == device::kOk && hello(1, device::kIdDigitakt) == device::kOk);
  device::set_out(1, nullptr);   // the Digitakt's transport down: slot 1 left
  idle(1);
  CHECK(!held(1) && device::g_links[1].holding && device::g_links[1].was == &device::kDigitakt);
  device::set_out(1, out1);
  CHECK(device::usb_attach(kRytmP()) == -1);   // a Rytm's USB now: slot 1 kept for the Digitakt, none free
  CHECK(hello(1, device::kIdRytm) == device::kWait && !held(1));   // a Rytm's hello there: wait
  at_ms(13000);
  idle(1);
  CHECK(device::g_links[1].holding);
  CHECK(device::usb_attach(&device::kDigitakt) == 1);   // the Digitakt back within the hold: its own slot
  idle(1);
  CHECK(held(1) == &device::kDigitakt && !device::g_links[1].holding);
  device::usb_detach(1);   // gone again: kept 5 s, then free for any box
  idle(1);
  CHECK(!held(1) && device::g_links[1].holding);
  at_ms(19000);
  idle(1);
  CHECK(!device::g_links[1].holding && device::usb_attach(kRytmP()) == 1);
  device::g_hold_ms = 0;

  // ---- a box back while its slot is still leaving (parting) takes that slot again, not the lowest free one
  fresh();
  CHECK(hello(0, device::kIdA4) == device::kOk && hello(1, device::kIdDigitakt) == device::kOk);
  device::transport_gone(1);   // the Digitakt left: slot 1 parting until the next idle pass
  CHECK(device::g_links[1].parting && device::usb_attach(&device::kDigitakt) == 1);
  idle(1);
  CHECK(held(1) == &device::kDigitakt);

  host_fake_time(false, 0);
  device::g_slot_left = g_left_real;
  printf("test_attach_order: PASS\n");
  return 0;
}
