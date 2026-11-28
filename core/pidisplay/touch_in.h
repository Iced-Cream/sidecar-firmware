// core/pidisplay/touch_in.h - the Pi display's touch input before core/pidisplay (S8k): raw touch values to panel pixels,
// the DSI firmware buffer's coordinates to panel pixels, and the hand-over of one finger from the core that gets the
// touches (the USB IRQ, core 0) to the control core through aligned words. Header only and without Circle, so
// pi/engine/pi_display.cpp and core/tests/test_touch_in.cpp use the same code (as pi/ui/dsi_rotate.h was).
#pragma once
#include <stdint.h>

#include "pidisplay/touch_cal.h"

namespace core {
namespace pidisplay {
namespace touchin {

// Raw -> panel pixels (w x h), clamped: the 4-point calibration when there is one (touchcal=), else the USB descriptor's
// logical maxima when known, else auto: raw = pixels until a value at or past the panel's size shows a 12-bit (4095) or,
// past 4095, a 15-bit (32767) range; *raw_max keeps what was seen (0 at first).
struct RawMap {
  int w, h;
  const touch_cal_t* cal;   // null: none
  unsigned log_max_x, log_max_y;   // 0: not known
  unsigned raw_max;                // auto's state
};
inline void map_raw(RawMap* m, unsigned rx, unsigned ry, int* x, int* y) {
  if (m->cal) {
    touch_cal_map(m->cal, rx, ry, m->w, m->h, x, y);
    return;
  }
  unsigned x1 = (unsigned)m->w - 1, y1 = (unsigned)m->h - 1;
  if (m->log_max_x && m->log_max_y) {
    x1 = m->log_max_x, y1 = m->log_max_y;
  } else {
    if (m->raw_max < 32767 && (rx >= (unsigned)m->w || ry >= (unsigned)m->h))
      m->raw_max = (rx > 4095 || ry > 4095) ? 32767 : 4095;
    if (m->raw_max) x1 = y1 = m->raw_max;
  }
  long vx = (long)rx * (m->w - 1) / (long)x1, vy = (long)ry * (m->h - 1) / (long)y1;
  *x = vx < 0 ? 0 : vx >= m->w ? m->w - 1 : (int)vx;
  *y = vy < 0 ? 0 : vy >= m->h ? m->h - 1 : (int)vy;
}

// The official 7" display's firmware touch buffer (800 x 480 whatever the frame buffer's size), inverted per axis
// (dsitouch_inv: bit 0 x, bit 1 y), to panel pixels
constexpr unsigned kDsiW = 800, kDsiH = 480;
inline void map_dsi(unsigned px, unsigned py, unsigned inv, int w, int h, int* x, int* y) {
  unsigned ux = px < kDsiW ? px : kDsiW - 1, uy = py < kDsiH ? py : kDsiH - 1;
  if (inv & 1) ux = kDsiW - 1 - ux;
  if (inv & 2) uy = kDsiH - 1 - uy;
  *x = (int)(ux * (unsigned)w / kDsiW);
  *y = (int)(uy * (unsigned)h / kDsiH);
}

// One finger from one producer core to one consumer core. The producer writes the pointer (pressed << 31 | y << 16 | x),
// counts presses and bumps a sequence per event; the consumer reads the newest state. A press and release that both
// land between two reads still come out as a down and an up (the press count moved, the pointer is up).
struct Words {
  uint32_t pointer, seq, downs;   // the producer's (read with __atomic loads)
  uint32_t read_seq, read_downs;  // the consumer's
  bool tap_up;                    // the consumer owes the release of such a tap
};
enum Ev { kDown, kMove, kUp };
inline void put(Words* w, Ev e, int x, int y) {
  uint32_t old = __atomic_load_n(&w->pointer, __ATOMIC_RELAXED);
  if (e == kUp) {
    __atomic_store_n(&w->pointer, old & 0x7FFF7FFFu, __ATOMIC_RELAXED);   // released where it was
  } else {
    __atomic_store_n(&w->pointer, 1u << 31 | (uint32_t)(y & 0x7FFF) << 16 | (uint32_t)(x & 0x7FFF), __ATOMIC_RELAXED);
    if (e == kDown) __atomic_store_n(&w->downs, __atomic_load_n(&w->downs, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
  }
  __atomic_store_n(&w->seq, __atomic_load_n(&w->seq, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);
}
// the next event for core/pidisplay::touch; false: nothing new
inline bool take(Words* w, int* x, int* y, bool* down) {
  if (w->tap_up) {
    uint32_t p = __atomic_load_n(&w->pointer, __ATOMIC_RELAXED);
    *x = (int)(p & 0x7FFF), *y = (int)((p >> 16) & 0x7FFF), *down = false;
    w->tap_up = false;
    return true;
  }
  uint32_t s = __atomic_load_n(&w->seq, __ATOMIC_ACQUIRE);
  if (s == w->read_seq) return false;
  w->read_seq = s;
  uint32_t p = __atomic_load_n(&w->pointer, __ATOMIC_RELAXED), d = __atomic_load_n(&w->downs, __ATOMIC_RELAXED);
  *x = (int)(p & 0x7FFF), *y = (int)((p >> 16) & 0x7FFF);
  bool now_down = (p >> 31) != 0;
  if (!now_down && d != w->read_downs) {   // pressed and released between two reads: the press first
    w->read_downs = d;
    w->tap_up = true;
    *down = true;
    return true;
  }
  w->read_downs = d;
  *down = now_down;
  return true;
}

}  // namespace touchin
}  // namespace pidisplay
}  // namespace core
