// core/tests/test_recstream.cpp - port step S8g: the box's incoming channels as block inputs and the card-stream import
// (core/recstream). Order: the preconditions first (box 1 is an A4 in its own folder /.a4; each box's channel mask), then
// a block in each box's slot reading its own box's IN, then the WAVs: both boxes recording a multitrack take at once and
// read back sample-exact from their own folders, a full ring turned into silence with the take's files still the same
// length, the ends (close, FREE, placed again, card errors), the refusals.
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "check.h"
#include "clock/clock.h"
#include "device/a4.h"
#include "device/audio.h"
#include "device/device.h"
#include "generic/generic.h"
#include "hooks.h"
#include "kv/kv.h"
#include "kv/link.h"
#include "platform.h"
#include "proc/proc.h"
#include "rec/rec_wav.h"
#include "recstream/recstream.h"
#include "recstream/rectest.h"
#include "route/route.h"

using namespace core;

static char g_card[64];
static uint64_t g_us = 1000000;
static void advance_ms(uint32_t ms) { g_us += (uint64_t)ms * 1000; host_fake_time(true, g_us); }
static void out0(const uint8_t*, int) {}
static void out1(const uint8_t*, int) {}
static void in1(std::vector<uint8_t> body) {   // a whole 4F message on the second box's transport
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  gen::sysex_link(1, m.data(), (int)m.size());
  for (int i = 0; i < 64 && kv::link::host_step(8); ++i) {}
}
static int poll_all(int max = 100000) {   // the card core's work until idle
  int n = 0;
  while (n < max && recstream::card_poll()) ++n;
  return n;
}
static void finish() {   // past the grace and the flush wait, every stream finished
  for (int k = 0; k < 20; ++k) { advance_ms(recstream::kGraceMs + recstream::kFlushMs); poll_all(); }
}
static std::vector<uint8_t> file(const char* card_rel) {
  std::string p = std::string(g_card) + card_rel;
  FILE* f = fopen(p.c_str(), "rb");
  if (!f) return {};
  std::vector<uint8_t> v;
  int c;
  while ((c = fgetc(f)) != EOF) v.push_back((uint8_t)c);
  fclose(f);
  return v;
}
static bool exists(const char* card_rel) {
  struct stat sb;
  return stat((std::string(g_card) + card_rel).c_str(), &sb) == 0;
}
static int32_t sample(const std::vector<uint8_t>& w, int bits, int ch, uint64_t frame, int c) {
  size_t at = recwav::kHeader + (size_t)(frame * ch + c) * (bits / 8);
  if (bits == 16) return (int16_t)(w[at] | w[at + 1] << 8);
  int32_t v = w[at] | w[at + 1] << 8 | w[at + 2] << 16;
  return v & 0x800000 ? v - 0x1000000 : v;
}
static int32_t q(float x, int bits) {   // recstream's rounding
  float v = x * (bits == 16 ? 32767.0f : 8388607.0f);
  return (int32_t)(v >= 0 ? v + 0.5f : v - 0.5f);
}

// The IN a box sends in block k, frame f, channel c: distinct per box, channel and frame (and within -1..1)
static float in_value(int box, int c, uint64_t frame) {
  return (float)((frame * 7 + (uint64_t)c * 131 + (uint64_t)box * 977) % 2001) / 1000.0f - 1.0f;
}

// A test block: what a recorder blob does, through the same imports a blob calls (scx_rec_*, scx_in_mask, by
// proc::current). It sees b.in, records MAIN L/R as a stereo 24-bit file and IN channel `mono` as a mono 16-bit file.
struct Rec : proc::Proc {
  const char* take = "TAKE1";
  int mono = 2;
  bool arm = false, stop = false, open_late = false;
  int hs = -1, hm = -1;
  unsigned mask = 0;
  float seen[12] = {};       // b.in[c][0] of the last block
  uint64_t frames = 0, taken_s = 0, taken_m = 0;
  bool opened_same_call = false;
  void process(const proc::Block& b) override {
    mask = scx_in_mask();
    for (int c = 0; c < 12; ++c) seen[c] = b.in[c] ? b.in[c][0] : 99.0f;
    if (arm) {
      char n[40];
      snprintf(n, sizeof n, "%s/MAIN", take);
      hs = scx_rec_open(n, 2, 24);
      snprintf(n, sizeof n, "%s/IN%d", take, mono);
      hm = scx_rec_open(n, 1, 16);
      opened_same_call = hs > 0 && hm > 0;
      arm = false;
    }
    if (hs > 0) {
      const float* st[2] = {b.in[0], b.in[1]};
      const float* mo[1] = {b.in[mono]};
      int a = scx_rec_write(hs, st, b.frames), m = scx_rec_write(hm, mo, b.frames);
      if (a >= 0) taken_s += (uint64_t)a;
      if (m >= 0) taken_m += (uint64_t)m;
      frames += (uint64_t)b.frames;
    }
    if (stop && hs > 0) {
      scx_rec_close(hs), scx_rec_close(hm);
      stop = false;
    }
  }
  void set_param(int, int) override {}
  const char* name() const override { return "TREC"; }
};

// one block of box `box`'s audio (32 frames from frame `at`)
static float g_in[2][12][32], g_out[2][12][32];
static void block(int box, uint64_t at, int frames = 32) {
  proc::Block b{};
  for (int c = 0; c < 12; ++c) {
    for (int f = 0; f < frames; ++f) g_in[box][c][f] = in_value(box, c, at + (uint64_t)f), g_out[box][c][f] = 0.0f;
    b.in[c] = g_in[box][c], b.out[c] = g_out[box][c];
  }
  b.frames = frames;
  proc::process(box, b);
}

int main() {
  snprintf(g_card, sizeof g_card, "/tmp/core-recstream-XXXXXX");
  CHECK(mkdtemp(g_card));
  host_set_card(g_card);
  Fs fs;
  CHECK(fs.begin());
  host_fake_time(true, g_us);
  hooks.to_rytm = out0;
  CHECK(kv::link::attach_generic());

  // ---- preconditions: the Rytm on the host link (slot 0, /.rytm), an A4 on the second transport (slot 1, /.a4) ----
  device::rytm_on_usb(true);
  {
    const uint8_t r35[] = {0xF0, 0x7D, 0x52, 0x54, 0x35, 1, 0, 100, 3, 0xF7};
    gen::sysex(r35, (int)sizeof r35);
  }
  device::set_out(1, out1);
  in1({device::kCmdHello, 1, (uint8_t)(device::kIdA4 >> 7), (uint8_t)(device::kIdA4 & 0x7F), device::kProto, 'A', '4'});
  CHECK(device::g_links[1].box == &device::kA4);
  {
    char b0[96], b1[96];
    device::CardScope c0(0);
    const char* p0 = device::state_path("/.rytm/rec/X.wav", b0, sizeof b0);
    CHECK(!strcmp(p0, "/.rytm/rec/X.wav"));
    device::CardScope c1(1);
    const char* p1 = device::state_path("/.rytm/rec/X.wav", b1, sizeof b1);
    CHECK(!strcmp(p1, "/.a4/rec/X.wav"));   // box 1's files go to its own folder
  }
  // each box's incoming channels: the Rytm all 12, the A4 MAIN 0-1, tracks 2-5, INPUT 10-11
  CHECK(route::in_mask_of(nullptr) == 0xFFF && route::in_mask_of(&out::kRytmMk2) == 0xFFF);
  CHECK(route::in_mask_of(device::kA4.audio) == 0xC3F);
  CHECK(route::in_mask(0) == 0xFFF && route::in_mask(1) == 0xC3F);   // box 1's profile set by its hello (core/generic)
  CHECK(route::in_mask(2) == 0 && route::in_mask(-1) == 0);
  CHECK(scx_in_mask() == 0 && scx_rec_open("X", 1, 16) == -1);   // outside a block's process(): refused
  CHECK(!proc::current(nullptr, nullptr));

  // ---- block inputs: a block in each box's slot 1 reads its own box's IN and mask, nothing of the other's ----
  static Rec r0, r1;
  CHECK(proc::register_slot(0, 1, &r0) && proc::register_slot(1, 1, &r1));
  block(0, 0), block(1, 0);
  CHECK(r0.mask == 0xFFF && r1.mask == 0xC3F);
  for (int c = 0; c < 12; ++c) CHECK(r0.seen[c] == in_value(0, c, 0) && r1.seen[c] == in_value(1, c, 0));
  CHECK(r0.seen[0] != r1.seen[0]);
  CHECK(!proc::current(nullptr, nullptr));   // (cleared after the call)

  // ---- refusals before begin(): no ring memory, no stream ----
  r0.arm = true;
  block(0, 32);
  CHECK(r0.hs == -1 && r0.hm == -1 && recstream::stats(0).refused == 2);
  CHECK(!recstream::ready(0) && !recstream::begin(0, nullptr, 1 << 20));
  static uint8_t mem0[4 << 20], mem1[4 << 20];
  CHECK(!recstream::begin(0, mem0, recstream::kMinBytes - 1) && !recstream::begin(2, mem0, sizeof mem0));
  CHECK(recstream::begin(0, mem0, sizeof mem0) && recstream::begin(1, mem1, sizeof mem1));
  CHECK(recstream::ready(0) && recstream::ready(1));

  // ---- both boxes record a take at once: box 0 MAIN + its SD stem (IN 3), box 1 MAIN + its track 1 (IN 2) ----
  r0.mono = 3, r1.mono = 2, r1.take = "TAKE1";
  r0.arm = r1.arm = true;
  uint64_t at = 64;
  const uint64_t start = at;
  for (int k = 0; k < 600; ++k, at += 32) {   // 19 200 frames: 0.4 s, several pieces of the stereo file
    block(0, at), block(1, at);
    if (k % 8 == 0) recstream::card_poll();
    if (k % 50 == 0) advance_ms(1);
  }
  CHECK(r0.opened_same_call && r1.opened_same_call);
  CHECK(recstream::state(0, 1, r0.hs) == recstream::kRecording && recstream::state(1, 1, r1.hm) == recstream::kRecording);
  r0.stop = r1.stop = true;
  block(0, at), block(1, at);
  at += 32;
  CHECK(recstream::state(0, 1, r0.hs) == recstream::kClosing);
  finish();
  CHECK(recstream::state(0, 1, r0.hs) == recstream::kDone && recstream::state(0, 1, r0.hm) == recstream::kDone);
  CHECK(recstream::state(1, 1, r1.hs) == recstream::kDone && recstream::state(1, 1, r1.hm) == recstream::kDone);
  const uint64_t n = at - start;
  CHECK(r0.frames == n && r0.taken_s == n && r0.taken_m == n && r1.frames == n);   // nothing owed: the rings never filled
  {
    std::vector<uint8_t> m0 = file("/.rytm/rec/TAKE1/MAIN.wav"), s0 = file("/.rytm/rec/TAKE1/IN3.wav");
    std::vector<uint8_t> m1 = file("/.a4/rec/TAKE1/MAIN.wav"), t1 = file("/.a4/rec/TAKE1/IN2.wav");
    CHECK(!exists("/.rytm/rec/TAKE1/IN2.wav") && !exists("/.a4/rec/TAKE1/IN3.wav"));   // each box in its own folder only
    CHECK(m0.size() == recwav::kHeader + n * 6 && s0.size() == recwav::kHeader + n * 2);
    CHECK(m1.size() == m0.size() && t1.size() == s0.size());
    CHECK(recwav::ours(m0.data()) == 6 && recwav::ours(s0.data()) == 2 && !recwav::open_ended(m0.data()));
    CHECK(recwav::get32(m0.data() + recwav::kHeader - 4) == n * 6 && recwav::get32(t1.data() + recwav::kHeader - 4) == n * 2);
    CHECK(recwav::get16(m0.data() + 22) == 2 && recwav::get16(m0.data() + 34) == 24 && recwav::get32(m0.data() + 24) == 48000);
    for (uint64_t f = 0; f < n; ++f) {   // sample-exact, each box its own IN
      CHECK(sample(m0, 24, 2, f, 0) == q(in_value(0, 0, start + f), 24) && sample(m0, 24, 2, f, 1) == q(in_value(0, 1, start + f), 24));
      CHECK(sample(s0, 16, 1, f, 0) == q(in_value(0, 3, start + f), 16));
      CHECK(sample(m1, 24, 2, f, 0) == q(in_value(1, 0, start + f), 24) && sample(m1, 24, 2, f, 1) == q(in_value(1, 1, start + f), 24));
      CHECK(sample(t1, 16, 1, f, 0) == q(in_value(1, 2, start + f), 16));
    }
    recstream::View v;
    CHECK(recstream::stream(1, r1.hs & 15, &v) && v.state == recstream::kDone && !strcmp(v.path, "/.rytm/rec/TAKE1/MAIN.wav"));
    CHECK(v.frames == n && v.lost == 0 && v.channels == 2 && v.bits == 24 && v.slot == 1);
    recstream::Stats s = recstream::stats(0);
    CHECK(s.opened == 2 && s.done == 2 && s.failed == 0 && s.lost == 0 && s.bytes == n * 8);
  }

  // ---- the same names again: _2; a full ring turned into silence, the take's two files still the same length ----
  recstream::reset_for_tests();
  static uint8_t small[recstream::kMinBytes];   // 4 KB a ring: 682 stereo 24-bit frames
  CHECK(recstream::begin(0, small, sizeof small));
  r0.arm = true, r0.taken_s = r0.taken_m = r0.frames = 0;
  const uint64_t s2 = at;
  for (int k = 0; k < 100; ++k, at += 32) block(0, at);   // 3 200 frames, no card core: the stereo ring fills
  CHECK(r0.taken_s < r0.frames && r0.taken_m < r0.frames);   // both rings full (4 KB: 682 stereo 24-bit frames, 2 048 mono 16-bit)
  for (int k = 0; k < 40; ++k, at += 32) { block(0, at); poll_all(); advance_ms(recstream::kFlushMs); }   // the card catches up
  r0.stop = true;
  block(0, at);
  at += 32;
  finish();
  {
    const uint64_t n2 = at - s2;
    std::vector<uint8_t> m = file("/.rytm/rec/TAKE1/MAIN_2.wav"), s = file("/.rytm/rec/TAKE1/IN3_2.wav");
    CHECK(m.size() == recwav::kHeader + n2 * 6 && s.size() == recwav::kHeader + n2 * 2);   // same length, every frame there
    recstream::View v;
    CHECK(recstream::stream(0, r0.hs & 15, &v) && v.lost > 0 && v.lost == r0.frames - r0.taken_s && v.frames == n2);
    // the frames the ring took are exact; the lost ones are silence; the rest exact again (after the owed silence)
    uint64_t f = 0, exact = 0, zero = 0;
    for (; f < n2; ++f) {
      int32_t l = sample(m, 24, 2, f, 0);
      if (l == 0 && sample(m, 24, 2, f, 1) == 0) ++zero;   // (silence first: a frame whose IN is 0 counts there too)
      else if (l == q(in_value(0, 0, s2 + f), 24)) ++exact;
    }
    if (!(zero >= v.lost && exact + zero == n2))
      fprintf(stderr, "zero %llu lost %llu exact %llu n2 %llu\n", (unsigned long long)zero, (unsigned long long)v.lost,
              (unsigned long long)exact, (unsigned long long)n2);
    CHECK(zero >= v.lost && exact + zero == n2);
    CHECK(sample(m, 24, 2, 0, 0) == q(in_value(0, 0, s2), 24));
    CHECK(sample(m, 24, 2, n2 - 1, 0) == q(in_value(0, 0, s2 + n2 - 1), 24));   // in time at the end
    CHECK(recstream::stats(0).lost > 0);
  }

  // ---- the block freed: the card side ends its streams after the grace ----
  recstream::reset_for_tests();
  CHECK(recstream::begin(0, mem0, sizeof mem0) && recstream::begin(1, mem1, sizeof mem1));
  r0.take = "FREE", r0.arm = true, r0.frames = 0;
  for (int k = 0; k < 20; ++k, at += 32) block(0, at);
  poll_all();
  proc::clear_slot(0, 1);
  poll_all();   // marks it ending; nothing finished inside the grace
  CHECK(recstream::state(0, 1, r0.hs) == recstream::kClosing);
  finish();
  CHECK(recstream::state(0, 1, r0.hs) == recstream::kDone && recstream::stats(0).ended_gone == 2);
  CHECK(file("/.rytm/rec/FREE/MAIN.wav").size() == recwav::kHeader + 20 * 32 * 6);
  // freed and placed again in the same slot (the same address, as core/dsp builds it): its serial tells
  CHECK(proc::released(0, 1) && proc::register_slot(0, 1, &r0));
  r0.take = "AGAIN", r0.arm = true;
  block(0, at), at += 32;
  poll_all();
  CHECK(recstream::state(0, 1, r0.hs) == recstream::kRecording);
  proc::clear_slot(0, 1);
  CHECK(proc::released(0, 1) && proc::register_slot(0, 1, &r0));
  poll_all();
  CHECK(recstream::state(0, 1, r0.hs) == recstream::kClosing);
  finish();
  CHECK(recstream::state(0, 1, r0.hs) == recstream::kDone && recstream::stats(0).ended_gone == 4);

  // ---- handles: another slot's, another box's and a reused one are not the block's ----
  static Rec r2;
  CHECK(proc::register_slot(0, 2, &r2));
  r0.take = "H", r0.arm = true;
  block(0, at), at += 32;
  CHECK(recstream::state(0, 2, r0.hs) == recstream::kGone && recstream::state(1, 1, r0.hs) == recstream::kGone);
  CHECK(recstream::write(0, 2, r0.hs, nullptr, 0) == -1 && !recstream::close(0, 2, r0.hs));
  const int old = r0.hs;
  r0.stop = true;
  block(0, at), at += 32;
  finish();
  CHECK(recstream::state(0, 1, old) == recstream::kDone);
  r0.take = "H2", r0.arm = true;   // stream reused: the old handle is gone
  for (int k = 0; k < 8; ++k) { block(0, at), at += 32; }
  bool reused = (r0.hs & 15) == (old & 15) || (r0.hm & 15) == (old & 15);
  CHECK(reused && recstream::state(0, 1, old) == recstream::kGone);
  r0.stop = true;
  block(0, at), at += 32;
  finish();

  // ---- refusals: names, channels, bits, no free stream ----
  CHECK(recstream::open(0, 1, "", 1, 16) == -1 && recstream::open(0, 1, "/A", 1, 16) == -1 && recstream::open(0, 1, "A/", 1, 16) == -1);
  CHECK(recstream::open(0, 1, "A/B/C", 1, 16) == -1 && recstream::open(0, 1, "A.WAV", 1, 16) == -1 && recstream::open(0, 1, "../X", 1, 16) == -1);
  CHECK(recstream::open(0, 1, "0123456789012345678901234567890123", 1, 16) == -1);
  CHECK(recstream::open(0, 1, "A", 3, 16) == -1 && recstream::open(0, 1, "A", 1, 8) == -1 && recstream::open(0, 9, "A", 1, 16) == -1);
  int hs[recstream::kStreams];
  for (int i = 0; i < recstream::kStreams; ++i) CHECK((hs[i] = recstream::open(0, 3, "MANY", 1, 16)) > 0);
  CHECK(recstream::open(0, 3, "MANY", 1, 16) == -1);
  CHECK(recstream::open(1, 3, "MANY", 1, 16) > 0);   // box 1's streams are its own
  for (int i = 0; i < recstream::kStreams; ++i) CHECK(recstream::close(0, 3, hs[i]));
  finish();   // (closed before their files opened: each still a header-only WAV)
  CHECK(exists("/.rytm/rec/MANY.wav") && exists("/.rytm/rec/MANY_8.wav") && file("/.rytm/rec/MANY_8.wav").size() == recwav::kHeader);

  // ---- card errors: the file cannot be made (failed), a write fails (failed, the header patched to what was written) ----
  recstream::reset_for_tests();
  CHECK(recstream::begin(0, mem0, sizeof mem0));
  static Rec r3;   // the slot's block (a stream whose slot is empty is ended by the card side)
  CHECK(proc::register_slot(0, 3, &r3));
  host_fail_open("/.rytm/rec/ERR.wav", true);
  int he = recstream::open(0, 3, "ERR", 1, 16);
  poll_all();
  CHECK(recstream::state(0, 3, he) == recstream::kFailed && recstream::stats(0).failed == 1);
  host_fail_open("/.rytm/rec/ERR.wav", false);
  int hw = recstream::open(0, 3, "SHORT", 1, 16);
  poll_all();
  CHECK(recstream::state(0, 3, hw) == recstream::kRecording);
  std::vector<float> ones(40000, 0.5f);
  const float* pl[1] = {ones.data()};
  CHECK(recstream::write(0, 3, hw, pl, 40000) == 40000);   // 80 000 bytes: one whole piece and the rest
  host_short_write(100);
  poll_all();
  CHECK(recstream::state(0, 3, hw) == recstream::kFailed && recstream::stats(0).failed == 2);
  CHECK(recstream::write(0, 3, hw, pl, 10) == -1);
  {
    std::vector<uint8_t> w = file("/.rytm/rec/SHORT.wav");
    CHECK(w.size() >= recwav::kHeader && recwav::ours(w.data()) == 2 && !recwav::open_ended(w.data()));
  }
  host_short_write(-1);

  proc::clear_slot(0, 1), proc::clear_slot(0, 2), proc::clear_slot(0, 3), proc::clear_slot(1, 1);

  // ---- arming on each box's own transport (the Pi wiring's gate block, rectest.h, through scx_transport) ----
  recstream::reset_for_tests();
  CHECK(recstream::begin(0, mem0, sizeof mem0) && recstream::begin(1, mem1, sizeof mem1));
  clock::slot(0).reset(), clock::slot(1).reset();
  CHECK(scx_transport() == 0);   // outside a block's process()
  CHECK((recstream::transport(0) & 0xFF) == clock::kStop && (recstream::transport(1) & 0xFF) == clock::kStop);
  static recstream::TransportRec g0, g1;
  CHECK(proc::released(0, 3) && proc::released(1, 3));
  CHECK(proc::register_slot(0, 3, &g0) && proc::register_slot(1, 3, &g1));
  auto rt = [](int box, uint8_t st) { clock::slot(box).realtime(st, 0, (uint32_t)g_us); };
  for (int k = 0; k < 4; ++k, at += 32) block(0, at), block(1, at);
  CHECK(g0.handle() <= 0 && g1.handle() <= 0);   // both stopped: nothing armed
  rt(0, 0xFA);   // box 0 START: box 0 only
  CHECK((recstream::transport(0) & 0xFF) == clock::kPlay && (recstream::transport(1) & 0xFF) == clock::kStop);
  const uint64_t a0 = at;
  for (int k = 0; k < 10; ++k, at += 32) block(0, at), block(1, at);
  CHECK(g0.handle() > 0 && g1.handle() <= 0);
  rt(1, 0xFA);   // box 1 START
  const uint64_t a1 = at;
  for (int k = 0; k < 10; ++k, at += 32) block(0, at), block(1, at);
  CHECK(g1.handle() > 0);
  rt(0, 0xFC);   // box 0 STOP: box 1 records on
  const uint64_t e0 = at;
  for (int k = 0; k < 10; ++k, at += 32) block(0, at), block(1, at);
  CHECK(g0.handle() <= 0 && g1.handle() > 0);
  rt(1, 0xFC);
  const uint64_t e1 = at;
  block(0, at), block(1, at), at += 32;
  CHECK(g1.handle() <= 0 && g0.takes() == 1 && g1.takes() == 1);
  // a STOP and a START between two blocks: the start count tells, a new take (_2)
  rt(1, 0xFA);
  block(1, at), at += 32;
  rt(1, 0xFC), rt(1, 0xFA);
  const uint64_t a2 = at;
  block(1, at), at += 32;
  rt(1, 0xFC);
  block(1, at), at += 32;
  CHECK(g1.takes() == 3);
  // a box that reports 2D TRANSPORT and no realtime: armed by that (box 0, its clock reset)
  clock::slot(0).reset();
  {
    const uint8_t play[] = {0xF0, 0x7D, 0x52, 0x54, 0x2D, 0x01, 0x01, 0x01, 0, 0, 0, 0, 0xF7};
    const uint8_t stop[] = {0xF0, 0x7D, 0x52, 0x54, 0x2D, 0x01, 0x01, 0x00, 0, 0, 0, 1, 0xF7};
    CHECK(clock::slot(0).sysex(play, (int)sizeof play) && (recstream::transport(0) & 0xFF) == clock::kPlay);
    block(0, at), at += 32;
    CHECK(g0.handle() > 0 && g0.takes() == 2);
    CHECK(clock::slot(0).sysex(stop, (int)sizeof stop));
    block(0, at), at += 32;
    CHECK(g0.handle() <= 0);
  }
  finish();
  {
    std::vector<uint8_t> m0 = file("/.rytm/rec/GATE/MAIN.wav"), m1 = file("/.a4/rec/GATE/MAIN.wav");
    std::vector<uint8_t> m1b = file("/.a4/rec/GATE/MAIN_2.wav"), m1c = file("/.a4/rec/GATE/MAIN_3.wav");
    CHECK(!exists("/.rytm/rec/GATE/MAIN_3.wav") && exists("/.rytm/rec/GATE/MAIN_2.wav"));   // box 0: its two takes only
    CHECK(m0.size() == recwav::kHeader + (e0 - a0) * 6);   // START to STOP, block exact
    CHECK(m1.size() == recwav::kHeader + (e1 - a1) * 6);
    CHECK(m1b.size() == recwav::kHeader + 32 * 6 && m1c.size() == recwav::kHeader + 32 * 6);
    CHECK(sample(m0, 24, 2, 0, 0) == q(in_value(0, 0, a0), 24) && sample(m0, 24, 2, 0, 1) == q(in_value(0, 1, a0), 24));
    CHECK(sample(m1, 24, 2, 0, 0) == q(in_value(1, 0, a1), 24) && sample(m1c, 24, 2, 0, 0) == q(in_value(1, 0, a2), 24));
    CHECK(sample(m1, 24, 2, e1 - a1 - 1, 1) == q(in_value(1, 1, e1 - 1), 24));
  }
  proc::clear_slot(0, 3), proc::clear_slot(1, 3);
  clock::slot(0).reset(), clock::slot(1).reset();
  recstream::reset_for_tests();
  printf("test_recstream: OK\n");
  return 0;
}
