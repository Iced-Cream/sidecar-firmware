// core/tests/test_dsp.cpp - the DSP library and its graphs (core/dsp): PLACE / FREE / INFO through the host link, the
// refusals, graphs of blocks joined by route points and run in graph order (as pi/engine/audio_return.cpp runs them),
// params through the lock service (target = the slot), FREE's fade and release, the HELLO, and each primitive's
// behaviour: identity at its defaults where it has one, delay times, feedback that stays bounded, filters, no NaN.
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#include "check.h"
#include "dsp/blocks.h"
#include "dsp/dsp.h"
#include "dsp/poly.h"
#include "dsp/clfo.h"
#include "clock/clock.h"
#include "core_port.h"
#include "dsp/gen.h"
#include "dsp/grain.h"
#include "dsp/wtosc.h"
#include "dsp/midiout.h"
#include "usbaout/usbaout.h"
#include "device/device.h"
#include "devmidi/devmidi.h"
#include <chrono>
#include "hooks.h"
#include "kv/link.h"
#include "locks/locks.h"
#include "proc/proc.h"
#include "route/route.h"

using namespace core;
namespace core { void slot_gone(int slot); }

static std::vector<std::vector<uint8_t>> g_out;
static void capture(const uint8_t* m, int n) { g_out.emplace_back(m, m + n); }

static bool send(std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54, 0x51, 1};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  return kv::link::from_host(m.data(), (int)m.size());
}
static std::vector<std::vector<uint8_t>> answers() {
  g_out.clear();
  kv::link::host_step(16);
  return g_out;
}
// PLACE: the slot (>= 0) or -code
static int place(int seq, int owner, int slot, const char* name) {
  std::vector<uint8_t> b = {0x30, (uint8_t)seq, (uint8_t)owner, (uint8_t)slot};
  for (const char* p = name; *p; ++p) b.push_back((uint8_t)*p);
  send(b);
  auto a = answers();
  CHECK(a.size() == 1 && a[0].size() == 11);
  if (a[0][6] == 0x70) { CHECK(a[0][7] == seq && a[0][8] == owner); return a[0][9]; }
  CHECK(a[0][6] == 0x71);
  return -a[0][9];
}
static int rt(int seq, int owner, int src, int dst, int gain) {
  send({0x20, (uint8_t)seq, (uint8_t)owner, (uint8_t)src, (uint8_t)dst, (uint8_t)(gain >> 7), (uint8_t)(gain & 0x7F)});
  auto a = answers();
  CHECK(a.size() == 1);
  return a[0][6] == 0x60 ? a[0][9] : -a[0][9];
}
// the lock service: set `set` on track 1 for slot `slot`, params first..first+n-1, then BASE values
static void base(int set, int slot, int first, std::vector<int> v) {
  CHECK(send({0x10, (uint8_t)set, 1, (uint8_t)slot, (uint8_t)first, (uint8_t)v.size()}));
  std::vector<uint8_t> b = {0x11, (uint8_t)set, 0, (uint8_t)v.size()};
  for (int x : v) b.push_back((uint8_t)(x >> 7)), b.push_back((uint8_t)(x & 0x7F));
  CHECK(send(b));
}

// one engine block as audio_return.cpp runs it: IN (12 channels, the given frames) -> OUT
static float g_in[12][256], g_o[12][256];
static float g_si[route::kSlotChans][256], g_so[route::kSlotChans][256];
static void block(int n) {
  static float* si[route::kSlotChans];
  static float* so[route::kSlotChans];
  for (int k = 0; k < route::kSlotChans; ++k) si[k] = g_si[k], so[k] = g_so[k];
  proc::Block b{};
  for (int c = 0; c < 12; ++c) b.in[c] = g_in[c], b.out[c] = g_o[c];
  for (int c = 0; c < 12; ++c) for (int f = 0; f < n; ++f) g_o[c][f] = 0.0f;
  for (int k = 0; k < route::kSlotChans; ++k) for (int f = 0; f < n; ++f) g_si[k][f] = g_so[k][f] = 0.0f;
  b.frames = n;
  route::process_in(0, b.in, b.out, si, n);
  proc::begin(0);
  uint8_t order[route::kSlots];
  route::order(0, order);
  for (int i = 0; i < route::kSlots; ++i) {
    proc::run(0, order[i], b, si, so);
    route::process_slot(0, order[i], so, b.out, si, n);
  }
  proc::end(0);
  route::end_block(0, n);
}
// box b's block, the same as block() (its own route, slots and order; S8f's per-box checks)
static void block_box(int box, int n) {
  static float* si[route::kSlotChans];
  static float* so[route::kSlotChans];
  for (int k = 0; k < route::kSlotChans; ++k) si[k] = g_si[k], so[k] = g_so[k];
  proc::Block b{};
  for (int c = 0; c < 12; ++c) b.in[c] = g_in[c], b.out[c] = g_o[c];
  for (int c = 0; c < 12; ++c) for (int f = 0; f < n; ++f) g_o[c][f] = 0.0f;
  for (int k = 0; k < route::kSlotChans; ++k) for (int f = 0; f < n; ++f) g_si[k][f] = g_so[k][f] = 0.0f;
  b.frames = n;
  route::process_in(box, b.in, b.out, si, n);
  proc::begin(box);
  uint8_t order[route::kSlots];
  route::order(box, order);
  for (int i = 0; i < route::kSlots; ++i) {
    proc::run(box, order[i], b, si, so);
    route::process_slot(box, order[i], so, b.out, si, n);
  }
  proc::end(box);
  route::end_block(box, n);
}
static void quiet_in() { memset(g_in, 0, sizeof g_in); }

// a primitive on its own, outside any graph: n frames of x through it (stereo, the same on both sides)
static std::vector<float> run_block(proc::Proc& p, const std::vector<float>& x, int side = 0) {
  std::vector<float> y(x.size());
  static float in[2][64], out[2][64];
  proc::Block b{};
  b.sin[0] = in[0]; b.sin[1] = in[1]; b.sout[0] = out[0]; b.sout[1] = out[1];
  for (size_t at = 0; at < x.size(); at += 64) {
    int n = (int)(x.size() - at < 64 ? x.size() - at : 64);
    for (int f = 0; f < n; ++f) in[0][f] = in[1][f] = x[at + f];
    b.frames = n;
    p.process(b);
    for (int f = 0; f < n; ++f) y[at + f] = out[side][f];
  }
  return y;
}
static float peak(const std::vector<float>& y, size_t from = 0, size_t to = 0) {
  float m = 0.0f;
  for (size_t i = from; i < (to ? to : y.size()); ++i) {
    CHECK(std::isfinite(y[i]));
    m = std::fmax(m, std::fabs(y[i]));
  }
  return m;
}
static float rms(const std::vector<float>& y, size_t from, size_t to) {
  double s = 0;
  for (size_t i = from; i < to; ++i) s += (double)y[i] * y[i];
  return (float)std::sqrt(s / (double)(to - from));
}
static std::vector<float> sine(float hz, size_t n, float a = 0.5f) {
  std::vector<float> x(n);
  for (size_t i = 0; i < n; ++i) x[i] = a * std::sin(2.0f * dsp::kPi * hz * (float)i / dsp::kRate);
  return x;
}
static std::vector<float> noise(size_t n, float a = 0.5f) {
  std::vector<float> x(n);
  uint32_t s = 12345;
  for (size_t i = 0; i < n; ++i) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; x[i] = a * ((float)(s >> 8) / 8388608.0f - 1.0f); }
  return x;
}

static void test_primitives() {
  alignas(64) static uint8_t mem[dsp::kSlotBytes];
  // each block fits a slot
  for (int i = 0; i < dsp::library_size(); ++i) CHECK(dsp::library(i)->bytes <= dsp::kSlotBytes);

  // SHAPER and WIDTH at their defaults: the identity
  {
    proc::Proc* p = dsp::find("SHAPER")->make(mem, nullptr);
    auto x = noise(4096), y = run_block(*p, x);
    for (size_t i = 0; i < x.size(); ++i) CHECK(std::fabs(y[i] - x[i]) < 1e-6f);
    p->~Proc();
    p = dsp::find("WIDTH")->make(mem, nullptr);
    y = run_block(*p, x);
    for (size_t i = 0; i < x.size(); ++i) CHECK(std::fabs(y[i] - x[i]) < 1e-5f);
    p->~Proc();
  }
  // DELAY: an impulse comes back after TIME; with FEEDBACK 0 once, with FEEDBACK it repeats, quieter each time
  {
    auto* d = (dsp::Delay*)dsp::find("DELAY")->make(mem, nullptr);
    // TIME for 10 ms: expmap(v, 0.05, 2000) = 10 -> v = 16383 * ln(200) / ln(40000)
    int v = (int)std::lround(16383.0 * std::log(10.0 / 0.05) / std::log(2000.0 / 0.05));
    d->set_param(0, v);
    d->set_param(1, 0);
    // the time smoother starts at the default: let it settle on silence first
    run_block(*d, std::vector<float>(48000, 0.0f));
    std::vector<float> x(4800, 0.0f);
    x[0] = 1.0f;
    auto y = run_block(*d, x);
    int at = 0;
    for (int i = 1; i < (int)y.size(); ++i) if (std::fabs(y[i]) > std::fabs(y[at])) at = i;
    CHECK(std::abs(at - 480) <= 1 && std::fabs(y[at]) > 0.5f);
    CHECK(peak(y, 600, 4800) < 1e-6f);   // no repeat with FEEDBACK 0
    d->set_param(1, 8192);               // FEEDBACK ~ 0.5
    run_block(*d, std::vector<float>(48000, 0.0f));
    y = run_block(*d, x);
    CHECK(peak(y, 470, 490) > 0.5f && peak(y, 950, 970) > 0.2f && peak(y, 950, 970) < peak(y, 470, 490));
    // at full FEEDBACK and full DRIVE, loud noise for 5 s: bounded, finite
    d->set_param(1, 16383);
    d->set_param(4, 16383);
    y = run_block(*d, noise(240000, 1.0f));
    CHECK(peak(y) < 4.01f);
    // a tail left alone decays to (almost) nothing with FEEDBACK at 0.5 and damping
    d->set_param(1, 8192);
    d->set_param(4, 0);
    d->set_param(2, 4000);
    y = run_block(*d, std::vector<float>(96000, 0.0f));
    CHECK(peak(y, 90000, 96000) < 1e-3f);
    d->~Delay();
  }
  // FILTER: LP at 1 kHz takes a 10 kHz sine down by more than 30 dB and leaves 100 Hz alone; HP the other way round
  {
    proc::Proc* f = dsp::find("FILTER")->make(mem, nullptr);
    int v = (int)std::lround(16383.0 * std::log(1000.0 / 20.0) / std::log(20000.0 / 20.0));
    f->set_param(1, v);
    run_block(*f, std::vector<float>(4800, 0.0f));   // (the cutoff smoother settles)
    auto hi = run_block(*f, sine(10000, 9600)), lo = run_block(*f, sine(100, 9600));
    CHECK(20 * std::log10(rms(hi, 4800, 9600) / (0.5f / std::sqrt(2.0f))) < -30.0f);
    CHECK(std::fabs(20 * std::log10(rms(lo, 4800, 9600) / (0.5f / std::sqrt(2.0f)))) < 0.5f);
    f->set_param(0, 16383 / 4 + 1);   // HP
    hi = run_block(*f, sine(10000, 9600));
    lo = run_block(*f, sine(100, 9600));
    CHECK(std::fabs(20 * std::log10(rms(hi, 4800, 9600) / (0.5f / std::sqrt(2.0f)))) < 0.5f);
    CHECK(20 * std::log10(rms(lo, 4800, 9600) / (0.5f / std::sqrt(2.0f))) < -30.0f);
    // full resonance and drive on loud noise: finite
    f->set_param(2, 16383);
    f->set_param(3, 16383);
    peak(run_block(*f, noise(48000, 1.0f)));
    f->~Proc();
  }
  // SHAPER: CLIP with drive keeps within +-LEVEL x 2; BITS 1 gives two levels; RATE holds samples
  {
    proc::Proc* s = dsp::find("SHAPER")->make(mem, nullptr);
    s->set_param(1, 16383);
    CHECK(peak(run_block(*s, noise(4800, 1.0f))) <= 1.0f + 1e-6f);
    s->set_param(1, 0);
    s->set_param(2, 0);   // 1 bit
    auto y = run_block(*s, sine(100, 4800, 0.9f));
    for (float v : y) CHECK(std::fabs(v) < 1e-6f || std::fabs(std::fabs(v) - 1.0f) < 1e-6f);
    s->set_param(2, 16383);
    s->set_param(3, 0);   // 100 Hz: each value held ~480 samples
    y = run_block(*s, noise(4800));
    int changes = 0;
    for (size_t i = 1; i < y.size(); ++i) changes += y[i] != y[i - 1];
    CHECK(changes >= 8 && changes <= 12);
    s->~Proc();
  }
  // MOD: RING at depth 1 on DC gives the oscillator (mean ~0); AMP at depth 0 is the identity
  {
    proc::Proc* m = dsp::find("MOD")->make(mem, nullptr);
    auto y = run_block(*m, std::vector<float>(48000, 0.5f));
    double mean = 0;
    for (float v : y) mean += v;
    CHECK(std::fabs(mean / 48000.0) < 0.01 && peak(y) > 0.49f);
    m->set_param(0, 16383);
    m->set_param(2, 0);
    auto x = noise(4800);
    y = run_block(*m, x);
    for (size_t i = 0; i < x.size(); ++i) CHECK(std::fabs(y[i] - x[i]) < 1e-6f);
    m->~Proc();
  }
}

// TRIG's receiver: a block that keeps the note events it is given (added to the library as a shipped block is)
struct NoteRec : proc::Proc {
  std::vector<std::vector<int>> got;
  void process(const proc::Block&) override {}
  void set_param(int k, int v) override { got.push_back({-1, k, v}); }
  void midi(int src, uint8_t st, uint8_t d1, uint8_t d2) override { got.push_back({src, st, d1, d2}); }
  const char* name() const override { return "NOTEREC"; }
};
static proc::Proc* make_rec(void* mem, const void*) { return new (mem) NoteRec(); }
static const dsp::ParamInfo kRecP[] = {{"A", 0}, {"B", 0}, {"C", 0}, {"D", 0}};
static const dsp::BlockInfo kRecInfo{"NOTEREC", 4, kRecP, sizeof(NoteRec), make_rec};

static void test_trig() {
  CHECK(dsp::add_block(&kRecInfo));
  CHECK(place(60, 7, 2, "NOTEREC") == 2);
  CHECK(place(61, 7, 3, "NOTEREC") == 3);
  NoteRec* r3 = static_cast<NoteRec*>(proc::slot(0, 2));
  NoteRec* r4 = static_cast<NoteRec*>(proc::slot(0, 3));
  uint32_t t0 = dsp::stats(0).trigs, bad0 = dsp::stats(0).ops_bad;
  // a trig (note 60, vel 100, block 0x12345) and a release to slot 2 (r3); a vel 0 trig arrives as 1
  CHECK(send({0x37, 7, 2, 0, 60, 100, 0x00, 0x04, 0x46, 0x45}));
  CHECK(send({0x37, 7, 2, 1, 60, 0, 0, 0, 0, 1}));
  CHECK(send({0x37, 7, 2, 0, 62, 0, 0, 0, 0, 2}));
  CHECK(answers().empty());                      // no answer
  CHECK(r3->got.empty());                         // render side: on the next block
  block(64);
  CHECK(r3->got.size() == 3 && r4->got.empty());
  CHECK((r3->got[0] == std::vector<int>{proc::kSrcBox, 0x90, 60, 100}));
  CHECK((r3->got[1] == std::vector<int>{proc::kSrcBox, 0x80, 60, 0}));
  CHECK((r3->got[2] == std::vector<int>{proc::kSrcBox, 0x90, 62, 1}));
  CHECK(dsp::stats(0).trigs == t0 + 3 && dsp::stats(0).last_blk == 2);
  // dropped: another owner's slot, an empty slot, a bad kind, a short message
  CHECK(!send({0x37, 8, 2, 0, 60, 100, 0, 0, 0, 0}));
  CHECK(!send({0x37, 7, 9, 0, 60, 100, 0, 0, 0, 0}));
  CHECK(!send({0x37, 7, 2, 2, 60, 100, 0, 0, 0, 0}));
  CHECK(!send({0x37, 7, 2, 0, 60, 100}));
  block(64);
  CHECK(r3->got.size() == 3 && dsp::stats(0).ops_bad == bad0 + 4 && dsp::stats(0).trigs == t0 + 3);
  // a trig with its knob values (params 1..2 = 300, 16383): set before the note, in the same block
  r3->got.clear();
  CHECK(send({0x37, 7, 2, 0, 48, 90, 0, 0, 0, 3, 1, 2, 300 >> 7, 300 & 0x7F, 0x7F, 0x7F}));
  // PARAM: params 0..3 straight to the block
  CHECK(send({0x38, 7, 2, 0, 4, 0, 1, 0, 2, 0, 3, 0, 4}));
  block(64);
  CHECK(r3->got.size() == 7);
  CHECK((r3->got[0] == std::vector<int>{-1, 1, 300}) && (r3->got[1] == std::vector<int>{-1, 2, 16383}));
  CHECK((r3->got[2] == std::vector<int>{proc::kSrcBox, 0x90, 48, 90}));
  CHECK((r3->got[3] == std::vector<int>{-1, 0, 1}) && (r3->got[6] == std::vector<int>{-1, 3, 4}));
  CHECK(dsp::stats(0).params == 1);
  // dropped whole: params past the block's 4, a tail with the wrong length, another owner's PARAM
  bad0 = dsp::stats(0).ops_bad;
  CHECK(!send({0x37, 7, 2, 0, 48, 90, 0, 0, 0, 3, 3, 2, 0, 1, 0, 1}));
  CHECK(!send({0x37, 7, 2, 0, 48, 90, 0, 0, 0, 3, 0, 2, 0, 1}));
  CHECK(!send({0x38, 8, 2, 0, 1, 0, 1}));
  CHECK(!send({0x38, 7, 2, 2, 3, 0, 1, 0, 1, 0, 1}));
  block(64);
  CHECK(r3->got.size() == 7 && dsp::stats(0).ops_bad == bad0 + 4);
  send({0x31, 7, 0x7F});
  for (int i = 0; i < 4; ++i) { block(128); answers(); }
  CHECK(dsp::stats(0).used == 0);
  dsp::remove_block(&kRecInfo);
}

// OSC, NOISE, ENV (core/dsp/gen.h) on their own
static void test_gen() {
  // OSC: note 69 is 440 Hz (a sine, WAV 0): ~880 zero crossings a second; a saw and a pulse stay bounded
  {
    dsp::Osc o;
    o.set_param(1, 0);
    o.midi(proc::kSrcBox, 0x90, 69, 100);
    std::vector<float> y = run_block(o, std::vector<float>(48000, 0.0f));
    int z = 0;
    for (size_t i = 1; i < y.size(); ++i) z += (y[i - 1] < 0.0f) != (y[i] < 0.0f);
    CHECK(std::abs(z - 880) <= 4 && peak(y) > 0.9f && peak(y) < 1.1f);
    o.set_param(1, 85 * 64);
    CHECK(peak(run_block(o, std::vector<float>(4800, 0.0f))) < 1.3f);
    o.set_param(1, 127 * 64);
    o.set_param(6, 127 * 64);   // SUB
    CHECK(peak(run_block(o, std::vector<float>(4800, 0.0f))) < 2.4f);
    // TUN +12: an octave up
    o.set_param(1, 0); o.set_param(6, 0); o.set_param(2, 76 * 64);
    y = run_block(o, std::vector<float>(48000, 0.0f));
    z = 0;
    for (size_t i = 1; i < y.size(); ++i) z += (y[i - 1] < 0.0f) != (y[i] < 0.0f);
    CHECK(std::abs(z - 1760) <= 6);
    // LEV 0, THRU 127: the input as it is
    o.set_param(0, 0); o.set_param(7, 127 * 64);
    std::vector<float> x = sine(1000.0f, 960);
    y = run_block(o, x);
    float d = 0.0f;
    for (size_t i = 0; i < x.size(); ++i) d = std::fmax(d, std::fabs(y[i] - x[i]));
    CHECK(d < 1e-3f);
  }
  // NOISE: white is loud, dark has less high end than white; THRU passes the input
  {
    dsp::Noise n;
    n.set_param(2, 0);
    std::vector<float> w = run_block(n, std::vector<float>(48000, 0.0f));
    CHECK(rms(w, 0, w.size()) > 0.3f && peak(w) <= 1.01f);
    auto hf = [](const std::vector<float>& y) { double s = 0; for (size_t i = 1; i < y.size(); ++i) s += std::fabs(y[i] - y[i - 1]); return s; };
    n.set_param(1, 0);
    std::vector<float> dk = run_block(n, std::vector<float>(48000, 0.0f));
    CHECK(hf(dk) < 0.2 * hf(w) && peak(dk) < 4.0f);
    n.set_param(0, 0); n.set_param(2, 127 * 64);
    std::vector<float> x = sine(500.0f, 960);
    std::vector<float> y = run_block(n, x);
    float d = 0.0f;
    for (size_t i = 0; i < x.size(); ++i) d = std::fmax(d, std::fabs(y[i] - x[i]));
    CHECK(d < 1e-3f);
  }
  // ENV: silent before a note (VCA all), a hit rises to the input's level and falls; ctl(0) follows
  {
    dsp::Env e;
    std::vector<float> one(4800, 0.5f);
    CHECK(peak(run_block(e, one)) < 1e-6f && e.ctl(0) == 0.0f);
    e.midi(proc::kSrcBox, 0x90, 60, 127);
    std::vector<float> y = run_block(e, std::vector<float>(64, 0.5f));
    CHECK(peak(y) > 0.45f && e.ctl(0) > 0.5f);
    y = run_block(e, std::vector<float>(96000, 0.5f));
    CHECK(y.back() < 1e-3f && e.ctl(0) < 1e-3f);
    // ADSR: held at SUS until the note off, then released
    e.set_param(4, 1 * 64); e.set_param(2, 64 * 64); e.set_param(1, 0);
    e.midi(proc::kSrcBox, 0x90, 60, 127);
    y = run_block(e, std::vector<float>(48000, 1.0f));
    CHECK(std::fabs(y.back() - 64.0f / 127.0f) < 0.01f);
    e.midi(proc::kSrcBox, 0x80, 60, 0);
    y = run_block(e, std::vector<float>(96000, 1.0f));
    CHECK(y.back() < 1e-3f);
    // VEL all: a soft note's hit is lower
    e.set_param(4, 0); e.set_param(6, 127 * 64);
    e.midi(proc::kSrcBox, 0x90, 60, 32);
    run_block(e, std::vector<float>(64, 1.0f));
    CHECK(e.ctl(0) > 0.1f && e.ctl(0) < 0.3f);
    // VCA 0: the input passes, the envelope is only ctl
    e.set_param(5, 0);
    y = run_block(e, std::vector<float>(64, 0.5f));
    CHECK(std::fabs(y.back() - 0.5f) < 1e-6f);
  }
  // GRAIN (upstream GRANULAR's note) on its input: a held note plays a cloud of the input; released, it ends (done)
  // and is silent; FREEZE keeps the last audio sounding; a pool-less PAD plays without any input
  {
    alignas(64) static uint8_t gm[dsp::kSlotBytes];
    memset(gm, 0, sizeof gm);
    auto* g = (dsp::Grain*)dsp::find("GRAIN")->make(gm, nullptr);
    CHECK(dsp::find("GRAIN")->bytes == dsp::Grain::bytes() && dsp::Grain::bytes() <= dsp::kSlotBytes);
    std::vector<float> y = run_block(*g, sine(440.0f, 48000));
    CHECK(peak(y) == 0.0f && g->done());   // no note: nothing
    g->midi(proc::kSrcBox, 0x90, 60, 100);
    y = run_block(*g, sine(440.0f, 48000));
    CHECK(rms(y, 24000, 48000) > 0.05f && peak(y) < 2.0f && g->grains() > 0 && g->ctl(0) > 0.99f);
    g->set_param(11, 127 * 64);   // FREEZE: the ring keeps the sine
    y = run_block(*g, std::vector<float>(48000, 0.0f));
    CHECK(rms(y, 24000, 48000) > 0.05f);
    g->set_param(11, 0);
    y = run_block(*g, std::vector<float>(48000, 0.0f));   // thawed: the ring fills with silence
    CHECK(rms(y, 40000, 48000) < 1e-4f);
    g->midi(proc::kSrcBox, 0x80, 60, 0);
    g->set_param(10, 20 * 64);   // REL ~4 ms
    run_block(*g, std::vector<float>(4800, 0.0f));
    CHECK(g->done() && g->grains() == 0);
    g->set_param(1, 126 * 64);   // PAD
    g->midi(proc::kSrcBox, 0x90, 60, 100);
    y = run_block(*g, std::vector<float>(48000, 0.0f));
    CHECK(rms(y, 12000, 48000) > 0.05f && peak(y) < 2.0f);
    g->set_param(6, 127 * 64); g->set_param(7, 127 * 64); g->set_param(3, 127 * 64); g->set_param(8, 127 * 64);
    y = run_block(*g, std::vector<float>(48000, 0.0f));
    CHECK(peak(y) < 4.0f && rms(y, 12000, 48000) > 0.01f);
    static_cast<proc::Proc*>(g)->~Proc();   // (through the base: clang refuses ~Proc on a Grain*)
  }
  // WTOSC (upstream's tables): built once; 375 Hz (C4 + 6.2318 semitones) repeats every 128 samples; every table
  // bounded; POS changes the wave; a high note stays finite and bounded (the mip levels)
  {
    auto t0 = std::chrono::steady_clock::now();
    static dsp::WtOsc o;
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    printf("test_dsp: WTOSC tables built in %.0f ms\n", ms);
    CHECK(dsp::wt_table(0) && dsp::wt_table(5) && !dsp::wt_table(6));
    o.set_param(7, 70 * 64);
    o.set_param(8, (int)std::lround((64.0 + 0.2318 * 64.0) * 64.0));
    std::vector<float> y = run_block(o, std::vector<float>(4800, 0.0f));
    float d = 0.0f;
    for (size_t i = 1000; i + 128 < y.size(); ++i) d = std::fmax(d, std::fabs(y[i] - y[i + 128]));
    CHECK(d < 0.02f && peak(y) > 0.3f);
    for (int tb = 0; tb < 6; ++tb) {
      o.set_param(1, tb * 64);
      for (int pos : {0, 64, 127}) {
        o.set_param(2, pos * 64);
        CHECK(peak(run_block(o, std::vector<float>(2400, 0.0f)), 1200) < 1.05f);
      }
    }
    o.set_param(1, 0);
    o.set_param(2, 0);
    std::vector<float> a0 = run_block(o, std::vector<float>(4800, 0.0f));
    o.set_param(2, 127 * 64);
    std::vector<float> a1 = run_block(o, std::vector<float>(4800, 0.0f));
    float diff = 0.0f;
    for (size_t i = 3000; i < 4800; ++i) diff = std::fmax(diff, std::fabs(a0[i] - a1[i]));
    CHECK(diff > 0.1f);
    o.midi(proc::kSrcBox, 0x90, 127, 100);
    o.set_param(7, 100 * 64);
    CHECK(peak(run_block(o, std::vector<float>(2400, 0.0f))) < 1.05f);
  }
  // MIDIOUT: values on change, a note (transposed) on its channel, its note-off after LEN, a new DST
  {
    usbaout::reset();
    usbaout::set_channel_out(devmidi::out);   // as the platform wires it (S8b's ChannelFn)
    uint32_t w;
    while (devmidi::take_out(&w)) {}
    auto taken = [] { std::vector<uint32_t> v; uint32_t x; while (devmidi::take_out(&x)) v.push_back(x); return v; };
    auto word = [](int dst, uint8_t st, uint8_t d1, uint8_t d2) {
      return (uint32_t)(st >> 4) | (uint32_t)dst << 4 | (uint32_t)st << 8 | (uint32_t)d1 << 16 | (uint32_t)d2 << 24;
    };
    static dsp::MidiOut m;
    m.bind(1, 2);                  // box 1's slot 2: its sends are box 1's (usbaout)
    m.set_param(1, 1 * 64);        // channel 2
    m.set_param(9, 75 * 64);       // SEL1: CC 74
    m.set_param(8, 100 * 64);      // VAL1
    m.set_param(3, 66 * 64);       // +2
    m.set_param(2, 1 * 64);        // LEN 10 ms
    run_block(m, std::vector<float>(64, 0.0f));
    std::vector<uint32_t> o = taken();
    CHECK(o.size() == 1 && o[0] == word(0, 0xB1, 74, 100));
    run_block(m, std::vector<float>(64, 0.0f));
    CHECK(taken().empty());        // unchanged: nothing
    m.midi(proc::kSrcBox, 0x90, 60, 90);
    std::vector<float> x = sine(100.0f, 64);
    std::vector<float> y = run_block(m, x);
    o = taken();
    CHECK(o.size() == 1 && o[0] == word(0, 0x91, 62, 90) && y[10] == x[10]);   // (the input passes)
    run_block(m, std::vector<float>(640, 0.0f));
    o = taken();
    CHECK(o.size() == 1 && o[0] == word(0, 0x81, 62, 0));
    // DST device 2: the values again there; a held note ends where it played
    m.set_param(2, 0);
    m.midi(proc::kSrcBox, 0x90, 64, 100);
    run_block(m, std::vector<float>(64, 0.0f));
    taken();
    m.set_param(0, 3 * 64);
    run_block(m, std::vector<float>(64, 0.0f));
    o = taken();
    CHECK(o.size() == 2 && o[0] == word(0, 0x81, 66, 0) && o[1] == word(2, 0xB1, 74, 100));
    CHECK(devmidi::stats().out >= 5);
    CHECK(usbaout::stats().channel[1] >= 5 && usbaout::stats().channel[0] == 0);
    CHECK(usbaout::senders() == 1u << (1 * usbaout::kSenders + 2) && usbaout::sole_box() == 1);   // DST not OFF: a sender
    m.set_param(0, 0);             // DST OFF: no longer a sender
    run_block(m, std::vector<float>(64, 0.0f));
    CHECK(!usbaout::sends(1));
    taken();
  }
  // MOD: its oscillator as ctl(0) / ctl(1), within -1..1, moving
  {
    dsp::Modulator m;
    m.set_param(1, 6000);   // ~5 Hz
    float lo = 2.0f, hi = -2.0f;
    for (int i = 0; i < 400; ++i) { run_block(m, std::vector<float>(64, 0.0f)); lo = std::fmin(lo, m.ctl(0)); hi = std::fmax(hi, m.ctl(0)); }
    CHECK(lo < -0.9f && hi > 0.9f && lo >= -1.0f && hi <= 1.0f);
  }
}

// mod points (route op 24 MOD, core/proc): ENV's ctl onto a FILTER's cutoff, the loop check, the graph order, depth,
// UNROUTE, FREE
static int mod(int seq, int owner, int src, int ctl, int dst, int param, int depth) {
  send({0x24, (uint8_t)seq, (uint8_t)owner, (uint8_t)src, (uint8_t)ctl, (uint8_t)dst, (uint8_t)param, (uint8_t)(depth >> 7),
        (uint8_t)(depth & 0x7F)});
  auto a = answers();
  CHECK(a.size() == 1);
  return a.size() == 1 && a[0][6] == 0x60 ? a[0][9] : a.size() == 1 ? -a[0][9] : -99;
}
static void test_mods() {
  CHECK(place(70, 7, 3, "ENV") == 3);
  CHECK(place(71, 7, 2, "FILTER") == 2);
  dsp::Block* flt = static_cast<dsp::Block*>(proc::slot(0, 2));
  CHECK(send({0x38, 7, 2, 1, 1, 4000 >> 7, 4000 & 0x7F}));   // CUTOFF 4000
  block(64);
  CHECK(flt->param(1) == 4000);
  int mp = mod(73, 7, 3, 0, 2, 1, 16383);
  CHECK(mp == route::kPoints && route::mod_point(0, 0).open && route::mod_point(0, 0).dst == 2);
  CHECK(mod(74, 7, 2, 0, 3, 0, 8192) == -route::kLoop);   // the FILTER feeds the ENV's: a loop
  CHECK(mod(75, 7, 3, 0, 3, 0, 8192) == -route::kLoop);   // onto itself
  CHECK(rt(76, 7, route::slot_chan(2, 0), route::slot_chan(3, 0), 8192) == -route::kLoop);   // audio back the other way
  CHECK(mod(77, 7, 3, 9, 2, 1, 8192) == -route::kBad);    // no ctl 9
  block(64);
  uint8_t ord[route::kSlots];
  route::order(0, ord);
  int at2 = -1, at3 = -1;
  for (int i = 0; i < route::kSlots; ++i) { if (ord[i] == 2) at2 = i; if (ord[i] == 3) at3 = i; }
  CHECK(at3 >= 0 && at3 < at2);   // the ENV runs before the FILTER it moves
  CHECK(flt->param(1) == 4000);   // no note yet: the envelope is 0
  CHECK(send({0x37, 7, 3, 0, 60, 127, 0, 0, 0, 0}));
  block(64);
  block(64);
  CHECK(flt->param(1) > 12000);   // 4000 + ~1 x 16383, clamped
  // GAIN on the mod point: its depth; 8192 none
  CHECK(send({0x23, 7, (uint8_t)mp, 8192 >> 7, 0}));
  block(64);
  CHECK(flt->param(1) == 4000);
  CHECK(send({0x23, 7, (uint8_t)mp, 0, 0}));     // -1: down
  CHECK(send({0x37, 7, 3, 0, 60, 127, 0, 0, 0, 0}));
  block(64);
  block(64);
  CHECK(flt->param(1) < 1000);
  // a PARAM while modulated moves the base (the offset stays)
  int before = flt->param(1);
  CHECK(send({0x38, 7, 2, 1, 1, 16383 >> 7, 16383 & 0x7F}));
  block(64);
  CHECK(flt->param(1) < 16383 && flt->param(1) > before);
  // UNROUTE: back to the base
  CHECK(send({0x22, 7, (uint8_t)mp}));
  CHECK(!route::mod_point(0, 0).open);
  block(64);
  CHECK(flt->param(1) == 16383);
  // FREE of the ENV closes a mod point from it; the HELLO every one
  CHECK(mod(78, 7, 3, 0, 2, 1, 12000) == route::kPoints);
  CHECK(send({0x31, 7, 3}));
  CHECK(!route::mod_point(0, 0).open);
  for (int i = 0; i < 4; ++i) { block(128); answers(); }
  CHECK(place(79, 7, 3, "MOD") == 3);
  CHECK(mod(80, 7, 3, 0, 2, 1, 12000) == route::kPoints);
  send({0x00, 0, 0, 0, 0, 1});
  answers();
  CHECK(!route::mod_point(0, 0).open);
  for (int i = 0; i < 4; ++i) { block(128); answers(); }
  CHECK(dsp::stats(0).used == 0);
}

// POLY (CHAIN op 39): chains of library blocks, one copy a note; chords; steals; internal mod points; live notes
static int chain(int seq, int owner, int slot, int notes, int weight, std::vector<const char*> blocks,
                 std::vector<std::pair<int, int>> mods) {
  std::vector<uint8_t> b = {0x39, (uint8_t)seq, (uint8_t)owner, (uint8_t)slot, (uint8_t)notes, (uint8_t)weight,
                            (uint8_t)blocks.size()};
  for (const char* n : blocks) {
    b.push_back((uint8_t)strlen(n));
    for (const char* p = n; *p; ++p) b.push_back((uint8_t)*p);
  }
  b.push_back((uint8_t)mods.size());
  for (auto& m : mods) b.push_back((uint8_t)m.first), b.push_back((uint8_t)m.second);
  send(b);
  auto a = answers();
  CHECK(a.size() == 1 && a[0].size() == 11);
  if (a[0][6] == 0x70) return a[0][9];
  CHECK(a[0][6] == 0x71);
  return -a[0][9];
}
static void pset(int owner, int slot, int first, std::vector<int> v) {
  std::vector<uint8_t> b = {0x38, (uint8_t)owner, (uint8_t)slot, (uint8_t)first, (uint8_t)v.size()};
  for (int x : v) b.push_back((uint8_t)(x >> 7)), b.push_back((uint8_t)(x & 0x7F));
  CHECK(send(b));
}
static void trig(int owner, int slot, int kind, int note, int vel) {
  CHECK(send({0x37, (uint8_t)owner, (uint8_t)slot, (uint8_t)kind, (uint8_t)note, (uint8_t)vel, 0, 0, 0, 0}));
}
// upstream WAVETABLE's render_add (core/wavetable/wavetable.cpp, trigcondition/sidecar-firmware dev) for one note,
// unison off (its random phases aside), POS settled: the reference POLY {WTOSC, SVF, ENV, ENV} must match
namespace wtref {
struct K { float pos, amt, uni, sub, cut, res, atk, dec, sus, env; int warp; };
static float tsec(float v) { v = v < 0 ? 0 : v > 127 ? 127 : v; return 0.001f * powf(10.0f, v / 127.0f * 4.0f); }
static float sine[1025];
static float sin01(float p) { float x = p * 1024; int i = (int)x; i &= 1023; float t = x - (float)(int)x; return sine[i] + (sine[i + 1] - sine[i]) * t; }
static float herm(const float* x, float t) {
  float xm1 = x[-1], x0 = x[0], x1 = x[1], x2 = x[2];
  float c = (x1 - xm1) * 0.5f, w = x0 - x1, a = c + w + w + (x2 - x0) * 0.5f, b = c + w + a;
  return ((a * t - b) * t + c) * t + x0;
}
static float softr(float x) { x = x < -3 ? -3 : x > 3 ? 3 : x; float x2 = x * x; return x * (27 + x2) / (27 + 9 * x2); }
// n frames in blocks of 32 of key at vel, released at rel (frame)
static std::vector<float> render(const float* p, int key, int vel, int n, int rel) {
  for (int i = 0; i <= 1024; ++i) sine[i] = sinf(2.0f * 3.14159265358979f * (float)i / 1024.0f);
  auto c01 = [](float x) { return x < 0 ? 0.0f : x > 1 ? 1.0f : x; };
  K k;
  k.pos = c01(p[1] / 127.0f); k.warp = dsp::vzone((int)(p[2] * 64), 4); k.amt = c01(p[3] / 127.0f); k.uni = 0;
  k.sub = c01(p[5] / 127.0f); k.cut = p[6]; k.res = c01(p[7] / 127.0f); k.atk = tsec(p[8]); k.dec = tsec(p[9]);
  k.sus = c01(p[10] / 127.0f); float e = (p[11] - 64.0f) / 63.0f; k.env = e < -1 ? -1 : e > 1 ? 1 : e;
  const float* data = dsp::wt_table(0);
  const uint32_t nf = wt::kBuiltinFrames;
  float v = vel / 127.0f, gain = (0.25f + 0.75f * v * v) * 0.5f;
  uint32_t ph = 0, sub_ph = 0;
  float env = 0, menv = 0, ic1 = 0, ic2 = 0, dcx = 0, dcy = 0;
  int stage = 0, mstage = 0;
  bool fin = false;
  uint32_t fm_ph = 0;
  std::vector<float> out(n, 0.0f);
  const float sr = 48000.0f;
  for (int at = 0; at < n && !fin; at += 32) {
    float wfac = 1, sync_r = 1, pw_w = 0.5f, fm_i = 0;
    if (k.warp == 1) sync_r = 1 + 7 * k.amt, wfac = sync_r;
    else if (k.warp == 2) pw_w = 0.5f - 0.46f * k.amt, wfac = 0.5f / pw_w;
    else if (k.warp == 3) fm_i = 5.0f * k.amt * k.amt, wfac = 1 + fm_i;
    float a_inc = 1.0f / (k.atk * sr), dcoef = expf(-6.9078f / (k.dec * sr));
    if (at >= rel && stage < 2) stage = 2;
    float inc0 = 440.0f / sr * exp2f(((float)key - 69.0f) / 12.0f);
    uint32_t iu = (uint32_t)(inc0 * 4294967296.0f);
    int lv = wt::pick_level(inc0 * wfac);
    uint32_t sub_inc = (uint32_t)(inc0 * 0.5f * 4294967296.0f);
    int lsz = lv < wt::kLevels ? wt::kLevelSize[lv] : 0, loff = lv < wt::kLevels ? wt::level_off(lv) : 0;
    float kt = exp2f(((float)key - 60.0f) / 24.0f);
    bool hp = k.cut > 64.0f;
    float fc = hp ? 20.0f * powf(400.0f, (k.cut - 64.0f) / 64.0f) : 20.0f * powf(1000.0f, k.cut / 64.0f);
    bool bypass = k.res < 0.01f && (hp ? k.cut < 65.0f : k.cut > 62.5f);
    fc *= kt;
    if (fc > 0.45f * sr) fc = 0.45f * sr;
    float g = tanf(3.14159265f * fc / sr), kq = 2.0f - 1.96f * k.res;
    float a1 = 1.0f / (1.0f + g * (g + kq)), a2 = g * a1, a3 = g * a2;
    float drive = k.res * 3.0f, dnorm = 1.0f / sqrtf(1.0f + drive);
    for (int s = 0; s < 32 && at + s < n; ++s) {
      switch (stage) {
        case 0: env += a_inc; if (env >= 1) env = 1, stage = 1; break;
        case 1: env = k.sus + (env - k.sus) * dcoef; break;
        default: env *= dcoef; if (env < 1e-4f) fin = true; break;
      }
      if (fin) break;
      if (mstage == 0) { menv += a_inc; if (menv >= 1) menv = 1, mstage = 1; } else menv *= dcoef;
      float y = 0;
      {
        float pos = k.pos + k.env * menv;
        pos = pos < 0 ? 0 : pos > 1 ? 1 : pos;
        float fp = pos * (float)(nf - 1);
        uint32_t fa = (uint32_t)fp; if (fa > nf - 1) fa = nf - 1;
        uint32_t fb = fa + 1 < nf ? fa + 1 : fa;
        float ft = fp - (float)fa;
        const float* A = data + (size_t)fa * wt::kFrameFloats + loff;
        const float* B = data + (size_t)fb * wt::kFrameFloats + loff;
        uint32_t p0 = ph; ph = p0 + iu;
        float pf = (float)(p0 >> 8) * (1.0f / 16777216.0f);
        switch (k.warp) {
          case 1: pf = pf * sync_r, pf -= (float)(int)pf; break;
          case 2: pf = pf < pw_w ? pf * 0.5f / pw_w : 0.5f + (pf - pw_w) * 0.5f / (1.0f - pw_w); break;
          case 3: { uint32_t mp = fm_ph; fm_ph = mp + iu; pf += fm_i * 0.159155f * sin01((float)(mp >> 8) * (1.0f / 16777216.0f)); pf -= floorf(pf); break; }
          default: break;
        }
        float x = pf * (float)lsz; int i = (int)x; float tt = x - (float)i; i &= lsz - 1;
        float a = herm(A + i, tt);
        y = a + (herm(B + i, tt) - a) * ft;
        float d = y - dcx + 0.9995f * dcy; dcx = y, dcy = d, y = d;
      }
      if (k.sub > 0) { y += k.sub * 0.8f * sin01((float)(sub_ph >> 8) * (1.0f / 16777216.0f)); sub_ph += sub_inc; }
      if (!bypass) {
        float x0 = drive > 0.01f ? softr(y * (1 + drive)) * dnorm * 1.3f : y;
        float v3 = x0 - ic2, v1 = a1 * ic1 + a2 * v3, v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2 * v1 - ic1, ic2 = 2 * v2 - ic2;
        y = hp ? x0 - kq * v1 - v2 : v2;
      }
      out[at + s] = y * env * gain;
    }
  }
  return out;
}
}  // namespace wtref

static void test_poly() {
  CHECK(chain(90, 7, 3, 4, 0x10, {"OSC", "NOPE"}, {}) == -dsp::kUnknown);
  CHECK(chain(91, 7, 3, 4, 0x10, {"OSC", "POLY"}, {}) == -dsp::kBad);
  CHECK(chain(92, 7, 3, 0, 0x10, {"OSC"}, {}) == -dsp::kBad);
  CHECK(chain(93, 7, 3, 4, 0x20, {"OSC", "ENV"}, {}) == -dsp::kBad);           // weight from a block it has not
  CHECK(chain(94, 7, 3, 4, 0x10, {"OSC", "ENV"}, {{0x10, 0x0F}}) == -dsp::kBad);   // OSC has no param 15
  CHECK(place(95, 7, 3, "POLY") == -dsp::kBad);
  CHECK(chain(96, 7, 3, 4, 0x10, {"OSC", "ENV"}, {}) == 3);
  CHECK(dsp::slot(0, 3).state == dsp::kPlacedState && !strcmp(dsp::slot(0, 3).block, "POLY"));
  CHECK(rt(97, 7, route::slot_chan(3, 0), 0, route::kUnity) >= 0);
  auto* p = (dsp::Poly*)proc::slot(0, 3);
  // ENV: ADSR, SUS full, REL short; OSC a sine. CHD MAJ.
  pset(7, 3, 16 + 2, {127 * 64, 2 * 64, 1 * 64});   // SUS REL MODE
  pset(7, 3, 1, {0});
  pset(7, 3, 64, {1 * 64});
  trig(7, 3, 0, 60, 100);
  quiet_in();
  float pk = 0.0f;
  for (int i = 0; i < 40; ++i) { block(128); answers(); for (int f = 0; f < 128; ++f) pk = std::fmax(pk, std::fabs(g_o[0][f])); }
  CHECK(p->sounding() == 3 && p->held() == 3);
  bool keys[128] = {};
  for (int k = 0; k < 4; ++k) if (p->key(k) >= 0) keys[p->key(k)] = true;
  CHECK(keys[60] && keys[64] && keys[67]);
  CHECK(std::fabs(p->headroom() - 1.0f / std::sqrt(3.0f)) < 0.01f);   // three notes at full envelope
  CHECK(pk > 0.5f && pk < 2.0f);
  // the release: each note's ENV comes to rest, its copy is free again
  trig(7, 3, 1, 60, 0);
  for (int i = 0; i < 40; ++i) { block(128); answers(); }
  CHECK(p->sounding() == 0);
  float tail = 0.0f;
  for (int f = 0; f < 128; ++f) tail = std::fmax(tail, std::fabs(g_o[0][f]));
  CHECK(tail == 0.0f && std::fabs(p->headroom() - 1.0f) < 0.01f);
  // a new trig releases the earlier trig notes (their tails go on); CHD OFF: one note
  pset(7, 3, 64, {0});
  trig(7, 3, 0, 60, 100);
  block(128);
  trig(7, 3, 0, 72, 100);
  block(128);
  CHECK(p->sounding() == 2 && p->held() == 1);
  // a live note (a USB-A device's) is left alone by trigs, released by its own note off
  CHECK(proc::midi_to(0, 3, 1, 0x90, 50, 90));   // (a note route delivers to one slot, core/noteroute)
  block(128);
  trig(7, 3, 0, 74, 100);
  for (int i = 0; i < 40; ++i) { block(128); answers(); }
  CHECK(p->held() == 2);
  CHECK(proc::midi_to(0, 3, 1, 0x80, 50, 0));
  for (int i = 0; i < 40; ++i) { block(128); answers(); }
  CHECK(p->held() == 1 && p->sounding() == 1);
  send({0x31, 7, 3});
  for (int i = 0; i < 4; ++i) { block(128); answers(); }
  CHECK(dsp::slot(0, 3).state == dsp::kEmpty);

  // steals: 2 notes, a MAJ chord - the third note takes the oldest's copy
  CHECK(chain(98, 7, 3, 2, 0x7F, {"OSC", "ENV"}, {}) == 3);
  p = (dsp::Poly*)proc::slot(0, 3);
  pset(7, 3, 16 + 2, {127 * 64, 2 * 64, 1 * 64});
  pset(7, 3, 64, {1 * 64});
  trig(7, 3, 0, 60, 100);
  block(128);
  CHECK(p->sounding() == 2 && p->key(0) + p->key(1) == 64 + 67);
  send({0x31, 7, 3});
  for (int i = 0; i < 4; ++i) { block(128); answers(); }

  // an internal mod point: each note's ENV (ctl 0) onto its own OSC's TUN, at full depth up: an AD envelope's peak
  // moves TUN by the whole range; the base (64) comes back once it has decayed
  CHECK(chain(99, 7, 3, 2, 0x10, {"OSC", "ENV"}, {{0x10, 0x02}}) == 3);
  p = (dsp::Poly*)proc::slot(0, 3);
  pset(7, 3, 16 + 1, {50 * 64});   // DEC ~40 ms
  pset(7, 3, 68, {16383});
  trig(7, 3, 0, 60, 127);
  int top = 0;
  for (int i = 0; i < 4; ++i) { block(128); top = std::max(top, ((dsp::Block*)p->copy(0, 0))->param(2)); }
  CHECK(top > 16000);
  for (int i = 0; i < 400 && p->sounding(); ++i) block(128);
  block(128);
  CHECK(p->sounding() == 0);
  send({0x31, 7, 3});
  for (int i = 0; i < 4; ++i) { block(128); answers(); }
  CHECK(dsp::slot(0, 3).state == dsp::kEmpty);
  // WAVETABLE on the library: POLY {WTOSC, SVF, ENV amp, ENV mod} against upstream's render, each warp
  // (and the mod envelope onto POS: an ENV as CV into WTOSC's PCV)
  for (int warp : {0, 40, 80, 120, -1}) {
    const float kp[16] = {0, 40, (float)(warp < 0 ? 0 : warp), 70, 0, 50, 40, 60, 10, 60, 90, warp < 0 ? 110.0f : 64.0f, 0, 0, 0, 0};
    CHECK(chain(100, 7, 3, 8, 0x30, {"ENV", "WTOSC", "SVF", "ENV"}, {}) == 3);
    auto k = [&](int i) { return (int)(kp[i] * 64); };
    pset(7, 3, 0, {k(8), k(9), 0, k(9), 0, 0, 0, 64, 64});   // the mod envelope, as CV
    pset(7, 3, 17, {0, k(1), k(2), k(3), 0, k(5)});
    pset(7, 3, 28, {8192 + (int)((kp[11] - 64.0f) / 63.0f * 8192.0f)});
    pset(7, 3, 32, {k(6), k(7), 64 * 64, k(7)});
    pset(7, 3, 48, {k(8), k(9), k(10), k(9), 64, 127 * 64, 0, 64});
    pset(7, 3, 72, {64, 50 * 64});
    quiet_in();
    block(32);
    trig(7, 3, 0, 57, 100);
    std::vector<float> y;
    for (int at = 0; at < 9600; at += 32) {
      if (at == 4800) trig(7, 3, 1, 57, 0);
      block(32);
      for (int f = 0; f < 32; ++f) y.push_back(g_so[2 * 3][f]);
    }
    std::vector<float> r = wtref::render(kp, 57, 100, 9600, 4800);
    float d = 0.0f, pk2 = 0.0f;
    for (int i = 0; i < 9600; ++i) d = std::fmax(d, std::fabs(y[i] - r[i])), pk2 = std::fmax(pk2, std::fabs(r[i]));
    printf("test_dsp: WAVETABLE warp %d: peak %.3f, the library off upstream by %.2g\n", warp, pk2, d);
    CHECK(pk2 > 0.05f && d < (warp < 0 ? 1e-3f : 1e-6f));
    send({0x31, 7, 3});
    for (int i = 0; i < 4; ++i) { block(128); answers(); }
  }
  // GRANULAR on the library: POLY {GRAIN}, a chord on BELLS; the notes' grains count against one cap; the copies share
  // the first's ring (the input recorded once, fed back with the voice's output)
  {
    CHECK(chain(101, 7, 3, 6, 0x00, {"GRAIN"}, {}) == 3);
    p = (dsp::Poly*)proc::slot(0, 3);
    pset(7, 3, 1, {127 * 64});
    pset(7, 3, 5, {127 * 64});   // DENS full: the cap
    pset(7, 3, 64, {1 * 64});
    pset(7, 3, 72, {64});
    trig(7, 3, 0, 60, 100);
    float pk3 = 0.0f;
    int most = 0;
    for (int i = 0; i < 100; ++i) {
      block(128);
      int n = 0;
      for (int k = 0; k < 6; ++k) n += ((dsp::Grain*)p->copy(k, 0))->grains();
      most = std::max(most, n);
      for (int f = 0; f < 128; ++f) pk3 = std::fmax(pk3, std::fabs(g_so[2 * 3][f]));
    }
    CHECK(p->sounding() == 3 && most <= dsp::Grain::kGrains + 1 && most > 32 && pk3 > 0.05f && pk3 < 4.0f);
    CHECK(std::fabs(p->headroom() - 1.0f / std::sqrt(3.0f)) < 0.01f);
    trig(7, 3, 1, 60, 0);
    for (int i = 0; i < 400 && p->sounding(); ++i) block(128);
    CHECK(p->sounding() == 0);
    // the input: one ring, written by the first copy only
    pset(7, 3, 1, {0});
    for (int c = 0; c < 2; ++c) for (int f = 0; f < 128; ++f) g_in[2 + c][f] = 0.0f;
    for (int i = 0; i < 4; ++i) block(128);
    CHECK(((dsp::Grain*)p->copy(0, 0))->ring_frames() >= 3 * 128 && ((dsp::Grain*)p->copy(5, 0))->ring_frames() ==
          ((dsp::Grain*)p->copy(0, 0))->ring_frames());
    send({0x31, 7, 3});
    for (int i = 0; i < 4; ++i) { block(128); answers(); }
    CHECK(dsp::slot(0, 3).state == dsp::kEmpty);
  }
  printf("test_dsp: POLY ok\n");
}

// CLFO on its box's MIDI clock (S8f: box 1's here; box 0's clock silent): locked to the song position while that box
// plays (ANIM's waves), on at the tempo when stopped
static void test_clfo() {
  uint64_t us = 5000000;
  host_fake_time(true, us);
  clock::Clock& k1 = clock::slot(1);
  k1.realtime(0xFA, 0, (uint32_t)us);
  for (int i = 0; i < 30; ++i) { us += 20833; host_fake_time(true, us); k1.realtime(0xF8, 0, (uint32_t)us); }
  us += 10000;
  host_fake_time(true, us);
  float tp = 0.0f;
  CHECK(!clock::slot(0).position((uint32_t)us, &tp));   // the other box's clock knows nothing of it
  CHECK(k1.position((uint32_t)us, &tp) && std::fabs(tp - (29.0f + 10000.0f / 20833.0f)) < 0.02f);
  dsp::Clfo c, c0;
  c.bind(1, 0);
  c.set_param(0, 80 * 64);
  c0.set_param(0, 80 * 64);   // box 0's: free-running from 0 at 120 BPM
  run_block(c0, std::vector<float>(32, 0.0f));
  CHECK(c0.ticks() < 1.0f);   // 1/4: a beat, 24 ticks
  run_block(c, std::vector<float>(32, 0.0f));
  float ph = std::fmod(tp, 24.0f) / 24.0f * 6.2831853f;
  CHECK(std::fabs(c.ctl(0) - std::sin(ph)) < 0.01f && std::fabs(c.ctl(1) - std::sin(2 * ph + 1.3f)) < 0.01f &&
        std::fabs(c.ctl(2) - std::sin(3 * ph + 0.4f)) < 0.01f && c.ctl(3) == 1.0f);
  k1.realtime(0xFC, 0, (uint32_t)us);   // stopped: on at the measured tempo
  float t0 = c.ticks();
  run_block(c, std::vector<float>(4800, 0.0f));   // 100 ms = 4.8 ticks at 120 BPM
  CHECK(std::fabs(c.ticks() - t0 - 4.8f) < 0.05f);
  c.set_param(0, 0);
  run_block(c, std::vector<float>(32, 0.0f));
  CHECK(c.ctl(0) == 0.0f && c.ctl(3) == 0.0f);
  host_fake_time(false, 0);
  printf("test_dsp: CLFO ok\n");
}

// S8f: the voice-graphs ops per box. Box 1's ops (sent on its link: device::Scope) reach its own slots, mod points,
// TRIGs and USB-A sender; box 0's are untouched. MIDIOUT on both boxes: both merged to USB-A, no clock while both send,
// box 0's alone once box 1's is freed (and box 1's held note released first).
static bool send_box(int box, std::vector<uint8_t> body) {
  device::Scope sc(device::g_links[box]);
  return send(body);
}
static void test_boxes() {
  CHECK(dsp::add_block(&kRecInfo));
  // box 1: NOTEREC in slot 1 (placed by owner 9); TRIG from box 1 reaches it, from box 0 it is refused (empty there)
  CHECK(send_box(1, {0x30, 1, 9, 1, 'N', 'O', 'T', 'E', 'R', 'E', 'C'}));
  answers();
  CHECK(dsp::slot(1, 1).state == dsp::kPlacedState && dsp::slot(0, 1).state == dsp::kEmpty);
  NoteRec* r = static_cast<NoteRec*>(proc::slot(1, 1));
  CHECK(r && r->box() == 1 && r->slot() == 1);
  CHECK(send_box(1, {0x37, 9, 1, 0, 64, 100, 0, 0, 0, 0}));
  CHECK(!send({0x37, 9, 1, 0, 65, 100, 0, 0, 0, 0}));   // box 0: nothing in its slot 1
  block_box(1, 64);
  block(64);
  CHECK(r->got.size() == 1 && (r->got[0] == std::vector<int>{proc::kSrcBox, 0x90, 64, 100}));
  CHECK(dsp::stats(1).trigs == 1);
  // box 1's mod point: ENV (slot 0) onto NOTEREC's param 2; box 0 has none
  CHECK(send_box(1, {0x30, 2, 9, 0, 'E', 'N', 'V'}));
  answers();
  CHECK(send_box(1, {0x24, 3, 9, 0, 0, 1, 2, 0x7F, 0x7F}));
  auto a = answers();
  CHECK(a.size() == 1 && a[0][6] == 0x60 && a[0][9] == route::kPoints);
  CHECK(route::mod_point(1, 0).open && route::mod_point(1, 0).dst == 1 && !route::mod_point(0, 0).open);
  // the same MOD on box 0's link: box 0's own point (its slots), box 1's untouched; box 0's UNROUTE closes only its own
  CHECK(send({0x24, 4, 8, 0, 3, 1, 5, 0x40, 0}));
  answers();
  CHECK(route::mod_point(0, 0).open && route::mod_point(0, 0).owner == 8 && route::mod_point(1, 0).owner == 9);
  CHECK(send({0x22, 8, 0x7F}) && !route::mod_point(0, 0).open && route::mod_point(1, 0).open);
  CHECK(send_box(1, {0x31, 9, 0x7F}));
  for (int i = 0; i < 4; ++i) { block_box(1, 128); answers(); }
  CHECK(dsp::stats(1).used == 0 && !route::mod_point(1, 0).open);
  dsp::remove_block(&kRecInfo);

  // MIDIOUT on both boxes (DST every device, channel 1 / channel 2), through S8b's usbaout to devmidi's queue
  usbaout::reset();
  usbaout::set_channel_out(devmidi::out);
  std::vector<uint8_t> rt_got;
  static std::vector<uint8_t>* rt = &rt_got;
  usbaout::set_realtime_out([](uint8_t st) { rt->push_back(st); });
  uint32_t w;
  while (devmidi::take_out(&w)) {}
  CHECK(place(70, 5, 0, "MIDIOUT") == 0);
  CHECK(send_box(1, {0x30, 71, 5, 0, 'M', 'I', 'D', 'I', 'O', 'U', 'T'}));
  answers();
  CHECK(send_box(1, {0x38, 5, 0, 1, 1, 0, 64}));   // box 1's CHN: 2
  block(64);
  block_box(1, 64);
  CHECK(usbaout::sends(0) && usbaout::sends(1) && usbaout::sole_box() == -1);
  CHECK(!usbaout::realtime(0, 0xF8) && !usbaout::realtime(1, 0xF8) && rt_got.empty());   // both send: no clock
  CHECK(send({0x37, 5, 0, 0, 60, 100, 0, 0, 0, 0}));
  CHECK(send_box(1, {0x37, 5, 0, 0, 62, 90, 0, 0, 0, 0}));
  block(64);
  block_box(1, 64);
  std::vector<uint32_t> o;
  while (devmidi::take_out(&w)) o.push_back(w);
  auto has = [&](uint8_t st, uint8_t d1, uint8_t d2) {
    for (uint32_t x : o) if (((x >> 8) & 0xFF) == st && ((x >> 16) & 0x7F) == d1 && ((x >> 24) & 0x7F) == d2) return true;
    return false;
  };
  CHECK(has(0x90, 60, 100) && has(0x91, 62, 90));   // merged: both boxes' notes on USB-A
  CHECK(usbaout::stats().channel[0] >= 1 && usbaout::stats().channel[1] >= 1);
  // box 1's MIDIOUT freed: its held note ends first, then its sender goes; box 0's clock alone reaches USB-A
  o.clear();
  CHECK(send_box(1, {0x31, 5, 0}));
  for (int i = 0; i < 4; ++i) { block(64); block_box(1, 64); answers(); }
  while (devmidi::take_out(&w)) o.push_back(w);
  CHECK(has(0x81, 62, 0) && !has(0x80, 60, 0));
  CHECK(dsp::slot(1, 0).state == dsp::kEmpty && !usbaout::sends(1) && usbaout::sole_box() == 0);
  CHECK(usbaout::realtime(0, 0xF8) && !usbaout::realtime(1, 0xF8) && rt_got.size() == 1 && rt_got[0] == 0xF8);
  // box 0's slot gone (its link went): its sender ends too
  core::slot_gone(0);
  for (int i = 0; i < 4; ++i) { block(64); answers(); }
  CHECK(!usbaout::sends(0) && usbaout::sole_box() == -1 && !usbaout::realtime(0, 0xF8));
  usbaout::reset();
  // a box whose render side never runs (no audio stream: an A4 over USB MIDI only): its link gone, its slot still comes
  // back once the reset wait is over, no block needed
  uint64_t us = 50000000;
  host_fake_time(true, us);
  CHECK(send_box(1, {0x30, 72, 5, 0x7F, 'W', 'I', 'D', 'T', 'H'}));
  answers();
  CHECK(dsp::slot(1, 0).state == dsp::kPlacedState);
  core::slot_gone(1);
  dsp::poll();
  CHECK(dsp::slot(1, 0).state == dsp::kFading);   // waits for the render side a moment
  us += 150000;
  host_fake_time(true, us);
  dsp::poll();
  CHECK(dsp::slot(1, 0).state == dsp::kEmpty && dsp::stats(1).used == 0);
  host_fake_time(false, 0);
  printf("test_dsp: boxes ok\n");
}

int main() {
  hooks.to_rytm = capture;
  device::set_out(1, capture);   // the second box's link: its answers captured too
  CHECK(kv::link::attach_generic());
  test_primitives();
  test_gen();
  test_clfo();

  // the arena: every box's slots (2 x 4) x 1 MiB, 64-byte aligned
  void* arena = std::aligned_alloc(64, dsp::kArenaSlots * dsp::kSlotBytes);
  CHECK(!dsp::begin(arena, dsp::kSlotBytes));
  CHECK(dsp::begin(arena, dsp::kArenaSlots * dsp::kSlotBytes));

  // INFO: the library, a block's params
  send({0x32, 1, 0, 0, 0});
  auto a = answers();
  CHECK(a.size() == 1 && a[0][6] == 0x72 && a[0][7] == 1 && a[0][11] == 5 && !memcmp(&a[0][12], "DELAY", 5) && a[0][17] == 8);
  send({0x32, 2, 1, 0, 1});
  a = answers();
  CHECK(a.size() == 1 && a[0][11] == 8 && !memcmp(&a[0][12], "FEEDBACK", 8) && (a[0][20] << 7 | a[0][21]) == 6000);
  send({0x32, 3, 0, 99, 0});
  a = answers();
  CHECK(a.size() == 1 && a[0][11] == 0 && a[0][12] == 0);   // past the end: an empty name, 0 params

  // PLACE: refusals, then a DELAY anywhere (slot 0) and a FILTER in slot 3 (the last of a box's 4)
  CHECK(place(1, 9, 0x7F, "NOPE") == -dsp::kUnknown);
  CHECK(place(2, 9, dsp::kSlots, "DELAY") == -dsp::kBad);
  CHECK(place(3, 9, 0x7F, "DELAY") == 0);
  CHECK(place(4, 9, 0, "FILTER") == -dsp::kFull);
  CHECK(place(5, 9, 3, "FILTER") == 3);
  CHECK(dsp::slot(0, 0).state == dsp::kPlacedState && !strcmp(dsp::slot(0, 0).block, "DELAY") && dsp::slot(0, 3).owner == 9);
  CHECK(proc::slot(0, 0) && !strcmp(proc::slot(0, 0)->name(), "DELAY") && dsp::stats(0).used == 2);

  // a graph: SD stem (IN 3) -> DELAY (slot 0) -> FILTER (slot 3) -> MAIN FX L/R; the DELAY at 10 ms, no feedback; the
  // FILTER wide open. An impulse on SD comes out on MAIN FX 480 frames later.
  int v10 = (int)std::lround(16383.0 * std::log(10.0 / 0.05) / std::log(2000.0 / 0.05));
  base(9, 0, 0, {v10, 0});
  CHECK(rt(10, 9, 3, route::slot_chan(0, 0), 8192) >= 0);
  CHECK(rt(11, 9, 3, route::slot_chan(0, 1), 8192) >= 0);
  CHECK(rt(12, 9, route::slot_chan(0, 0), route::slot_chan(3, 0), 8192) >= 0);
  CHECK(rt(13, 9, route::slot_chan(0, 1), route::slot_chan(3, 1), 8192) >= 0);
  CHECK(rt(14, 9, route::slot_chan(3, 0), 2, 8192) >= 0);
  CHECK(rt(15, 9, route::slot_chan(3, 1), 3, 8192) >= 0);
  CHECK(rt(16, 9, route::slot_chan(3, 0), route::slot_chan(0, 0), 8192) == -route::kLoop);   // no loops in a graph
  quiet_in();
  for (int i = 0; i < 400; ++i) block(128);   // ramps in, the DELAY's time settles
  std::vector<float> fx;
  for (int i = 0; i < 10; ++i) {
    quiet_in();
    if (i == 0) g_in[3][0] = 1.0f;
    block(128);
    for (int f = 0; f < 128; ++f) { fx.push_back(g_o[2][f]); CHECK(g_o[3][f] == g_o[2][f] && g_o[0][f] == 0.0f); }
  }
  int at = 0;
  for (int i = 1; i < (int)fx.size(); ++i) if (std::fabs(fx[i]) > std::fabs(fx[at])) at = i;
  CHECK(std::abs(at - 480) <= 2 && fx[at] > 0.4f);
  // a lock on the DELAY's FEEDBACK (param 1) through the lock service on step 4 of track 1: played on the tick
  CHECK(send({0x12, 9, 4, 1, 8192 >> 7, 8192 & 0x7F}));
  locks::tick(1, 4, true);
  CHECK(locks::value(9, 1) == 8192);
  block(64);
  CHECK(static_cast<dsp::Block*>(proc::slot(0, 0))->param(1) == 8192);

  // FREE slot 0 (owner 9): its points fade out (whoever owns them), then the block goes; the FILTER stays
  CHECK(send({0x31, 9, 0}));
  CHECK(dsp::slot(0, 0).state == dsp::kFading);
  CHECK(place(20, 9, 0, "DELAY") == -dsp::kFull);   // not free until it is gone
  for (int i = 0; i < 4; ++i) { quiet_in(); block(128); answers(); }
  CHECK(dsp::slot(0, 0).state == dsp::kEmpty && !proc::slot(0, 0) && dsp::slot(0, 3).state == dsp::kPlacedState);
  CHECK(route::point(0, 0).open == false && route::point(0, 4).open);   // the FILTER's return stays
  CHECK(place(21, 9, 0, "SHAPER") == 0);
  // another owner's FREE does nothing
  CHECK(!send({0x31, 8, 0x7F}));
  CHECK(dsp::slot(0, 0).state == dsp::kPlacedState);

  // the HELLO frees every slot (and the route closes every point)
  send({0x00, 0, 0, 0, 0, 1});
  answers();
  for (int i = 0; i < 4; ++i) { block(128); answers(); }
  CHECK(dsp::stats(0).used == 0 && !proc::any(0) && !route::any(0));
  for (int s = 0; s < dsp::kSlots; ++s) CHECK(place(30 + s, 7, 0x7F, "WIDTH") == s);
  CHECK(place(50, 7, 0x7F, "WIDTH") == -dsp::kFull);
  send({0x31, 7, 0x7F});
  for (int i = 0; i < 4; ++i) { block(128); answers(); }
  CHECK(dsp::stats(0).used == 0);

  test_trig();
  test_mods();
  test_poly();
  test_boxes();

  printf("test_dsp: OK (%lu placed, %lu freed, %lu refused)\n", (unsigned long)dsp::stats(0).placed,
         (unsigned long)dsp::stats(0).freed, (unsigned long)dsp::stats(0).refused);
  std::free(arena);
  return 0;
}
