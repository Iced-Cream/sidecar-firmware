// core/tests/test_screen_slots.cpp - one screen a slot (S8h, design section 6) and the status reply per box, through core/generic
// as two boxes' messages arrive: the Rytm on the host link (slot 0, the base slot), an A4 on the second box's link (slot 1).
// Each box its own registered clients and 58 list, its own top client, frames and keys on its own link only, both pages open
// at once; the clients' callbacks in their slot's Scope; a Pi-wide popup (over) on both boxes, a box's own popup on its box
// only; a box leaving closes its clients and leaves the other box's open; the status reply's head (slot, link, type, UID)
// and the other box's items (link, type, UID tail, playing) for each box, the base box's store items for the base box only,
// the platform's link kind.
#include <cstring>
#include <vector>

#include "check.h"
#include "device/a4.h"
#include "device/device.h"
#include "generic/generic.h"
#include "hooks.h"
#include "kv/link.h"
#include "pistatus/pistatus.h"
#include "platform.h"
#include "screen/screen.h"

namespace core { void host_fake_time(bool on, uint64_t us); }
using namespace core;
using Msgs = std::vector<std::vector<uint8_t>>;

static Msgs g_out0, g_out1;   // what goes back on the host link / the second box's link
static void out0(const uint8_t* m, int n) { g_out0.emplace_back(m, m + n); }
static void out1(const uint8_t* m, int n) { g_out1.emplace_back(m, m + n); }
static int sent(const Msgs& o, uint8_t cmd) {
  int k = 0;
  for (auto& m : o) k += m.size() > 4 && m[4] == cmd;
  return k;
}
static const std::vector<uint8_t>* last_op(const Msgs& o, uint8_t op) {
  for (auto it = o.rbegin(); it != o.rend(); ++it)
    if (it->size() > 6 && (*it)[4] == 0x51 && (*it)[6] == op) return &*it;
  return nullptr;
}
static std::vector<uint8_t> sc(std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  return m;
}
static void send(int t, std::vector<uint8_t> body) {
  std::vector<uint8_t> m = sc(body);
  gen::sysex_link(t, m.data(), (int)m.size());
}
static void op(int t, std::vector<uint8_t> body) {
  body.insert(body.begin(), {0x51, 1});
  send(t, body);
}
static uint64_t g_us = 1000000;
static void run(uint32_t ms) {
  for (uint32_t t = 0; t < ms; t += 5) g_us += 5000, host_fake_time(true, g_us), gen::tick((uint32_t)(g_us / 1000));
}
static void clear() { g_out0.clear(), g_out1.clear(); }

struct C {
  int opens = 0, closes = 0, keys = 0, draws = 0, slot = -1;
  bool open = false;
};
static C ca, cb;
static void a_draw(ui::Canvas& c, uint32_t) { ++ca.draws, ca.slot = device::cur().index; c.put_text(0, ui::kRSmall, 2, 1, "A"); }
static void b_draw(ui::Canvas& c, uint32_t) { ++cb.draws, cb.slot = device::cur().index; c.put_text(0, ui::kRSmall, 2, 1, "B"); }
static void a_key(int, bool d) { ca.keys += d; }
static void b_key(int, bool d) { cb.keys += d; }
static void a_open(bool on, int) { ca.opens += on, ca.closes += !on, ca.open = on; }
static void b_open(bool on, int) { cb.opens += on, cb.closes += !on, cb.open = on; }
static const screen::Client kA = {"menu", a_draw, a_key, nullptr, a_open, nullptr, nullptr};
static const screen::Client kB = {"scopes", b_draw, b_key, nullptr, b_open, nullptr, nullptr};

// the joined TLV of every 5C part with this seq on a link
static std::vector<uint8_t> status_of(const Msgs& o, uint8_t seq) {
  std::vector<uint8_t> tlv;
  for (auto& m : o)
    if (m.size() > 10 && m[4] == 0x51 && m[6] == 0x5C && m[7] == seq) tlv.insert(tlv.end(), m.begin() + 10, m.end() - 1);
  return tlv;
}
static int find_tag(const std::vector<uint8_t>& t, uint8_t tag) {
  for (size_t i = 0; i + 1 < t.size(); i += 2 + t[i + 1]) if (t[i] == tag) return (int)i;
  return -1;
}
static int num(const std::vector<uint8_t>& t, uint8_t tag) {   // a one-group number, -1 none
  int i = find_tag(t, tag);
  return i < 0 || t[i + 1] != 1 ? -1 : t[i + 2];
}
static bool text(const std::vector<uint8_t>& t, uint8_t tag, const char* s) {
  int i = find_tag(t, tag);
  return i >= 0 && t[i + 1] == strlen(s) && !memcmp(&t[i + 2], s, strlen(s));
}
static int link_kind(int s) { return s == 1 ? pistatus::kLinkRelay : pistatus::kLinkUsbc; }

int main() {
  char tmpl[] = "/tmp/core-screen-slots-XXXXXX";
  CHECK(mkdtemp(tmpl));
  host_set_card(tmpl);
  host_fake_time(true, g_us);
  hooks.to_rytm = out0;
  CHECK(gen::begin());
  CHECK(kv::link::attach_generic() && screen::attach() && pistatus::attach());
  device::set_out(1, out1);
  device::rytm_on_usb(true);   // the Rytm streams on USB: slot 0 is the base slot

  // ---- each box its own clients: menu for the Rytm (slot 0), scopes for the A4 (slot 1), each id 0 on its box
  CHECK(screen::register_client_at(0, &kA) == 0 && screen::register_client_at(1, &kB) == 0);
  CHECK(screen::register_client_at(2, &kA) == -1);

  // the Rytm says hello with the stack, the A4 its device hello and its screen's (36, caps 1 | stack)
  send(0, {0x35, 1, 0, 100, 1 | screen::kCapsStack});
  send(1, {device::kCmdHello, 1, (uint8_t)(device::kIdA4 >> 7), (uint8_t)(device::kIdA4 & 0x7F), device::kProto, 'A', '4'});
  CHECK(device::g_links[1].box == &device::kA4 && !device::g_links[0].box && device::g_base == &device::g_links[0]);
  clear();
  send(1, {0x36, 1, 0, 100, 1 | screen::kCapsStack});
  // its list went to the A4 alone, naming its own client only
  const std::vector<uint8_t>* l = last_op(g_out1, 0x58);
  CHECK(l && (*l)[7] == screen::kNone && (*l)[8] == 1 && (*l)[9] == 0 && !memcmp(&(*l)[10], "SCOPES  ", 8));
  CHECK(!last_op(g_out0, 0x58) && gen::stats().other_slot == 0);
  { device::Scope s1(device::g_links[1]); CHECK(screen::stack() && screen::top() == screen::kNone); }
  CHECK(screen::stack());   // (outside any Scope: the base box's, the Rytm's)
  run(4000);   // both splashes over

  // ---- the A4 puts scopes on top: frames on its link only, the Rytm's screen untouched
  clear();
  op(1, {0x19, 0});
  run(100);
  CHECK(cb.open && cb.opens == 1 && cb.draws > 0 && cb.slot == 1 && !ca.open);
  CHECK(sent(g_out1, 0x39) >= 1 && sent(g_out1, 0x37) == 1 && sent(g_out0, 0x39) == 0 && sent(g_out0, 0x37) == 0);
  CHECK(screen::top() == screen::kNone && !screen::open());   // the Rytm's
  { device::Scope s1(device::g_links[1]); CHECK(screen::top() == 0 && screen::open() && screen::client() == &kB); }

  // the Rytm puts menu on top: both pages open at once, each drawn on its own box
  clear();
  op(0, {0x19, 0});
  run(100);
  CHECK(ca.open && ca.slot == 0 && cb.open && sent(g_out0, 0x39) >= 1);
  CHECK(screen::client() == &kA);
  // keys: each box's to its own top client
  send(1, {0x31, 1, 0, 0x44, 1});
  CHECK(cb.keys == 1 && ca.keys == 0);
  send(0, {0x31, 1, 0, 0x44, 1});
  CHECK(ca.keys == 1 && cb.keys == 1);
  // the keepalives run on each link
  clear();
  run(600);
  CHECK(sent(g_out0, 0x3C) >= 1 && sent(g_out1, 0x3C) >= 1);

  // ---- popups: a box's own (outside a Scope: the base box's) refused while its page is open; the pairing code (over) on both
  clear();
  CHECK(!screen::popup("HELLO"));
  CHECK(screen::popup("SIDECAR PAIR CODE", "123 456", 2000, true));
  run(100);
  CHECK(sent(g_out0, 0x3D) >= 1 && sent(g_out1, 0x3D) >= 1);
  screen::popup_end();
  run(200);

  // ---- the status reply, asked by each box
  device::g_links[0].uid = 0x0a1b2c3d, device::g_links[1].uid = 0x3fa2c001;
  clear();
  op(1, {0x1C, 7, pistatus::kThis | pistatus::kOther});
  CHECK(g_out0.empty());
  std::vector<uint8_t> t = status_of(g_out1, 7);
  CHECK(find_tag(t, pistatus::kSlot) == 0 && num(t, pistatus::kSlot) == 1);
  CHECK(num(t, pistatus::kLink) == pistatus::kLinkUsba && num(t, pistatus::kBoxType) == pistatus::kTypeA4);
  CHECK(text(t, pistatus::kUid, "3fa2c001"));
  CHECK(find_tag(t, pistatus::kLockSets) < 0 && find_tag(t, pistatus::kRecords) < 0);   // the base box's store: not the A4's
  CHECK(find_tag(t, pistatus::kRoutePoints) >= 0 && find_tag(t, pistatus::kProcSlots) >= 0);
  CHECK(num(t, pistatus::kOtherLink) == 1 && num(t, pistatus::kOtherType) == pistatus::kTypeRytm);
  CHECK(text(t, pistatus::kOtherUid, "2c3d") && num(t, pistatus::kOtherPlaying) == 0);
  clear();
  op(0, {0x1C, 8, pistatus::kThis | pistatus::kOther});
  CHECK(g_out1.empty());
  t = status_of(g_out0, 8);
  CHECK(num(t, pistatus::kSlot) == 0 && num(t, pistatus::kLink) == pistatus::kLinkUsbc);
  CHECK(num(t, pistatus::kBoxType) == pistatus::kTypeRytm && text(t, pistatus::kUid, "0a1b2c3d"));
  CHECK(find_tag(t, pistatus::kLockSets) >= 0);
  CHECK(num(t, pistatus::kOtherLink) == 1 && num(t, pistatus::kOtherType) == pistatus::kTypeA4 && text(t, pistatus::kOtherUid, "c001"));
  CHECK(find_tag(t, pistatus::kOtherProject) < 0);   // (the A4 is not the base box: its project is not kept yet)
  // the platform's link kind
  pistatus::set_link_kind(link_kind);
  clear();
  op(1, {0x1C, 9, pistatus::kThis});
  CHECK(num(status_of(g_out1, 9), pistatus::kLink) == pistatus::kLinkRelay);
  pistatus::set_link_kind(nullptr);

  // ---- the A4 leaves: its client closed, its screen back to boot, the Rytm's page still open
  device::release(1);
  device::step(true);
  CHECK(!cb.open && cb.closes == 1 && ca.open && ca.closes == 0);
  { device::Scope s1(device::g_links[1]); CHECK(!screen::stack() && screen::top() == screen::kNone && !screen::greeted()); }
  CHECK(screen::client() == &kA && screen::open());
  clear();
  op(0, {0x1C, 10, pistatus::kOther});
  t = status_of(g_out0, 10);
  CHECK(t.size() == 3 && num(t, pistatus::kOtherLink) == 0);
  // the A4 again: its client still registered on its slot, listed at its stack hello
  send(1, {device::kCmdHello, 1, (uint8_t)(device::kIdA4 >> 7), (uint8_t)(device::kIdA4 & 0x7F), device::kProto, 'A', '4'});
  clear();
  send(1, {0x36, 1, 0, 100, 1 | screen::kCapsStack});
  l = last_op(g_out1, 0x58);
  CHECK(l && (*l)[8] == 1 && !memcmp(&(*l)[10], "SCOPES  ", 8));

  printf("test_screen_slots: PASS\n");
  return 0;
}
