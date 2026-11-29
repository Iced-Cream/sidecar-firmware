// core/tests/test_slots_symmetric.cpp - slot symmetry (S8 of the generic two-box port: any slot 0 / slot 1 asymmetry is a
// bug), through core/generic as two boxes' messages arrive: the Rytm on the host link (slot 0, the base slot), an A4 on
// the second box's link (slot 1). The services that were the base box's alone before S8 (BULK, shipped code, bundles,
// card browse) answer the box that asked, on its own link, with the owner as the box sent it; a box's HELLO ends only its
// own transfer; the other slot's box's 35 resets its own slot's clock and leaves the base box's alone (the A4 says it with 36, which core/device translates to 35).
#include <cstring>
#include <string>
#include <vector>

#include "bulk/bulk.h"
#include "check.h"
#include "clock/clock.h"
#include "code/code.h"
#include "device/a4.h"
#include "device/device.h"
#include "generic/generic.h"
#include "hooks.h"
#include "kv/kv.h"
#include "kv/link.h"
#include "platform.h"

namespace core { void host_fake_time(bool on, uint64_t us); }
using namespace core;
using Msgs = std::vector<std::vector<uint8_t>>;

static Msgs g_out0, g_out1;
static void out0(const uint8_t* m, int n) { g_out0.emplace_back(m, m + n); }
static void out1(const uint8_t* m, int n) { g_out1.emplace_back(m, m + n); }
static uint64_t g_us = 1000000;
static void drain() { for (int i = 0; i < 64 && kv::link::host_step(8); ++i) {} }
static void run(uint32_t ms) {
  for (uint32_t i = 0; i < ms; i += 10) g_us += 10000, host_fake_time(true, g_us), gen::tick((uint32_t)(g_us / 1000)), gen::idle_save();
  drain();
}
static void in(int t, std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  gen::sysex_link(t, m.data(), (int)m.size());
  drain();
}
static void clear() { g_out0.clear(), g_out1.clear(); }
// 51 answers with this op on a link
static int ops(const Msgs& o, uint8_t op) {
  int k = 0;
  for (auto& m : o) k += m.size() > 8 && m[4] == 0x51 && m[6] == op;
  return k;
}
static const std::vector<uint8_t>* last_op(const Msgs& o, uint8_t op) {
  for (auto it = o.rbegin(); it != o.rend(); ++it)
    if (it->size() > 8 && (*it)[4] == 0x51 && (*it)[6] == op) return &*it;
  return nullptr;
}
static int cmds(const Msgs& o, uint8_t cmd) {
  int k = 0;
  for (auto& m : o) k += m.size() > 4 && m[4] == cmd;
  return k;
}
static void p32(std::vector<uint8_t>& b, uint32_t v) {
  b.push_back((uint8_t)(v >> 28 & 0x0F)), b.push_back((uint8_t)(v >> 21 & 0x7F)), b.push_back((uint8_t)(v >> 14 & 0x7F));
  b.push_back((uint8_t)(v >> 7 & 0x7F)), b.push_back((uint8_t)(v & 0x7F));
}
static std::vector<uint8_t> bulk_open(int seq, int owner, uint32_t size, const char* name) {
  std::vector<uint8_t> b = {0x51, 1, bulk::kOpen, (uint8_t)seq, (uint8_t)owner, bulk::kUp, 0};
  p32(b, size);
  for (int i = 0; i < 8; ++i) b.push_back(i < (int)strlen(name) ? (uint8_t)name[i] : 0);
  return b;
}
static std::vector<uint8_t> kv_hello(uint32_t p) {
  return {0x51, 1, kv::kOpHello, (uint8_t)(p >> 28 & 0x0F), (uint8_t)(p >> 21 & 0x7F), (uint8_t)(p >> 14 & 0x7F),
          (uint8_t)(p >> 7 & 0x7F), (uint8_t)(p & 0x7F)};
}
static int up(int, const char*, const uint8_t*, uint32_t) { return 0; }

int main() {
  char tmpl[] = "/tmp/core-slots-sym-XXXXXX";
  CHECK(mkdtemp(tmpl));
  host_set_card(tmpl);
  host_fake_time(true, g_us);
  hooks.to_rytm = out0;
  CHECK(gen::begin());
  CHECK(kv::link::attach_generic());
  device::set_out(1, out1);
  device::rytm_on_usb(true);   // slot 0 the base slot
  static uint8_t buf[4096];
  CHECK(bulk::begin(buf, sizeof buf) && bulk::set_kind(0, bulk::Kind{4000, up, nullptr, false}));

  in(0, {0x35, 1, 0, 100, 1});
  in(1, {device::kCmdHello, 1, (uint8_t)(device::kIdA4 >> 7), (uint8_t)(device::kIdA4 & 0x7F), device::kProto, 'A', '4'});
  CHECK(device::g_links[1].box == &device::kA4 && device::g_base == &device::g_links[0]);
  in(0, kv_hello(0x101));
  in(1, kv_hello(0x202));
  run(300);

  // ---- BULK from the A4 (slot 1): its 6C on its own link, the owner as it sent it
  clear();
  in(1, bulk_open(5, 3, 300, "A4UP"));
  run(50);
  const std::vector<uint8_t>* w = last_op(g_out1, bulk::kWant);
  CHECK(w && (*w)[7] == 5 && (*w)[8] == 3);
  CHECK(ops(g_out0, bulk::kWant) == 0 && bulk::stats().on);
  // the Rytm's HELLO leaves the A4's transfer on; the Rytm's own OPEN is refused busy on the Rytm's link
  clear();
  in(0, kv_hello(0x101));
  run(50);
  CHECK(bulk::stats().on);
  in(0, bulk_open(6, 3, 300, "RYUP"));
  run(50);
  const std::vector<uint8_t>* r = last_op(g_out0, bulk::kRefused);
  CHECK(r && (*r)[7] == 6 && (*r)[8] == 3 && ops(g_out1, bulk::kRefused) == 0);
  // the A4's own HELLO ends it
  in(1, kv_hello(0x202));
  run(50);
  CHECK(!bulk::stats().on);
  // and now the Rytm's OPEN is taken, answered on the Rytm's link
  clear();
  in(0, bulk_open(7, 4, 300, "RYUP"));
  run(50);
  w = last_op(g_out0, bulk::kWant);
  CHECK(w && (*w)[7] == 7 && (*w)[8] == 4 && ops(g_out1, bulk::kWant) == 0);
  in(1, kv_hello(0x202));   // the A4's HELLO leaves the Rytm's on
  run(50);
  CHECK(bulk::stats().on);
  in(0, kv_hello(0x101));
  run(50);
  CHECK(!bulk::stats().on);

  // ---- shipped code: a malformed OFFER from the A4 refused on its link (75), the owner 7 bits as it sent it
  clear();
  in(1, {0x51, 1, code::kOffer, 9, 0x45, 1, 2, 3});
  run(50);
  r = last_op(g_out1, code::kRefused);
  CHECK(r && (*r)[7] == 9 && (*r)[8] == 0x45 && ops(g_out0, code::kRefused) == 0);
  clear();
  in(0, {0x51, 1, code::kOffer, 10, 0x45, 1, 2, 3});
  run(50);
  r = last_op(g_out0, code::kRefused);
  CHECK(r && (*r)[7] == 10 && (*r)[8] == 0x45 && ops(g_out1, code::kRefused) == 0);

  // ---- card browse from the A4: its listing (0E) on its own link
  clear();
  in(1, {0x0D, 0, 0});
  run(200);
  CHECK(cmds(g_out1, 0x0E) >= 1 && cmds(g_out0, 0x0E) == 0);
  clear();
  in(0, {0x0D, 0, 0});
  run(200);
  CHECK(cmds(g_out0, 0x0E) >= 1 && cmds(g_out1, 0x0E) == 0);
  CHECK(gen::stats().other_slot == 0);

  // ---- the A4's 35 (its 36) resets its own slot's clock, the Rytm's is left alone
  clock::slot(0).realtime(0xFA, 0, (uint32_t)g_us);
  clock::slot(1).realtime(0xFA, 0, (uint32_t)g_us);
  CHECK(clock::slot(0).play_state() == clock::kPlay && clock::slot(1).play_state() == clock::kPlay);
  run(200);   // past the hello's rate limit
  in(1, {0x36, 1, 0, 100, 1});   // (the A4's screen hello: 36, its 35 as core/device translates it)
  CHECK(clock::slot(1).play_state() != clock::kPlay && clock::slot(0).play_state() == clock::kPlay);
  run(200);
  in(0, {0x35, 1, 0, 100, 1});
  CHECK(clock::slot(0).play_state() != clock::kPlay);

  printf("test_slots_symmetric: PASS\n");
  return 0;
}
