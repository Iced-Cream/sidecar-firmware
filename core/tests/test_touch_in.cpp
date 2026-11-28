// core/tests/test_touch_in.cpp - core/pidisplay/touch_in.h (the Pi display's touch before core/pidisplay) on the host:
// raw values to panel pixels (calibrated, the USB descriptor's range, 12/15-bit auto), the DSI firmware buffer's
// coordinates (scaled, inverted), and the one-finger hand-over (a tap shorter than a read, a move, nothing new).
#include <cstdio>

#include "check.h"
#include "pidisplay/touch_in.h"

using namespace core::pidisplay::touchin;

int main() {
  int x, y;
  // the USB descriptor's logical range
  RawMap m = {800, 480, nullptr, 32767, 32767, 0};
  map_raw(&m, 0, 0, &x, &y);
  CHECK(x == 0 && y == 0);
  map_raw(&m, 32767, 32767, &x, &y);
  CHECK(x == 799 && y == 479);
  map_raw(&m, 16384, 16384, &x, &y);
  CHECK(x == 399 && y == 239);
  // auto: raw = pixels until a value past the panel; then 12-bit, and 15-bit once past 4095 (kept)
  m = RawMap{800, 480, nullptr, 0, 0, 0};
  map_raw(&m, 400, 240, &x, &y);
  CHECK(x == 400 && y == 240 && m.raw_max == 0);
  map_raw(&m, 4095, 2048, &x, &y);
  CHECK(m.raw_max == 4095 && x == 799 && y == 239);
  map_raw(&m, 32767, 100, &x, &y);
  CHECK(m.raw_max == 32767 && x == 799);
  map_raw(&m, 2048, 2048, &x, &y);   // stays 15-bit
  CHECK(m.raw_max == 32767 && x == 49 && y == 29);
  // the calibration wins (touchcal=): raw 1000..31000 across the screen, swapped axes
  touch_cal_t cal = {1000, 31000, 2000, 30000, 1};
  m = RawMap{800, 480, &cal, 32767, 32767, 0};
  map_raw(&m, 2000, 1000, &x, &y);   // raw y runs along the screen's x
  CHECK(x == 0 && y == 0);
  map_raw(&m, 30000, 31000, &x, &y);
  CHECK(x == 799 && y == 479);
  map_raw(&m, 0, 40000, &x, &y);     // clamped
  CHECK(x == 799 && y == 0);

  // the DSI buffer (800 x 480) onto other panel sizes, inverted per axis, clamped
  map_dsi(400, 240, 0, 800, 480, &x, &y);
  CHECK(x == 400 && y == 240);
  map_dsi(400, 240, 0, 1024, 600, &x, &y);
  CHECK(x == 512 && y == 300);
  map_dsi(0, 0, 1, 800, 480, &x, &y);
  CHECK(x == 799 && y == 0);
  map_dsi(0, 0, 3, 800, 480, &x, &y);
  CHECK(x == 799 && y == 479);
  map_dsi(900, 600, 0, 800, 480, &x, &y);
  CHECK(x == 799 && y == 479);

  // the hand-over
  Words w = {};
  bool down;
  CHECK(!take(&w, &x, &y, &down));          // nothing yet
  put(&w, kDown, 10, 20);
  CHECK(take(&w, &x, &y, &down) && down && x == 10 && y == 20);
  CHECK(!take(&w, &x, &y, &down));
  put(&w, kMove, 30, 40);
  put(&w, kMove, 31, 41);
  CHECK(take(&w, &x, &y, &down) && down && x == 31 && y == 41);   // the newest
  put(&w, kUp, 0, 0);
  CHECK(take(&w, &x, &y, &down) && !down && x == 31 && y == 41);  // released where it was
  CHECK(!take(&w, &x, &y, &down));
  // a tap shorter than one read: its press, then its release
  put(&w, kDown, 100, 200);
  put(&w, kUp, 0, 0);
  CHECK(take(&w, &x, &y, &down) && down && x == 100 && y == 200);
  CHECK(take(&w, &x, &y, &down) && !down && x == 100 && y == 200);
  CHECK(!take(&w, &x, &y, &down));
  // down, up, down between reads: the finger is down at the read (the first tap is not seen on its own)
  put(&w, kDown, 1, 1);
  put(&w, kUp, 0, 0);
  put(&w, kDown, 5, 6);
  CHECK(take(&w, &x, &y, &down) && down && x == 5 && y == 6);
  CHECK(!take(&w, &x, &y, &down));
  put(&w, kUp, 0, 0);
  CHECK(take(&w, &x, &y, &down) && !down);

  printf("test_touch_in: PASS\n");
  return 0;
}
