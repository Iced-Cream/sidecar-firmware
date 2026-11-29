// core/tests/test_screen_stack.cpp - the screen stack's Pi side (core/screen, S8h; sim/protocol.py 51 ops 18-1B,
// 58 / 5A, hello caps bit 4) and the status reply (core/pistatus, 1C / 5C), through core/kv/link.cpp's from_host as the
// box's messages arrive: clients registered and listed, the top switching (opened / shown, mask and a whole frame for
// the new top, nothing for a covered one, keys to the top only), 1A closing, a box-drawn page on top (7F: nothing
// drawn), the box's 30 ignored with the stack, a new hello closing every client, a client opening its own page (5A),
// a box without bit 4 kept on the single client; the status reply's groups, providers and parts.
#include <string.h>
#include <vector>

#include "check.h"
#include "../generic/generic.h"
#include "../hooks.h"
#include "../kv/link.h"
#include "../pistatus/pistatus.h"
#include "../screen/screen.h"

namespace core { void host_fake_time(bool on, uint64_t us); }
using namespace core;

static std::vector<std::vector<uint8_t>> g_out;
static void out_fn(const uint8_t* m, int n) { g_out.emplace_back(m, m + n); }
static int sent(uint8_t cmd) {
  int k = 0;
  for (auto& m : g_out) k += m.size() > 4 && m[4] == cmd;
  return k;
}
static int sent_op(uint8_t op) {
  int k = 0;
  for (auto& m : g_out) k += m.size() > 6 && m[4] == 0x51 && m[6] == op;
  return k;
}
static const std::vector<uint8_t>* last_op(uint8_t op) {
  for (auto it = g_out.rbegin(); it != g_out.rend(); ++it)
    if (it->size() > 6 && (*it)[4] == 0x51 && (*it)[6] == op) return &*it;
  return nullptr;
}
static void in(std::vector<uint8_t> body) {   // F0 7D 52 54 <body> F7, through the generic router (51 to kv's link)
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  gen::sysex(m.data(), (int)m.size());
}
static void op(std::vector<uint8_t> body) {   // a 51 op
  body.insert(body.begin(), {0x51, 1});
  in(body);
}
static uint64_t g_us = 1000000;
static void run(uint32_t ms) {
  for (uint32_t t = 0; t < ms; t += 5) g_us += 5000, host_fake_time(true, g_us), gen::tick((uint32_t)(g_us / 1000));
}

struct C {
  int opens = 0, shows = 0, keys = 0, draws = 0;
  bool open = false, shown = false;
};
static C ca, cb;
static void a_draw(ui::Canvas& c, uint32_t) { ++ca.draws; c.put_text(0, ui::kRSmall, 2, 1, "A"); }
static void b_draw(ui::Canvas& c, uint32_t) { ++cb.draws; c.put_text(0, ui::kRSmall, 2, 1, "B"); }
static void a_key(int, bool d) { ca.keys += d; }
static void b_key(int, bool d) { cb.keys += d; }
static void a_open(bool on, int) { ca.opens += on; ca.open = on; }
static void b_open(bool on, int) { cb.opens += on; cb.open = on; }
static void a_shown(bool on) { ca.shows += on; ca.shown = on; }
static void b_shown(bool on) { cb.shows += on; cb.shown = on; }
static const uint8_t kMaskA[screen::kMaskBytes] = {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1u << (0x44 % 7)};   // enc A, YES
static const screen::Client kA = {"menu", a_draw, a_key, nullptr, a_open, kMaskA, a_shown};
static const screen::Client kB = {"scopes", b_draw, b_key, nullptr, b_open, nullptr, b_shown};

static void this_box(pistatus::Tlv& t) { t.num(pistatus::kCodeBlobs, 3); }
static void pi_wide(pistatus::Tlv& t) {
  t.num(pistatus::kWifi, 2);
  t.text(pistatus::kAddress, "192.168.4.1");
  t.num(pistatus::kUptime, 3600);
  for (int i = 0; i < 6; ++i) t.text(pistatus::kAddress, "LONG ENTRY TO FILL THE REPLY UP");   // over one part
}
// the TLV of every 5C part with this seq, joined; parts counted
static std::vector<uint8_t> status_of(uint8_t seq, int* parts) {
  std::vector<uint8_t> tlv;
  *parts = 0;
  for (auto& m : g_out)
    if (m.size() > 10 && m[4] == 0x51 && m[6] == 0x5C && m[7] == seq) {
      CHECK(m[8] == *parts && (int)m.size() - 11 <= pistatus::kPart);
      tlv.insert(tlv.end(), m.begin() + 10, m.end() - 1);
      ++*parts;
    }
  return tlv;
}
static int find_tag(const std::vector<uint8_t>& t, uint8_t tag) {   // the entry's offset, -1 none
  for (size_t i = 0; i + 1 < t.size(); i += 2 + t[i + 1]) if (t[i] == tag) return (int)i;
  return -1;
}

int main() {
  host_fake_time(true, g_us);
  hooks.to_rytm = out_fn;
  CHECK(kv::link::attach_generic() && screen::attach() && pistatus::attach());

  // two clients registered: ids 0 and 1, the same id again for a second register
  CHECK(screen::register_client(&kA) == 0 && screen::register_client(&kB) == 1 && screen::register_client(&kA) == 0);
  CHECK(screen::register_client(nullptr) == -1 && g_out.empty());   // no box yet: no unsolicited list

  // a box without the stack (caps 1): the single-client screen as before, 51 18..1B still answered but no stack
  in({0x35, 1, 0, 100, 1});
  CHECK(!screen::stack() && screen::top() == screen::kNone);
  CHECK(!screen::want(&kA, true) && sent_op(0x5A) == 0 && sent_op(0x58) == 0);

  // the stack's box: hello with caps bit 4 (and 36)
  run(4000);
  g_out.clear();
  in({0x35, 1, 0, 100, 1 | screen::kCapsStack});
  CHECK(screen::stack() && screen::top() == screen::kNone && !screen::open());
  const std::vector<uint8_t>* l = last_op(0x58);   // the answer to bit 4: the list, unsolicited
  CHECK(l && (*l)[7] == 0x7F && (*l)[8] == 2);
  run(4000);   // the splash, done
  // 18 SCRLIST: 58 with both, names upper case and space padded
  g_out.clear();
  op({0x18, 9});
  l = last_op(0x58);
  CHECK(l && l->size() == 8 + 2 + 2 * 9 && (*l)[7] == 9 && (*l)[8] == 2);
  CHECK(l && (*l)[9] == 0 && !memcmp(&(*l)[10], "MENU    ", 8) && (*l)[18] == 1 && !memcmp(&(*l)[19], "SCOPES  ", 8));
  // 1B SCRKEYS
  op({0x1B, 1, 1});
  CHECK(screen::box_keys() == 1);

  // 19 A on top: opened + shown, its mask and a whole frame, keepalives; B nothing
  g_out.clear();
  op({0x19, 0});
  run(100);
  CHECK(screen::top() == 0 && screen::open() && ca.opens == 1 && ca.shown && ca.draws > 0 && cb.draws == 0);
  CHECK(sent(0x37) == 1 && sent(0x3E) == 1 && sent(0x39) >= 1);
  CHECK(screen::client() == &kA);
  in({0x31, 1, 0, 0x44, 1});
  CHECK(ca.keys == 1 && cb.keys == 0);
  // 19 B over A: A covered (shown false, still open), B opened, its own mask (the default) and a whole frame
  g_out.clear();
  int adraws = ca.draws;
  op({0x19, 1});
  run(100);
  CHECK(screen::top() == 1 && !ca.shown && ca.open && cb.opens == 1 && cb.shown && cb.draws > 0);
  CHECK(ca.draws == adraws && sent(0x37) == 1 && sent(0x3E) == 1);
  in({0x31, 1, 0, 0x44, 1});
  CHECK(ca.keys == 1 && cb.keys == 1);
  // a box-drawn page over both (7F): the Pi draws nothing and sends no keepalive; B covered
  g_out.clear();
  op({0x19, 0x7F});
  run(600);
  CHECK(screen::top() == screen::kNone && !screen::open() && !cb.shown && cb.open && sent(0x39) == 0 && sent(0x3C) == 0);
  in({0x31, 1, 0, 0x44, 1});
  CHECK(ca.keys == 1 && cb.keys == 1);
  // the box page closed: B back on top, not opened again (state kept), shown again, a whole frame
  g_out.clear();
  op({0x19, 1});
  run(100);
  CHECK(cb.opens == 1 && cb.shows == 2 && sent(0x3E) == 1);
  // 1A B: closed (opened false), the top gone; the box then says A
  op({0x1A, 1});
  CHECK(!cb.open && screen::top() == screen::kNone);
  op({0x19, 0});
  CHECK(screen::top() == 0 && ca.opens == 1 && ca.shown);
  // 19 / 1A with the Pi display flag: S8k's, counted and ignored here (this box's top unchanged)
  op({0x19, 1, screen::kOnPiDisplay});
  op({0x1A, 0, screen::kOnPiDisplay});
  CHECK(screen::top() == 0 && ca.open && screen::stack_stats().pi_display == 2);
  // the box's 30 is counted and ignored with the stack
  uint32_t ig = screen::stack_stats().mode_ignored;
  in({0x30, 1, 0, 0, 0});
  CHECK(screen::top() == 0 && screen::stack_stats().mode_ignored == ig + 1);
  // malformed stack ops: counted, nothing changed
  uint32_t bad = screen::stack_stats().bad;
  op({0x19, 16});
  op({0x1A, 0x7F});
  op({0x18});
  CHECK(screen::stack_stats().bad == bad + 3 && screen::top() == 0);
  // a client opens its own page: 5A <id> 1 (the box pushes it and answers with 19)
  g_out.clear();
  CHECK(screen::want(&kB, true));
  const std::vector<uint8_t>* w = last_op(0x5A);
  CHECK(w && (*w)[7] == 1 && (*w)[8] == 1);
  // a client registered while the box runs the stack: the list again, unsolicited (7F)
  static const screen::Client kC = {"c", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
  g_out.clear();
  CHECK(screen::register_client(&kC) == 2);
  l = last_op(0x58);
  CHECK(l && (*l)[7] == 0x7F && (*l)[8] == 3);
  screen::unregister_client(&kC);
  CHECK(last_op(0x58) && (*last_op(0x58))[8] == 2);
  // a new hello: every client closed; the box sends its stack again
  in({0x35, 1, 0, 100, 1 | screen::kCapsStack});
  CHECK(!ca.open && !cb.open && screen::top() == screen::kNone);
  op({0x19, 0});
  CHECK(ca.open && ca.opens == 2);
  // unregistering the top client: closed, the top gone
  screen::unregister_client(&kA);
  CHECK(!ca.open && screen::top() == screen::kNone);
  screen::register_client(&kA);
  // an older companion again (no bit 4): the stack off, its clients closed
  op({0x19, 0});
  in({0x35, 1, 0, 100, 1});
  CHECK(!screen::stack() && !ca.open);

  // ---- the status reply
  g_out.clear();
  op({0x1C, 3, 1});   // this box only, no provider: the core's items, its slot, link and type first (no UID known)
  int parts = 0;
  std::vector<uint8_t> t = status_of(3, &parts);
  CHECK(parts == 1 && find_tag(t, pistatus::kLockSets) >= 0 && find_tag(t, pistatus::kRoutePoints) >= 0);
  CHECK(find_tag(t, pistatus::kWifi) < 0 && find_tag(t, pistatus::kCodeBlobs) < 0 && find_tag(t, pistatus::kUid) < 0);
  CHECK(find_tag(t, pistatus::kSlot) == 0 && t[2] == 0);
  int lk = find_tag(t, pistatus::kLink), ty = find_tag(t, pistatus::kBoxType);
  CHECK(lk == 3 && t[lk + 2] == pistatus::kLinkUsbc && ty == 6 && t[ty + 2] == pistatus::kTypeRytm);
  pistatus::set_provider(pistatus::kThis, this_box);
  pistatus::set_provider(pistatus::kPi, pi_wide);
  op({0x1C, 4, 1 | 4});
  t = status_of(4, &parts);
  CHECK(parts >= 2 && t.size() > (size_t)pistatus::kPart);
  CHECK(find_tag(t, pistatus::kSlot) == 0 && find_tag(t, pistatus::kCodeBlobs) == 9);   // the head, then the provider's
  pistatus::set_provider(pistatus::kThis, nullptr);
  int up = find_tag(t, pistatus::kUptime);
  CHECK(up >= 0 && t[up + 1] == 2 && (t[up + 2] << 7 | t[up + 3]) == 3600);
  for (size_t i = 0; i < t.size(); ++i) CHECK(t[i] < 0x80);
  op({0x1C, 5, 2});   // the other box: none in slot 1, its link down and nothing more
  t = status_of(5, &parts);
  CHECK(parts == 1 && t.size() == 3 && t[0] == pistatus::kOtherLink && t[2] == 0);
  uint32_t pb = pistatus::stats().bad;
  op({0x1C, 5});
  CHECK(pistatus::stats().bad == pb + 1);
  printf("test_screen_stack: PASS\n");
  return 0;
}
