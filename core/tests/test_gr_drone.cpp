// core/tests/test_gr_drone.cpp - GRANULAR on the Pi's test drone (:drone=V, pi/engine/cores.cpp): the drone's notes go
// through the note adapter (core/notes.h), whose 0x04 carries the adapter's machine and P1..P16. GRANULAR's SRC is the
// report's P1 (srclib::code_of), set again by every report: gr=voice:V on a PLAITS adapter plays PLAITS's P1 40 = row
// A040 (an empty row: each trig counted, no note, no live source), gr=pick is undone by the next note, and notemach=V:gr
// plays H011. A live SRC (a row holding IN) needs the adapter's P1 on that row: notemach=V:gr with P1 (CC 16) set.
// Two boxes (gap 3): the same on slot 0 (transport 0) and slot 1 (transport 1), each box's IN only.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <unistd.h>

#include "check.h"
#include "device/a4.h"
#include "device/device.h"
#include "engine.h"
#include "granular/granular.h"
#include "host_link.h"
#include "notes.h"
#include "pool/pool.h"
#include "pool_util.h"
#include "voices.h"
#include "wg_util.h"

using namespace core;

static void out0(const uint8_t*, int) {}
static void out1(const uint8_t*, int) {}
static void send(int transport, const std::vector<uint8_t>& m) { engine_sysex_link(transport, m.data(), (int)m.size()); }
static void to0(const uint8_t* d, int n) { engine_sysex_link(0, d, n); }   // the drone's adapters (cores.cpp ToCore, ToCore1)
static void to1(const uint8_t* d, int n) { engine_sysex_link(1, d, n); }

static constexpr int kV = 2;   // box voice 2 on each box
static int16_t ring[kBlock * 4][kVoices];
static uint64_t mach[kMachines];

static void feed(int s, int n) {   // a 440 Hz sine on slot s's AUDIO IN (and MAIN)
  static uint64_t t[2];
  int32_t f[kBlock * 12];
  for (int i = 0; i < n; ++i) {
    const int32_t x = (int32_t)(0.25 * 2147483647.0 * std::sin(2 * M_PI * 440.0 * (double)t[s]++ / 20000.0));
    for (int c = 0; c < 12; ++c) f[i * 12 + c] = (c >= 10 || c < 2) ? x : 0;
  }
  if (gr::live_wanted(s)) gr::live_in(s, f, n, 12);   // as ob_usb.cpp's IN completion: only while wanted
}
static void blocks(int nb) {
  for (int b = 0; b < nb; ++b) {
    for (int i = 0; i < 50 && gr::step(); ++i) {}
    feed(0, kBlock), feed(1, kBlock);
    render_voices(ring, kBlock * 4, 0, 0, kVoices, mach);
  }
}
static void drone(NoteAdapter& a, int n) {   // cores.cpp Drone(): every 0.5 s note 48 + 2v off, then on
  for (int k = 0; k < n; ++k) {
    a.Channel(0x80 | kV, 48 + 2 * kV, 0);
    a.Channel(0x90 | kV, 48 + 2 * kV, 100);
    blocks(20);
  }
}
struct Snap { uint32_t trigs, notes, live; };
static Snap snap() { const gr::Stats& s = gr::stats(); return {s.trigs, s.notes, s.live_frames}; }
static void cmd(int slot, const char* c) {
  device::Scope in(device::g_links[slot]);
  char o[400];
  CHECK(gr::command(c, o, sizeof o));
  printf("    slot %d %s -> %s\n", slot, c, o);
}

int main() {
  if (kVoiceSlots < 2) {
    printf("test_gr_drone: PASS (an 8-voice engine: one slot, nothing to test)\n");
    return 0;
  }
  char tmpl[] = "/tmp/core-grdrone-XXXXXX";
  CHECK(mkdtemp(tmpl));
  host_set_card(tmpl);
  Fs fs;
  CHECK(fs.begin() && fs.mkdir("/Samples"));
  hooks.to_rytm = out0;
  card_ok = cards.begin(log, shared, sizeof shared);
  CHECK(card_ok);
  host_fake_time(true, 1000000);
  voices_init();
  device::set_out(1, out1);
  device::rytm_on_usb(true);
  const uint8_t hello[] = {0xf0, 0x7d, 0x52, 0x54, device::kCmdHello, 1, (uint8_t)(device::kIdA4 >> 7),
                           (uint8_t)(device::kIdA4 & 0x7f), 1, 0xf7};
  send(1, std::vector<uint8_t>(hello, hello + sizeof hello));
  for (int k = 0; k < 20; ++k) device::step();
  CHECK(device::g_links[1].box == &device::kA4 && device::held(0) && device::held(1));
  srclib::begin(true);
  pools::begin(true);
  gr::begin(true);
  pu::steps();
  // each box's SAMPLES pool: A010 = IN (as the run set it)
  for (int s = 0; s < 2; ++s) {
    device::Scope in(device::g_links[s]);
    CHECK(pu::put(pools::kSamples, "A010", "@IN") == pools::kOk);
  }
  for (int i = 0; i < 4000 && gr::step(); ++i) {}

  NoteAdapter ad[2] = {NoteAdapter(to0), NoteAdapter(to1)};
  const int vi[2] = {kV, kBoxVoices + kV};

  // 1. the G3L1 setup: gr=voice:2 on each box, the drone on the adapter's default PLAITS
  printf("  1. gr=voice:2, drone on the adapter's PLAITS (P1 40 = A040)\n");
  for (int s = 0; s < 2; ++s) cmd(s, "gr=voice:2");
  Snap a = snap();
  drone(ad[0], 4), drone(ad[1], 4);
  Snap b = snap();
  printf("    trigs +%u, notes +%u, live frames +%u, SRC entries %d / %d, live wanted %d / %d\n", b.trigs - a.trigs,
         b.notes - a.notes, b.live - a.live, gr::voice_entry(vi[0]), gr::voice_entry(vi[1]), gr::live_wanted(0), gr::live_wanted(1));
  CHECK(v[vi[0]].gr && v[vi[1]].gr);
  CHECK(b.trigs - a.trigs == 8 && b.notes == a.notes && b.live == a.live);   // G3L1's stats: trigs climb, 0 notes, 0 live frames
  CHECK(!gr::live_wanted(0) && !gr::live_wanted(1));

  // 2. gr=pick:2:A010 by command: live at once, undone by the drone's next note
  printf("  2. gr=pick:2:A010, then the drone\n");
  for (int s = 0; s < 2; ++s) cmd(s, "gr=pick:2:A010");
  const bool picked = gr::live_wanted(0) && gr::live_wanted(1);
  drone(ad[0], 1), drone(ad[1], 1);   // (the pick's audition may start a note of its own)
  a = snap();
  drone(ad[0], 2), drone(ad[1], 2);
  b = snap();
  printf("    live wanted right after the pick %d, after the drone %d / %d; the drone's next notes +%u\n", picked, gr::live_wanted(0),
         gr::live_wanted(1), b.notes - a.notes);
  CHECK(picked && !gr::live_wanted(0) && !gr::live_wanted(1) && b.notes == a.notes);

  // 3. the setup that works: notemach=2:gr (GRANULAR's own report), P1 (CC 16) = 10: SRC A010 = IN on each box
  printf("  3. notemach=2:gr, CC 16 = 10 (P1: A010), the drone\n");
  for (int s = 0; s < 2; ++s) {
    CHECK(ad[s].SetMachine(kV, "gr"));
    ad[s].Channel(0xB0 | kV, 16, 10);
  }
  a = snap();
  const uint32_t r0 = gr::ring_written(vi[0]), r1 = gr::ring_written(vi[1]);
  drone(ad[0], 4), drone(ad[1], 4);
  b = snap();
  float e[2] = {0, 0};
  for (uint32_t k = 1; k < 2000; ++k) e[0] += std::fabs(gr::ring_at(vi[0], gr::ring_written(vi[0]) - k)), e[1] += std::fabs(gr::ring_at(vi[1], gr::ring_written(vi[1]) - k));
  printf("    trigs +%u, notes +%u, live frames +%u, rings took %u / %u frames (mean |x| %.3f / %.3f)\n", b.trigs - a.trigs,
         b.notes - a.notes, b.live - a.live, gr::ring_written(vi[0]) - r0, gr::ring_written(vi[1]) - r1, e[0] / 2000, e[1] / 2000);
  CHECK(gr::live_wanted(0) && gr::live_wanted(1));
  CHECK(b.notes - a.notes >= 8 && b.live > a.live);   // (one more: the SRC change's audition)
  CHECK(e[0] / 2000 > 0.05 && e[1] / 2000 > 0.05);

  for (int s = 0; s < 2; ++s) cmd(s, "gr=voice:2:off");
  system((std::string("rm -rf '") + tmpl + "'").c_str());
  printf("test_gr_drone: PASS (the drone's GRANULAR SRC is the adapter's P1: PLAITS's A040 gives trigs and no notes; "
         "notemach=V:gr with P1 on the IN row grains each box's own IN)\n");
  return 0;
}
