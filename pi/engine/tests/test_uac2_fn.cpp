// pi/engine/tests/test_uac2_fn.cpp - uac2_fn.h: one audio function of the two-box device (S8c part 2). Each function on its
// own box's clock: two functions fed at 48000.0 and 48001.5 Hz, each feedback converges to its own box, the rings stay near
// their targets, no frame crosses functions; the A4's channels picked from the widened block (INPUT L/R on 10-11) and its
// OUT on the box's 0-5; a box away falls back to the timer's silence and comes back.
#include <math.h>
#include <stdio.h>

#include <vector>

#include "check.h"
#include "uac2_fn.h"

using namespace uac2fn;

static const uint64_t kHz = 54000000;   // the Pi 4's generic timer

// a box and the computer around one function, stepped by microframes (125 us)
struct Rig {
  Fn fn;
  double rate;          // the box's frames a second
  double box_frames = 0, host_out = 0;
  int32_t tag;          // every sample the box sends: tag (so frames that cross functions show)
  bool feeding = true;
  unsigned underruns = 0;
  std::vector<int32_t> last_out;   // the box's last OUT frame (12 channels)
  Rig(uint8_t type, double r, int32_t t) : rate(r), tag(t), last_out(12, 0) {
    fn.Setup(type);
  }
};

static Clock At(uint64_t t) { return {t, kHz, (uint64_t)((unsigned __int128)t * (48000u << 16) / kHz)}; }

// one microframe at time t for rig r (frame number uf): the box's blocks, every other microframe the computer's packets
static bool Step(Rig& r, uint64_t t, unsigned uf, bool check_in) {
  const Clock k = At(t);
  bool ok = true;
  double due = r.rate * (double)t / kHz;
  while (r.feeding && r.box_frames + 7 <= due) {   // the box's IN block and its OUT fill, 7 frames each
    int32_t w[7][12];
    for (int f = 0; f < 7; ++f)
      for (int c = 0; c < 12; ++c) w[f][c] = (r.tag + c) << 8;
    r.fn.FromBlock(&w[0][0], 7, k);
    int32_t F[7][12] = {};
    r.fn.ToBox(F, 7, k);
    for (int c = 0; c < 12; ++c) r.last_out[c] = F[6][c];
    r.box_frames += 7;
  }
  if (uf % 2 == 0) {
    uint8_t p[1024];
    unsigned n = r.fn.FillIn(p, k);
    r.fn.InSent();
    unsigned nch = r.fn.InChannels(), frames = n / (3 * nch);
    if (check_in)
      for (unsigned f = 0; f < frames; ++f)
        for (unsigned c = 0; c < nch; ++c) {
          const uint8_t* s = p + 3 * (f * nch + c);
          int32_t v = (int32_t)(((uint32_t)s[0] << 8) | ((uint32_t)s[1] << 16) | ((uint32_t)s[2] << 24)) >> 8;
          if (v != 0 && v != r.tag + r.fn.map().in[c]) ok = false;   // another function's frame, or another channel's
        }
    unsigned fb = r.fn.Feedback(uf & 0x3FFF, k);
    r.host_out += fb / 65536.0;   // the computer sends what the feedback asks
    unsigned out = (unsigned)r.host_out;
    r.host_out -= out;
    uint8_t o[1024];
    unsigned no = r.fn.OutChannels();
    for (unsigned f = 0; f < out; ++f)
      for (unsigned c = 0; c < no; ++c) {
        int32_t v = 1000 + (int32_t)c;   // OUT channel c carries 1000 + c
        o[3 * (f * no + c)] = (uint8_t)v, o[3 * (f * no + c) + 1] = (uint8_t)(v >> 8), o[3 * (f * no + c) + 2] = (uint8_t)(v >> 16);
      }
    r.fn.TakeOut(o, out * no * 3);
  }
  return ok;
}

int main() {
  // the A4's map: its INPUT L/R from the block's 10, 11; its OUT on the box's 0-5
  {
    Map m = map_for(2);
    CHECK(m.nIn == 8 && m.nOut == 6 && m.in[5] == 5 && m.in[6] == 10 && m.in[7] == 11 && m.out[5] == 5);
    Map r = map_for(1), d = map_for(3);
    CHECK(r.nIn == 12 && r.nOut == 12 && r.in[11] == 11 && d.nIn == 12 && d.nOut == 2);
    CHECK(map_for(0).nIn == 0 && map_for(9).nOut == 0);
  }

  // two functions, two clocks: a Rytm at 48000.0 Hz and an A4 at 48001.5 Hz
  Rig a(1, 48000.0, 0x1000), b(2, 48001.5, 0x2000);
  a.fn.SetOutAlt(1), b.fn.SetOutAlt(1);
  a.fn.SetInAlt(1, At(0)), b.fn.SetInAlt(1, At(0));
  bool cross = false;
  const uint64_t uf_ticks = kHz / 8000;
  unsigned uf = 0;
  for (; uf < 8000 * 60; ++uf) {   // 60 s
    uint64_t t = (uint64_t)uf * uf_ticks + 1;
    cross |= !Step(a, t, uf, uf > 8000);
    cross |= !Step(b, t, uf, uf > 8000);
  }
  CHECK(!cross);
  // the feedback: the box's frames a packet (2 microframes) in 16.16, rate / 4000
  double fa = a.fn.stats().fb / 65536.0, fbv = b.fn.stats().fb / 65536.0;
  printf("feedback A %.6f (want %.6f), B %.6f (want %.6f); IN levels %u %u, OUT levels %u %u\n", fa, 48000.0 / 4000, fbv,
         48001.5 / 4000, a.fn.InLevel(), b.fn.InLevel(), a.fn.OutLevel(), b.fn.OutLevel());
  CHECK(fabs(fa - 12.0) < 0.002 && fabs(fbv - 12.000375) < 0.002);
  CHECK(fbv > fa);   // each to its own box
  CHECK(a.fn.OutLevel() > kOutTarget - 10 && a.fn.OutLevel() < kOutTarget + 10);
  CHECK(b.fn.OutLevel() > kOutTarget - 10 && b.fn.OutLevel() < kOutTarget + 10);
  CHECK(a.fn.InLevel() > kInTarget - 10 && a.fn.InLevel() < kInTarget + 10);
  CHECK(b.fn.InLevel() > kInTarget - 10 && b.fn.InLevel() < kInTarget + 10);
  CHECK(a.fn.stats().in_over == 0 && b.fn.stats().in_over == 0);
  // the computer's OUT reached each box on its own channels: the A4's 6 on 0-5, nothing on 6-11
  CHECK(b.last_out[0] == (1000 << 8) && b.last_out[5] == (1005 << 8) && b.last_out[6] == 0 && b.last_out[11] == 0);
  CHECK(a.last_out[11] == (1011 << 8));
  unsigned unders_a = a.fn.stats().out_under, unders_b = b.fn.stats().out_under;
  printf("OUT unders A %u B %u, IN unders A %u B %u\n", unders_a, unders_b, a.fn.stats().in_under, b.fn.stats().in_under);
  CHECK(unders_a <= 1 && unders_b <= 1);   // at most the start

  // the A4 away: its function on the timer with silence (11..13 frames a packet), the Rytm's unchanged
  b.feeding = false;
  unsigned silent = 0, packets = 0;
  for (unsigned i = 0; i < 8000 * 2; ++i, ++uf) {
    uint64_t t = (uint64_t)uf * uf_ticks + 1;
    Step(a, t, uf, true);
    const Clock k = At(t);
    if (uf % 2 == 0 && i > 400) {   // past the 20 ms
      uint8_t p[1024];
      unsigned n = b.fn.FillIn(p, k);
      unsigned frames = n / (3 * 8);
      bool zero = true;
      for (unsigned j = 0; j < n; ++j) zero &= p[j] == 0;
      silent += zero && frames >= 11 && frames <= 13;
      ++packets;
      b.fn.Feedback(uf & 0x3FFF, k);
    }
  }
  CHECK(packets > 7000 && silent == packets);
  CHECK(!b.fn.Source(At((uint64_t)uf * uf_ticks)));
  // the timer's feedback while away: 48 kHz
  CHECK(fabs(b.fn.stats().fb / 65536.0 - 12.0) < 0.01);
  // back: its frames again
  b.feeding = true;
  b.box_frames = 48001.5 * (double)((uint64_t)uf * uf_ticks) / kHz;   // it starts from now
  for (unsigned i = 0; i < 8000; ++i, ++uf) {
    uint64_t t = (uint64_t)uf * uf_ticks + 1;
    Step(b, t, uf, true);
  }
  CHECK(b.fn.Source(At((uint64_t)uf * uf_ticks)));
  {
    uint8_t p[1024];
    unsigned n = b.fn.FillIn(p, At((uint64_t)uf * uf_ticks));
    int32_t v = (int32_t)(((uint32_t)p[3 * 6] << 8) | ((uint32_t)p[3 * 6 + 1] << 16) | ((uint32_t)p[3 * 6 + 2] << 24)) >> 8;
    CHECK(n > 0 && v == 0x2000 + 10);   // INPUT L is the block's channel 10
  }
  // uac2lr's alt 2: MAIN L/R only
  b.fn.SetInAlt(2, At((uint64_t)uf * uf_ticks));
  {
    uint8_t p[1024];
    unsigned n = b.fn.FillIn(p, At((uint64_t)uf * uf_ticks));
    CHECK(n % 6 == 0 && n / 6 >= 11 && n / 6 <= 13);
  }
  // :mac=off: OUT taken, not added
  {
    Fn f;
    f.Setup(2);
    f.SetOutAlt(1);
    uint8_t o[6 * 3 * 60] = {};
    for (unsigned i = 0; i < sizeof o; i += 3) o[i] = 0x10;
    f.TakeOut(o, sizeof o);
    f.SetMac(false);
    int32_t F[7][12] = {};
    f.ToBox(F, 7, At(1));
    bool zero = true;
    for (auto& r : F)
      for (int32_t v : r) zero &= v == 0;
    CHECK(zero && f.OutLevel() == 60 - 7);
  }
  printf("test_uac2_fn: PASS\n");
  return 0;
}
