// core/tests/test_screen_panel.cpp - each box's panel (core/screen/panel.h; S8 named gap 1): the Rytm on the host link (slot 0)
// and an A4 on the second box's link (slot 1). The tables (frame size, encoders, LEVEL's index, codes both ways, names);
// which panel a slot has (the Rytm's until the box's 1B, the 1B's after, the Rytm's again when the box leaves); the
// default catch mask (37) each box gets for a client without a mask (the A4's: 11 encoders, its page and menu keys, never
// its keyboard or track keys; the Rytm's as it always was) and a 1B change sending the mask again; a client naming the A4's
// keys from its key() callback; the Pi display's soft keys through each entry's box.
#include <cstring>
#include <vector>

#include "check.h"
#include "device/a4.h"
#include "device/device.h"
#include "generic/generic.h"
#include "hooks.h"
#include "kv/link.h"
#include "pidisplay/pidisplay.h"
#include "platform.h"
#include "screen/panel.h"
#include "screen/screen.h"

namespace core { void host_fake_time(bool on, uint64_t us); }
using namespace core;
using namespace core::screen;
using Msgs = std::vector<std::vector<uint8_t>>;

static Msgs g_out0, g_out1;
static void out0(const uint8_t* m, int n) { g_out0.emplace_back(m, m + n); }
static void out1(const uint8_t* m, int n) { g_out1.emplace_back(m, m + n); }
static const std::vector<uint8_t>* last_cmd(const Msgs& o, uint8_t cmd) {
  for (auto it = o.rbegin(); it != o.rend(); ++it)
    if (it->size() > 5 && (*it)[4] == cmd) return &*it;
  return nullptr;
}
static int count_cmd(const Msgs& o, uint8_t cmd) {
  int k = 0;
  for (auto& m : o) k += m.size() > 4 && m[4] == cmd;
  return k;
}
static void send(int t, std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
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

// a 37 as sent: encoder i and key code c caught?
static bool enc_in(const std::vector<uint8_t>& m, int e) {
  int i = 6 + e / 7;
  return i < (int)m.size() - 1 && (m[i] >> (e % 7) & 1);
}
static bool key_in(const std::vector<uint8_t>& m, int c) {
  int i = 6 + 3 + c / 7;
  return i < (int)m.size() - 1 && (m[i] >> (c % 7) & 1);
}

static int g_keys = 0, g_slot = -1;
static Key g_named = kKeyNone;
static void p_draw(ui::Canvas& c, uint32_t) { c.put_text(0, ui::kRSmall, 2, 1, "P"); }
static void p_key(int code, bool d) {
  if (!d) return;
  ++g_keys, g_slot = device::cur().index, g_named = key_of(code);
}
static const Client kR = {"rpage", p_draw, p_key, nullptr, nullptr, nullptr, nullptr};
static const Client kA = {"apage", p_draw, p_key, nullptr, nullptr, nullptr, nullptr};

int main() {
  // ---- the tables
  const Panel& r = panel_for(kPanelRytm);
  const Panel& a = panel_for(kPanelA4);
  CHECK(&panel_for(0) == &r && &panel_for(9) == &r && &panel_for(kPanelA4) == &a);
  CHECK(r.w == 128 && r.h == 64 && a.w == 128 && a.h == 64 && r.w == ui::kW && a.h == ui::kH);
  CHECK(r.encoders == 9 && r.level_enc == 8 && a.encoders == 11 && a.level_enc == 10);
  CHECK(!strcmp(r.name, "rytm") && !strcmp(a.name, "a4") && r.tracks == 12 && a.tracks == 6 && r.pages == 6 && a.pages == 9);
  // the same codes on both
  const Key same[] = {kKeyLeft, kKeyRight, kKeyUp, kKeyDown, kKeyYes, kKeyNo, kKeyFunc, kKeyPage, kKeyPlay, kKeyStop,
                      kKeyRecord, kKeyGlobal, kKeyQper, kKeySong, kKeyChain, kKeyTrig1, kKeyTrig16, kKeyBankH, kKeyPushA};
  for (Key k : same) CHECK(code_of(r, k) >= 0 && code_of(r, k) == code_of(a, k));
  CHECK(code_of(a, kKeyYes) == 0x44 && code_of(a, kKeyNo) == 0x45 && code_of(a, kKeyUp) == 0x42 && code_of(a, kKeyDown) == 0x43);
  CHECK(code_of(a, kKeyTrig16) == 0x0f && code_of(a, kKeyBankA) == 0xc0 && code_of(a, kKeyFunc) == 0x80);
  // LEVEL's push: 0x70 + its index on each
  CHECK(code_of(r, (Key)(kKeyPushA + r.level_enc)) == 0x78 && code_of(a, (Key)(kKeyPushA + a.level_enc)) == 0x7a);
  CHECK(code_of(r, (Key)(kKeyPushA + 9)) == -1 && code_of(a, (Key)(kKeyPushA + 9)) == 0x79 && code_of(a, (Key)(kKeyPushA + 11)) == -1);
  // what differs: track keys, page keys
  CHECK(code_of(r, kKeyTrack1) == 0x90 && code_of(r, (Key)(kKeyTrack1 + 11)) == 0x9b);
  CHECK(code_of(a, kKeyTrack1) == 0x20 && code_of(a, (Key)(kKeyTrack1 + 5)) == 0x25 && code_of(a, (Key)(kKeyTrack1 + 6)) == -1);
  CHECK(code_of(r, (Key)(kKeyPage1 + 5)) == 0x35 && code_of(r, (Key)(kKeyPage1 + 6)) == -1);
  CHECK(code_of(a, (Key)(kKeyPage1 + 8)) == 0x38);
  // back from codes: the A4's keyboard, KIT..SONG and the Rytm's TRK are not named (clients get the raw code)
  CHECK(key_of(a, 0x20) == kKeyTrack1 && key_of(a, 0x90) == kKeyNone && key_of(a, 0x10) == kKeyNone && key_of(a, 0x1c) == kKeyNone);
  CHECK(key_of(r, 0x90) == kKeyTrack1 && key_of(r, 0x20) == kKeyNone && key_of(r, 0x86) == kKeyNone);
  CHECK(key_of(a, 0x7a) == kKeyPushA + 10 && key_of(r, 0x7a) == kKeyNone && key_of(r, -1) == kKeyNone && key_of(r, 0x1FF) == kKeyNone);
  CHECK(code_of(r, kKeyNone) == -1 && code_of(r, kKeyCount) == -1);
  CHECK(!strcmp(key_name(kKeyYes), "YES") && !strcmp(key_name((Key)(kKeyTrack1 + 2)), "TRACK3") &&
        !strcmp(key_name((Key)(kKeyPage1 + 8)), "PAGE9") && !strcmp(key_name((Key)(kKeyPushA + 10)), "PUSHK") &&
        !strcmp(key_name(kKeyNone), "") && !strcmp(key_name(kKeyCount), ""));
  for (int k = 1; k < kKeyCount; ++k) CHECK(key_name((Key)k)[0]);
  // default masks straight from the tables
  {
    uint8_t b[kMaskBytes];
    default_mask(a, b);
    std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54, 0x37, 1};
    m.insert(m.end(), b, b + kMaskBytes);
    m.push_back(0xF7);
    for (int e = 0; e < 11; ++e) CHECK(enc_in(m, e) && key_in(m, 0x70 + e));
    CHECK(!enc_in(m, 11) && !key_in(m, 0x7b));
  }

  // ---- two boxes through core/generic
  char tmpl[] = "/tmp/core-screen-panel-XXXXXX";
  CHECK(mkdtemp(tmpl));
  host_set_card(tmpl);
  host_fake_time(true, g_us);
  hooks.to_rytm = out0;
  CHECK(gen::begin());
  CHECK(kv::link::attach_generic() && screen::attach());
  device::set_out(1, out1);
  device::rytm_on_usb(true);
  CHECK(register_client_at(0, &kR) == 0 && register_client_at(1, &kA) == 0);

  send(0, {0x35, 1, 0, 100, 1 | kCapsStack});
  send(1, {device::kCmdHello, 1, (uint8_t)(device::kIdA4 >> 7), (uint8_t)(device::kIdA4 & 0x7F), device::kProto, 'A', '4'});
  CHECK(device::g_links[1].box == &device::kA4);
  send(1, {0x36, 1, 0, 100, 1 | kCapsStack});
  run(4000);
  // before any 1B the Rytm's codes on both (an older A4 mod speaks them: docs/device-profiles.md), also out of range
  CHECK(&panel_of(0) == &r && &panel_of(1) == &r && &panel_of(-1) == &r && &panel_of(device::kLinks) == &r);
  { device::Scope s1(device::g_links[1]); CHECK(&panel() == &r); }
  // companion-a4 0.4's 1B (once per hello, after the Pi's 58): the A4's table on its slot only
  op(1, {0x1B, kPanelA4, 1});
  CHECK(&panel_of(1) == &a && &panel_of(0) == &r && view(1).keys_table == kPanelA4);
  CHECK(&panel() == &r);
  { device::Scope s1(device::g_links[1]); CHECK(&panel() == &a && code_of(kKeyTrack1) == 0x20 && key_of(0x25) == kKeyTrack1 + 5); }
  CHECK(code_of(kKeyTrack1) == 0x90);   // (outside any Scope: the base box's, the Rytm's)

  // ---- each box's default catch mask, a client without a mask on top of each
  clear();
  op(0, {0x19, 0});
  op(1, {0x19, 0});
  run(100);
  const std::vector<uint8_t>* m0 = last_cmd(g_out0, 0x37);
  const std::vector<uint8_t>* m1 = last_cmd(g_out1, 0x37);
  CHECK(m0 && m1);
  // the Rytm's: as core/screen always sent it
  for (int e = 0; e < 9; ++e) CHECK(enc_in(*m0, e) && key_in(*m0, 0x70 + e));
  CHECK(!enc_in(*m0, 9) && !enc_in(*m0, 10));
  for (int c : {0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x84, 0x30, 0x35, 0x10, 0xB0, 0xB4, 0xB5, 0xB1, 0x81, 0x82, 0x86})
    CHECK(key_in(*m0, c));
  CHECK(!key_in(*m0, 0x90) && !key_in(*m0, 0x00) && !key_in(*m0, 0x51));
  // the A4's: 11 encoders and their pushes, nav, its 9 page keys, MIX and its menu keys; never keyboard, tracks, trigs, transport
  for (int e = 0; e < 11; ++e) CHECK(enc_in(*m1, e) && key_in(*m1, 0x70 + e));
  CHECK(!enc_in(*m1, 11));
  for (int c : {0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x84, 0x30, 0x33, 0x38, 0xB3, 0xB0, 0xB1, 0x81, 0x82, 0x90, 0x92, 0x94})
    CHECK(key_in(*m1, c));
  for (int c = 0x10; c <= 0x1C; ++c) CHECK(!key_in(*m1, c));   // the keyboard plays on
  for (int c = 0x20; c <= 0x25; ++c) CHECK(!key_in(*m1, c));   // track keys stock's
  for (int c : {0x86, 0xB4, 0xB5, 0x00, 0x0F, 0x50, 0x51, 0x52}) CHECK(!key_in(*m1, c));

  // ---- the A4's keys named in its client's key(): its track 1 key, its LEVEL/DATA push, a keyboard key (not named)
  send(1, {0x31, 1, 0, 0x20, 1});
  CHECK(g_keys == 1 && g_slot == 1 && g_named == kKeyTrack1);
  send(1, {0x31, 1, 0, 0x7a, 1});
  CHECK(g_named == kKeyPushA + 10);
  send(1, {0x31, 1, 0, 0x10, 1});
  CHECK(g_keys == 3 && g_named == kKeyNone);
  send(0, {0x31, 1, 1, 0x10, 1});   // the Rytm's 0x90 (BD): its track 1
  CHECK(g_keys == 4 && g_slot == 0 && g_named == kKeyTrack1);

  // ---- 1B changing: the default mask goes again in that box's codes, on its link only
  clear();
  op(1, {0x1B, kPanelRytm, 1});
  run(100);
  CHECK(&panel_of(1) == &r && view(1).keys_table == kPanelRytm);
  m1 = last_cmd(g_out1, 0x37);
  CHECK(m1 && !enc_in(*m1, 9) && key_in(*m1, 0x86) && count_cmd(g_out0, 0x37) == 0);
  clear();
  op(1, {0x1B, kPanelA4, 1});
  run(100);
  CHECK(&panel_of(1) == &a);
  m1 = last_cmd(g_out1, 0x37);
  CHECK(m1 && enc_in(*m1, 10) && !key_in(*m1, 0x86));
  // the same table again: no new mask
  clear();
  op(1, {0x1B, kPanelA4, 1});
  run(100);
  CHECK(count_cmd(g_out1, 0x37) == 0);
  // an unknown table: the Rytm's codes
  op(1, {0x1B, 9, 1});
  CHECK(&panel_of(1) == &r);
  op(1, {0x1B, kPanelA4, 1});
  CHECK(&panel_of(1) == &a);

  // ---- the Pi display's soft keys: each entry's box (codes the same for these six; a Pi-wide client the Rytm's)
  CHECK(pidisplay::box_keys(1, pidisplay::kYes) == 0x44 && pidisplay::box_keys(1, pidisplay::kDown) == 0x43);
  CHECK(pidisplay::box_keys(0, pidisplay::kLeft) == 0x40 && pidisplay::box_keys(pidisplay::kPiWide, pidisplay::kNo) == 0x45);
  CHECK(pidisplay::box_keys(1, pidisplay::kClose) == -1 && pidisplay::rytm_keys(1, pidisplay::kRight) == 0x41);

  // ---- the A4 leaves: its slot's 1B forgotten (the screen as at boot), the slot by profile again
  device::release(1);
  device::step(true);
  CHECK(view(1).keys_table == 0 && &panel_of(1) == &r);

  printf("test_screen_panel: OK\n");
  return 0;
}
