// core/tests/test_store_boxes.cpp - 51 STORE and the Pi-side locks per box (port step S8a, Q1a decided 2026-11-28): a Rytm
// on the host link (slot 0) and an A4 on the second box's USB MIDI (slot 1), each with its own companion. Each box's HELLO
// opens its own project; its records land in its own folder (/.rytm/store, /.a4/store) and are read back only by it, the
// answers on its own transport; each box's project name is its own; each box's lock sets play on its own step clock into
// its own processor slots; one box's HELLO forgets its own sets only; a box leaving its slot closes its store and forgets
// its sets and name, the other box's stay. Then two Rytms (same type twice, S6): each one's records in its UID folder, even
// with one project ID on both.
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>   // mkdtemp, access
#include <vector>

#include "check.h"
#include "clock/clock.h"
#include "device/a4.h"
#include "device/device.h"
#include "generic/generic.h"
#include "hooks.h"
#include "kv/kv.h"
#include "kv/link.h"
#include "locks/locks.h"
#include "platform.h"
#include "proc/proc.h"

namespace core { void host_fake_time(bool on, uint64_t us); }
using namespace core;

static std::vector<std::vector<uint8_t>> g_out0, g_out1;   // what goes back on the host link / the second box's MIDI
static void out0(const uint8_t* m, int n) { g_out0.emplace_back(m, m + n); }
static void out1(const uint8_t* m, int n) { g_out1.emplace_back(m, m + n); }
static uint64_t g_us = 1000000;
static void run(uint32_t ms) {
  for (uint32_t i = 0; i < ms; i += 10) g_us += 10000, host_fake_time(true, g_us), gen::tick((uint32_t)(g_us / 1000)), gen::idle_save();
}
static void drain() { for (int i = 0; i < 64 && kv::link::host_step(8); ++i) {} }
static void in(int t, std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  gen::sysex_link(t, m.data(), (int)m.size());
  drain();
}
static std::vector<uint8_t> hello_a4() {
  return {device::kCmdHello, 1, (uint8_t)(device::kIdA4 >> 7), (uint8_t)(device::kIdA4 & 0x7F), device::kProto, 'A', '4'};
}
static std::vector<uint8_t> kv_hello(uint32_t p) {
  return {0x51, 1, kv::kOpHello, (uint8_t)(p >> 28 & 0x0F), (uint8_t)(p >> 21 & 0x7F), (uint8_t)(p >> 14 & 0x7F),
          (uint8_t)(p >> 7 & 0x7F), (uint8_t)(p & 0x7F)};
}
static std::vector<uint8_t> kv_name(uint32_t p, const char* nm) {
  std::vector<uint8_t> b = kv_hello(p);
  b[2] = kv::kOpName;
  b.push_back((uint8_t)strlen(nm));
  for (const char* c = nm; *c; ++c) b.push_back((uint8_t)*c);
  return b;
}
static std::vector<uint8_t> kv_write(uint8_t seq, uint8_t scope, std::vector<uint8_t> data) {
  uint8_t p[32];
  int pn = kv::pack7(data.data(), (int)data.size(), p);
  std::vector<uint8_t> w = {0x51, 1, kv::kOpWrite, seq, scope, 0, (uint8_t)data.size(), 0, 0};
  w.insert(w.end(), p, p + pn);
  return w;
}
static std::vector<uint8_t> kv_read(uint8_t seq, uint8_t scope, uint16_t h) {
  return {0x51, 1, kv::kOpRead, seq, scope, (uint8_t)(h >> 14), (uint8_t)(h >> 7 & 0x7F), (uint8_t)(h & 0x7F)};
}
// the one 51 message of op on that list (cleared), empty if none or more than one
static std::vector<uint8_t> take(std::vector<std::vector<uint8_t>>& out, uint8_t op) {
  std::vector<uint8_t> a;
  int k = 0;
  for (auto& m : out) if (m.size() > 7 && m[4] == 0x51 && m[6] == op) a = m, ++k;
  out.clear();
  return k == 1 ? a : std::vector<uint8_t>{};
}
static std::vector<uint8_t> data_of(const std::vector<uint8_t>& d) {   // a 41 DATA's record bytes
  uint8_t back[64];
  int n = d.size() > 17 ? kv::unpack7(&d[16], (int)d.size() - 17, back) : -1;
  return n > 0 ? std::vector<uint8_t>(back, back + n) : std::vector<uint8_t>{};
}
static bool there(const std::string& card, const char* path) { return access((card + path).c_str(), F_OK) == 0; }
// a 2C tick: track, step, the trig flag set (5-byte tick)
static std::vector<uint8_t> tick(uint8_t blk, uint8_t track, uint8_t step) { return {0x2C, 1, 0, 0, 1, blk, 1, track, step, 16, 2, 1}; }

struct Probe : proc::Proc {
  int v[proc::kParams];
  Probe() { for (int& x : v) x = -1; }
  void process(const proc::Block&) override {}
  void set_param(int p, int value) override { v[p] = value; }
  const char* name() const override { return "PROBE"; }
};
static void render() {   // one block for each box: queued params land
  static float buf[proc::kChannels][32];
  proc::Block b;
  for (int c = 0; c < proc::kChannels; ++c) { b.in[c] = buf[c]; b.out[c] = buf[c]; }
  b.frames = 32;
  proc::process(0, b);
  proc::process(1, b);
}

static void rytm_and_a4() {
  char tmpl[] = "/tmp/core-storeboxes-XXXXXX";
  CHECK(mkdtemp(tmpl));
  const std::string card = tmpl;
  host_set_card(tmpl);
  mkdir((card + "/.rytm").c_str(), 0755);
  hooks.to_rytm = out0;
  CHECK(gen::begin());
  CHECK(kv::link::attach_generic());
  device::g_hold_ms = 0;
  run(10);
  device::rytm_on_usb(true);
  in(0, {0x35, 1, 0, 100, 3});
  device::set_out(1, out1);
  in(1, hello_a4());
  CHECK(device::g_links[1].box == &device::kA4 && device::g_base == &device::g_links[0]);
  run(200);
  g_out0.clear(), g_out1.clear();

  // ---- each box's HELLO opens its own project, answered on its own transport
  in(0, kv_hello(0x101));
  CHECK(!take(g_out0, kv::kOpHelloAck).empty() && g_out1.empty());
  in(1, kv_hello(0x2A));
  CHECK(!take(g_out1, kv::kOpHelloAck).empty() && g_out0.empty());
  CHECK(kv::link::store_stats(0).project == 0x101 && kv::link::store_stats(1).project == 0x2A);
  CHECK(kv::link::store_stats().project == 0x101);   // (box-less: the base box's)

  // ---- a record each: each in its own folder, the first handle of each project 1
  in(0, kv_write(1, 3, {'R', 'Y', 'T'}));
  std::vector<uint8_t> w = take(g_out0, kv::kOpWritten);
  CHECK(!w.empty() && w[11] == 1 && g_out1.empty());
  in(1, kv_write(2, 3, {'A', '4', '!', 0xF0}));
  w = take(g_out1, kv::kOpWritten);
  CHECK(!w.empty() && w[11] == 1 && g_out0.empty());
  CHECK(there(card, "/.rytm/store/00000101/3-0001.bin") && there(card, "/.a4/store/0000002a/3-0001.bin"));
  CHECK(!there(card, "/.rytm/store/0000002a") && !there(card, "/.a4/store/00000101"));
  CHECK(kv::link::store_stats(0).records == 1 && kv::link::store_stats(1).records == 1);
  CHECK(kv::link::store_stats(0).writes == 1 && kv::link::store_stats(1).writes == 1);
  // read back: the same scope and handle, each box its own bytes, on its own transport
  in(1, kv_read(3, 3, 1));
  CHECK(data_of(take(g_out1, kv::kOpData)) == (std::vector<uint8_t>{'A', '4', '!', 0xF0}) && g_out0.empty());
  in(0, kv_read(4, 3, 1));
  CHECK(data_of(take(g_out0, kv::kOpData)) == (std::vector<uint8_t>{'R', 'Y', 'T'}) && g_out1.empty());
  printf("  records: the Rytm's in /.rytm/store/00000101, the A4's in /.a4/store/0000002a, each read back by its own box\n");

  // ---- each box's project name
  in(0, kv_name(0x101, "BEATS"));
  in(1, kv_name(0x2A, "PADS"));
  uint32_t p0 = 0, p1 = 0;
  CHECK(!strcmp(kv::link::project_name(0, &p0), "BEATS") && p0 == 0x101);
  CHECK(!strcmp(kv::link::project_name(1, &p1), "PADS") && p1 == 0x2A);
  CHECK(!strcmp(kv::link::project_name(), "BEATS"));

  // ---- lock sets per box: set 0 on track 1 into each box's processor slot 0, param 0; base 10 (Rytm) / 20 (A4), a
  // lock on step 2 of 77 / 88
  Probe pr0, pr1;
  CHECK(proc::register_slot(0, 0, &pr0) && proc::register_slot(1, 0, &pr1));
  in(0, {0x51, 1, locks::kSet, 0, 1, 0, 0, 1});
  in(0, {0x51, 1, locks::kBase, 0, 0, 1, 0, 10});
  in(0, {0x51, 1, locks::kLock, 0, 2, 0, 0, 77});
  in(1, {0x51, 1, locks::kSet, 0, 1, 0, 0, 1});
  in(1, {0x51, 1, locks::kBase, 0, 0, 1, 0, 20});
  in(1, {0x51, 1, locks::kLock, 0, 2, 0, 0, 88});
  render();
  CHECK(pr0.v[0] == 10 && pr1.v[0] == 20);
  CHECK(locks::declared(0, 0) && locks::declared(1, 0) && locks::lock_at(0, 0, 2, 0) == 77 && locks::lock_at(1, 0, 2, 0) == 88);
  CHECK(locks::stats(0).ops == 3 && locks::stats(1).ops == 3 && gen::stats().other_slot == 0);
  // the A4's clock reaches step 2: only its locks play
  in(1, tick(1, 1, 2));
  render();
  CHECK(pr1.v[0] == 88 && pr0.v[0] == 10);
  // the Rytm's clock reaches step 2: its own lock; the A4's step 3 (a trig, no lock) back to its own base
  in(0, tick(1, 1, 2));
  in(1, tick(2, 1, 3));
  render();
  CHECK(pr0.v[0] == 77 && pr1.v[0] == 20);
  printf("  locks: each box's set on its own clock into its own processor slot\n");

  // ---- the A4's companion says HELLO again: its sets go, the Rytm's stay; its store reopens its project
  in(1, kv_hello(0x2A));
  CHECK(!take(g_out1, kv::kOpHelloAck).empty());
  CHECK(!locks::declared(1, 0) && locks::declared(0, 0) && kv::link::store_stats(1).records == 1);
  // the Rytm's HELLO: its own sets only
  in(1, {0x51, 1, locks::kSet, 0, 1, 0, 0, 1});
  in(0, kv_hello(0x101));
  CHECK(!locks::declared(0, 0) && locks::declared(1, 0));
  g_out0.clear(), g_out1.clear();

  // ---- the A4 leaves its slot: its store closes, its sets and name go; the Rytm's stay
  in(0, {0x51, 1, locks::kSet, 0, 1, 0, 0, 1});
  device::set_out(1, nullptr);   // (its USB MIDI gone: transport 1 down, slot 1 released)
  run(200);
  CHECK(!device::held(1));
  drain();
  CHECK(kv::link::store_stats(1).project == 0 && kv::link::store_stats(0).project == 0x101);
  CHECK(!locks::declared(1, 0) && locks::declared(0, 0));
  CHECK(!kv::link::project_name(1)[0] && !strcmp(kv::link::project_name(0), "BEATS"));
  CHECK(there(card, "/.a4/store/0000002a/3-0001.bin"));   // (its records stay on the card for its next session)
  // back: its HELLO opens the same project in its folder, its record there
  device::set_out(1, out1);
  in(1, hello_a4());
  run(200);
  g_out1.clear();
  in(1, kv_hello(0x2A));
  CHECK(!take(g_out1, kv::kOpHelloAck).empty() && kv::link::store_stats(1).records == 1);
  in(1, kv_read(5, 3, 1));
  CHECK(data_of(take(g_out1, kv::kOpData)) == (std::vector<uint8_t>{'A', '4', '!', 0xF0}));
  printf("  the A4 left: its store closed, its sets and name gone, the Rytm's kept; back, its records found\n");
  proc::clear_slot(0, 0), proc::clear_slot(1, 0);
  render();
}

// ---- two Rytms (same type twice, S6): each one's records in its own UID folder, read back by it alone
static void two_rytms() {
  char tmpl[] = "/tmp/core-storerytms-XXXXXX";
  CHECK(mkdtemp(tmpl));
  const std::string card = tmpl;
  host_set_card(tmpl);
  device::reset();
  mkdir((card + "/.rytm").c_str(), 0755);
  g_out0.clear(), g_out1.clear();
  CHECK(gen::begin());
  device::set_out(1, out1);
  constexpr uint32_t kA = 0x1234abcd, kB = 0x9f003fa2;
  CHECK(device::usb_attach(&device::rytm(), kA) == 0);
  device::step(true);
  CHECK(device::usb_attach(&device::rytm(), kB) == 1);
  device::step(true);
  device::set_midi_slot(0, 0), device::set_midi_slot(1, 1);
  device::step(true);
  in(0, {0x35, 1, 0, 100, 3});
  in(1, {0x35, 1, 0, 100, 3});
  CHECK(device::route_of(0) == 0 && device::route_of(1) == 1 && device::rytm_at(0) && device::rytm_at(1));
  run(200);
  g_out0.clear(), g_out1.clear();
  // the same project ID on both (two copies of one project): still two stores, one in each Rytm's folder
  in(0, kv_hello(0x77));
  in(1, kv_hello(0x77));
  CHECK(!take(g_out0, kv::kOpHelloAck).empty() && !take(g_out1, kv::kOpHelloAck).empty());
  in(0, kv_write(1, 2, {'A'}));
  in(1, kv_write(1, 2, {'B', 'B'}));
  CHECK(!take(g_out0, kv::kOpWritten).empty() && !take(g_out1, kv::kOpWritten).empty());
  CHECK(there(card, "/.rytm/1234abcd/store/00000077/2-0001.bin") && there(card, "/.rytm/9f003fa2/store/00000077/2-0001.bin"));
  CHECK(!there(card, "/.rytm/store"));
  in(1, kv_read(2, 2, 1));
  CHECK(data_of(take(g_out1, kv::kOpData)) == (std::vector<uint8_t>{'B', 'B'}) && g_out0.empty());
  in(0, kv_read(3, 2, 1));
  CHECK(data_of(take(g_out0, kv::kOpData)) == (std::vector<uint8_t>{'A'}) && g_out1.empty());
  // each Rytm's lock sets its own
  in(1, {0x51, 1, locks::kSet, 3, 1, 0, 0, 1});
  CHECK(locks::declared(1, 3) && !locks::declared(0, 3));
  printf("  two Rytms: records in /.rytm/1234abcd and /.rytm/9f003fa2, each read back by its own box\n");
}

int main() {
  host_fake_time(true, g_us);
  rytm_and_a4();
  two_rytms();
  printf("test_store_boxes: PASS\n");
  return 0;
}
