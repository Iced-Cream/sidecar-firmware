// pi/engine/tests/test_pidisplay_pi.cpp - the Pi display's way through bridge.cpp (S8k): the panel and touch source handed
// over from core 0 (pidisplay_attach) and taken on the control core's tick, touches fed to core/pidisplay's top client,
// the pairing code's popup and the network's address on the display, a panel too small refused.
#include <string.h>
#include <vector>

#include "check.h"
#include "bridge.h"
#include "pidisplay/pidisplay.h"

namespace core { void host_fake_time(bool on, uint64_t us); }

static void out_fn(const uint8_t*, int) {}
static uint64_t g_us = 1000000;
static void run(uint32_t ms) {
  for (uint32_t t = 0; t < ms; t += 5) g_us += 5000, core::host_fake_time(true, g_us), bridge::tick();
}

static std::vector<uint16_t> g_px;
static int g_w, g_puts;
static void put(void*, int x, int y, int w, int h, const uint16_t* p, int stride) {
  for (int r = 0; r < h; ++r) memcpy(&g_px[(size_t)(y + r) * g_w + x], p + (size_t)r * stride, (size_t)w * 2);
  ++g_puts;
}
struct Ev { int x, y; bool down; };
static std::vector<Ev> g_q;
static bool take(int* x, int* y, bool* down) {
  if (g_q.empty()) return false;
  Ev e = g_q.front();
  g_q.erase(g_q.begin());
  *x = e.x, *y = e.y, *down = e.down;
  return true;
}

static int g_keys, g_last;
static void key(int code, bool down) { g_keys += down, g_last = code; }
static void draw(core::ui::Canvas& c, uint32_t) { c.pixel(0, 0); }

int main() {
  core::host_fake_time(true, g_us);
  bridge::begin(out_fn);

  // too small: refused, nothing drawn
  g_w = 100, g_px.assign(100 * 50, 0);
  bridge::pidisplay_attach(100, 50, put, nullptr, take);
  run(50);
  CHECK(!core::pidisplay::attached() && g_puts == 0);

  // 800 x 480: taken over on the tick, the idle frame drawn
  g_w = 800, g_px.assign(800 * 480, 0x1234);
  bridge::pidisplay_attach(800, 480, put, nullptr, take);
  CHECK(!core::pidisplay::attached());   // not before the control core's tick
  run(50);
  CHECK(core::pidisplay::attached() && g_puts > 0 && core::pidisplay::stats().full == 1);

  // a client on top; a touch on YES through the touch source reaches it
  static const core::screen::Client c = {"T", draw, key, nullptr, nullptr, nullptr};
  CHECK(core::pidisplay::push(0, &c));
  core::pidisplay::Layout l = core::pidisplay::layout();
  int yx = core::pidisplay::kYes * l.key_w + l.key_w / 2, yy = l.bar_y + 10;
  g_q.push_back({yx, yy, true});
  g_q.push_back({yx, yy, false});
  run(50);
  CHECK(g_keys == 1 && g_last == 0x44 && g_q.empty());

  // slot 0 named while a Rytm is there (core 0's stats tick says so); its pages close when it goes
  bridge::rytm_present(true);
  run(50);
  CHECK(!strcmp(core::pidisplay::slot_name(0), "RYTM") && !strcmp(core::pidisplay::slot_name(1), ""));
  CHECK(core::pidisplay::depth() == 1);
  bridge::rytm_present(false);
  run(50);
  CHECK(!strcmp(core::pidisplay::slot_name(0), "") && core::pidisplay::depth() == 0);
  CHECK(core::pidisplay::push(0, &c));

  // a box's 19 with the Pi display flag, through bridge::sysex: its registered client opens on the display as slot 0's
  {
    static const core::screen::Client d = {"D", draw, key, nullptr, nullptr, nullptr, nullptr};
    int id = core::screen::register_client(&d);
    CHECK(id >= 0);
    core::pidisplay::clear();
    const uint8_t m[] = {0xF0, 0x7D, 0x52, 0x54, 0x51, 1, 0x19, (uint8_t)id, core::screen::kOnPiDisplay, 0xF7};
    bridge::sysex(m, sizeof m);
    int slot = -9;
    CHECK(core::pidisplay::top(&slot) == &d && slot == 0);
    const uint8_t mc[] = {0xF0, 0x7D, 0x52, 0x54, 0x51, 1, 0x1A, (uint8_t)id, core::screen::kOnPiDisplay, 0xF7};
    bridge::sysex(mc, sizeof mc);
    CHECK(core::pidisplay::depth() == 0);
    core::screen::unregister_client(&d);
    CHECK(core::pidisplay::push(0, &c));
  }

  // the pairing code on the display too (the Rytm has said no hello: bridge::pair_popup is false for the box)
  CHECK(!bridge::pair_popup("1234 5678"));
  CHECK(core::pidisplay::popup_up());
  bridge::pair_popup_end();
  CHECK(!core::pidisplay::popup_up());

  // the network's address (core 0's queue) on the idle frame
  core::pidisplay::clear();
  run(50);
  uint32_t frames = core::pidisplay::stats().frames;
  bridge::screen_address("10.0.0.5");
  run(50);
  CHECK(core::pidisplay::stats().frames > frames);

  printf("test_pidisplay_pi: PASS\n");
  return 0;
}
