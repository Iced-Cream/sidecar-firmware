// core/recstream/recstream.cpp - see recstream.h.
#include "recstream.h"

#include <stdio.h>
#include <string.h>

#include <atomic>

#include "../clock/clock.h"
#include "../device/device.h"
#include "../platform.h"
#include "../rec/rec_wav.h"
#include "../route/route.h"

namespace core {
namespace recstream {
namespace {

// One stream. The state is the one word both sides change, always by compare-and-swap:
//   render  kFree / kDone / kFailed -> kOpening (open), kOpening / kRecording -> kClosing (close)
//   card    kOpening -> kRecording or kFailed (the file opened or not), kOpening / kRecording -> kClosing (the block
//           went, the WAV is full), kRecording -> kFailed (a card error), kClosing -> kDone or kFailed (finished)
// The render side owns name..pend and wr; the card side owns rd and everything after it. A stream in kFree / kDone /
// kFailed is the render side's alone (the card core never touches it), so open() resets the ring there.
struct Stream {
  std::atomic<uint8_t> st{kFree};
  // render side's (written before kOpening is published)
  uint8_t slot = 0, ch = 0, bits = 0;
  uint16_t gen = 0;
  uint32_t serial = 0;        // core/proc serial of the slot at open
  char name[kNameMax + 1] = {};
  uint64_t pend = 0;          // frames owed as silence (render side; read by the card side once kClosing is seen)
  std::atomic<uint64_t> wr{0};
  // card side's
  std::atomic<uint64_t> rd{0};
  File f;
  bool is_open = false;
  bool ended_by_card = false; // kClosing set by the card side (grace before the finish)
  uint32_t closing_ms = 0, last_ms = 0;
  uint64_t data = 0;          // bytes of data written after the header
  uint64_t frames = 0, lost = 0;   // for View (card side's frames; lost published by the render side)
  std::atomic<uint64_t> lost_r{0};
  char path[64] = {};
};
struct Box {
  uint8_t* mem = nullptr;
  uint32_t cap = 0;           // each ring's bytes
  Stream s[kStreams];
  Stats st{};
};
Box g_box[kBoxes];
int g_next;                   // card_poll's turn: box * kStreams + stream
uint8_t g_zero[4096];

Box* at(int b) { return b >= 0 && b < kBoxes && g_box[b].mem ? &g_box[b] : nullptr; }
uint8_t* ring(Box& B, int i) { return B.mem + (size_t)i * B.cap; }
uint32_t frame_bytes(const Stream& s) { return (uint32_t)s.ch * (s.bits / 8u); }
bool cas(Stream& s, uint8_t from, uint8_t to) { return s.st.compare_exchange_strong(from, to, std::memory_order_acq_rel); }

bool name_ok(const char* n) {
  if (!n) return false;
  int len = 0, slash = 0, seg = 0;
  for (; n[len]; ++len) {
    char c = n[len];
    if (len >= kNameMax) return false;
    if (c == '/') {
      if (++slash > 1 || seg == 0) return false;
      seg = 0;
      continue;
    }
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    ++seg;
  }
  return len > 0 && seg > 0;
}
int handle(int i, uint16_t gen) { return (int)gen << 4 | i; }
Stream* by_handle(Box& B, int slot, int h) {
  if (h <= 0) return nullptr;
  int i = h & 15;
  if (i >= kStreams) return nullptr;
  Stream& s = B.s[i];
  if ((uint16_t)(h >> 4) != s.gen || s.slot != slot) return nullptr;
  return &s;
}

// ---- render side: bytes into the ring ----
inline int32_t to_int(float x, int bits) {
  if (x > 1.0f) x = 1.0f;
  if (x < -1.0f) x = -1.0f;
  float full = bits == 16 ? 32767.0f : 8388607.0f;
  float v = x * full;
  return (int32_t)(v >= 0 ? v + 0.5f : v - 0.5f);
}
// n bytes at the ring's write position (room checked by the caller)
void put(Box& B, int i, Stream& s, uint64_t w, const uint8_t* p, uint32_t n) {
  uint8_t* r = ring(B, i);
  uint32_t at = (uint32_t)(w % B.cap), first = B.cap - at < n ? B.cap - at : n;
  if (p) memcpy(r + at, p, first), memcpy(r, p + first, n - first);
  else memset(r + at, 0, first), memset(r, 0, n - first);
}

// ---- card side ----
void close_file(Stream& s, bool ok_so_far, Stats& st) {
  bool ok = ok_so_far;
  if (s.is_open) {
    uint8_t h[recwav::kHeader];
    uint32_t align = frame_bytes(s);
    uint64_t d = s.data > recwav::placeholder(align) ? recwav::placeholder(align) : s.data;
    recwav::build(h, s.ch, s.bits, (uint32_t)(d / align * align));
    ok = s.f.seekSet(0) && s.f.write(h, recwav::kHeader) == recwav::kHeader && ok;
    ok = s.f.close() && ok;
    s.is_open = false;
  }
  uint8_t was = kClosing;
  s.st.compare_exchange_strong(was, ok ? kDone : kFailed, std::memory_order_acq_rel);
  if (ok) ++st.done;
  else ++st.failed;
}
// the path for a new file: /.rytm/rec/<name>.wav, or <name>_2 .. _99 when that is taken; its folder made
bool new_path(Stream& s) {
  Fs fs;
  char dir[64];
  sniprintf(dir, sizeof dir, "/.rytm/rec/%s", s.name);
  char* slash = strrchr(dir, '/');
  *slash = 0;
  if (!fs.exists(dir) && !fs.mkdir(dir)) return false;
  for (int k = 1; k < 100; ++k) {
    if (k == 1) sniprintf(s.path, sizeof s.path, "/.rytm/rec/%s.wav", s.name);
    else sniprintf(s.path, sizeof s.path, "/.rytm/rec/%s_%d.wav", s.name, k);
    if (fs.lookup(s.path) == 0) return true;
  }
  return false;
}
bool start(Stream& s, Stats& st) {
  s.data = s.frames = 0;
  s.ended_by_card = false;
  s.path[0] = 0;
  if (!new_path(s) || !s.f.open(s.path, kReadWrite)) return false;
  uint8_t h[recwav::kHeader];
  recwav::build(h, s.ch, s.bits, recwav::placeholder(frame_bytes(s)));
  if (s.f.write(h, recwav::kHeader) != recwav::kHeader) { s.f.close(); return false; }
  s.is_open = true;
  s.last_ms = now_ms();
  ++st.opened;
  return true;
}
// n bytes to the file (data or silence); false: a card error
bool emit(Stream& s, const uint8_t* p, uint32_t n, Stats& st) {
  if (s.f.write(p, n) != n) return false;
  s.data += n;
  s.frames = s.data / frame_bytes(s);
  st.bytes += n;
  ++st.writes;
  s.last_ms = now_ms();
  return true;
}
// one piece of the ring to the card (at most kPiece, never past the ring's end); false: a card error. *did: wrote.
bool drain_piece(Box& B, int i, Stream& s, bool all, bool* did) {
  uint64_t r = s.rd.load(std::memory_order_relaxed), w = s.wr.load(std::memory_order_acquire);
  uint64_t avail = w - r;
  *did = false;
  if (!avail) return true;
  if (!all && avail < kPiece && (uint32_t)(now_ms() - s.last_ms) < kFlushMs) return true;
  uint32_t at = (uint32_t)(r % B.cap);
  uint32_t n = avail > kPiece ? kPiece : (uint32_t)avail;
  if (n > B.cap - at) n = B.cap - at;
  uint64_t room = recwav::placeholder(frame_bytes(s)) - (s.data < recwav::placeholder(frame_bytes(s)) ? s.data : recwav::placeholder(frame_bytes(s)));
  if (n > room) n = (uint32_t)room;
  if (!n) return true;
  if (!emit(s, ring(B, i) + at, n, B.st)) return false;
  s.rd.store(r + n, std::memory_order_release);
  *did = true;
  return true;
}
bool wav_full(const Stream& s) { return s.data >= recwav::placeholder(frame_bytes(s)); }

// one step of stream i of box b; true: something was done
bool step(int b, int i) {
  Box& B = g_box[b];
  Stream& s = B.s[i];
  uint8_t st = s.st.load(std::memory_order_acquire);
  if (st == kOpening) {
    device::CardScope cs(b);   // "/.rytm/..." in the box's own folder
    if (!start(s, B.st)) {
      if (cas(s, kOpening, kFailed)) ++B.st.failed;
      return true;
    }
    cas(s, kOpening, kRecording);   // (false: closed before the file opened; kClosing finishes it with what the ring holds)
    return true;
  }
  if (st != kRecording && st != kClosing) return false;
  // the block that opened it went (freed, or placed again in the same slot): the card side ends it
  if (st == kRecording) {
    bool gone = proc::slot(b, s.slot) == nullptr || proc::serial(b, s.slot) != s.serial;
    if (gone || wav_full(s)) {
      if (cas(s, kRecording, kClosing)) {
        s.ended_by_card = true;
        s.closing_ms = now_ms();
        if (gone) ++B.st.ended_gone;
        else ++B.st.ended_full;
      }
      return true;
    }
  }
  device::CardScope cs(b);
  if (st == kClosing && !s.is_open) {   // closed before its file was made (a closed stream never is kClosing again)
    if (!start(s, B.st)) close_file(s, false, B.st);
    return true;
  }
  bool did = false;
  if (st == kRecording) {
    if (!drain_piece(B, i, s, false, &did)) {
      if (cas(s, kRecording, kClosing)) close_file(s, false, B.st);
      return true;
    }
    return did;
  }
  // kClosing: past the grace when the card side ended it, then the ring, the silence owed, the header
  if (s.ended_by_card && (uint32_t)(now_ms() - s.closing_ms) < kGraceMs) return false;
  if (!drain_piece(B, i, s, true, &did)) { close_file(s, false, B.st); return true; }
  if (did) return true;
  if (s.rd.load(std::memory_order_relaxed) != s.wr.load(std::memory_order_acquire)) return false;   // (the WAV is full)
  uint64_t owed = s.pend * frame_bytes(s);
  if (owed && !wav_full(s)) {
    uint64_t room = recwav::placeholder(frame_bytes(s)) - s.data;
    uint32_t n = owed > sizeof g_zero ? (uint32_t)(sizeof g_zero / frame_bytes(s) * frame_bytes(s)) : (uint32_t)owed;
    if (n > room) n = (uint32_t)(room / frame_bytes(s) * frame_bytes(s));
    if (n) {
      if (!emit(s, g_zero, n, B.st)) { close_file(s, false, B.st); return true; }
      s.pend -= n / frame_bytes(s);   // (the render side no longer writes it: the stream is closing)
      return true;
    }
  }
  s.lost = s.lost_r.load(std::memory_order_relaxed);
  close_file(s, true, B.st);
  return true;
}
}  // namespace

bool begin(int box, void* mem, size_t bytes) {
  if (box < 0 || box >= kBoxes || !mem || bytes < kMinBytes) return false;
  Box& B = g_box[box];
  B.cap = (uint32_t)((bytes / kStreams) > 0x7FFFFFFFu ? 0x7FFFFFFFu : bytes / kStreams);
  B.cap -= B.cap % 12;   // whole frames of every shape (1-2 channels x 2-3 bytes) in a ring
  B.mem = (uint8_t*)mem;
  return true;
}
bool ready(int box) { return at(box) != nullptr; }

int open(int box, int slot, const char* name, int channels, int bits) {
  Box* x = at(box);
  if (!x) {
    if (box >= 0 && box < kBoxes) ++g_box[box].st.refused;
    return -1;
  }
  Box& B = *x;
  if (slot < 0 || slot >= proc::kSlots || (channels != 1 && channels != 2) || (bits != 16 && bits != 24) || !name_ok(name)) {
    ++B.st.refused;
    return -1;
  }
  for (int i = 0; i < kStreams; ++i) {
    Stream& s = B.s[i];
    uint8_t st = s.st.load(std::memory_order_acquire);
    if (st != kFree && st != kDone && st != kFailed) continue;
    s.slot = (uint8_t)slot, s.ch = (uint8_t)channels, s.bits = (uint8_t)bits;
    s.gen = (uint16_t)(s.gen + 1);
    if (!s.gen) s.gen = 1;   // a handle is never 0
    s.serial = proc::serial(box, slot);
    strncpy(s.name, name, kNameMax);
    s.name[kNameMax] = 0;
    s.pend = 0;
    s.lost_r.store(0, std::memory_order_relaxed);
    s.wr.store(0, std::memory_order_relaxed);
    s.rd.store(0, std::memory_order_relaxed);
    s.st.store(kOpening, std::memory_order_release);
    return handle(i, s.gen);
  }
  ++B.st.refused;
  return -1;
}

int write(int box, int slot, int h, const float* const* planes, int frames) {
  Box* x = at(box);
  if (!x || frames < 0) return -1;
  Box& B = *x;
  Stream* sp = by_handle(B, slot, h);
  if (!sp) return -1;
  Stream& s = *sp;
  uint8_t st = s.st.load(std::memory_order_acquire);
  if (st != kOpening && st != kRecording) return -1;
  if (!planes || !planes[0] || (s.ch == 2 && !planes[1])) return -1;
  int i = h & 15;
  uint32_t fb = frame_bytes(s);
  uint64_t w = s.wr.load(std::memory_order_relaxed), r = s.rd.load(std::memory_order_acquire);
  uint64_t room = (B.cap - (w - r)) / fb;
  // the silence owed first, so the file keeps time
  if (s.pend) {
    uint64_t n = s.pend < room ? s.pend : room;
    if (n) {
      for (uint64_t left = n * fb; left;) {
        uint32_t k = left > 65536 ? 65536 : (uint32_t)left;
        put(B, i, s, w, nullptr, k);
        w += k, left -= k;
      }
      s.pend -= n, room -= n;
    }
  }
  int take = s.pend ? 0 : (int)((uint64_t)frames < room ? (uint64_t)frames : room);
  uint8_t buf[6 * 32];
  for (int f0 = 0; f0 < take; f0 += 32) {
    int m = take - f0 < 32 ? take - f0 : 32;
    uint8_t* p = buf;
    for (int f = f0; f < f0 + m; ++f)
      for (int c = 0; c < s.ch; ++c) {
        int32_t v = to_int(planes[c][f], s.bits);
        *p++ = (uint8_t)v, *p++ = (uint8_t)(v >> 8);
        if (s.bits == 24) *p++ = (uint8_t)(v >> 16);
      }
    put(B, i, s, w, buf, (uint32_t)(p - buf));
    w += (uint32_t)(p - buf);
  }
  if (take < frames) {
    s.pend += (uint64_t)(frames - take);
    s.lost_r.store(s.lost_r.load(std::memory_order_relaxed) + (uint64_t)(frames - take), std::memory_order_relaxed);
    B.st.lost += (uint64_t)(frames - take);
  }
  s.wr.store(w, std::memory_order_release);
  return take;
}

bool close(int box, int slot, int h) {
  Box* x = at(box);
  if (!x) return false;
  Stream* sp = by_handle(*x, slot, h);
  if (!sp) return false;
  return cas(*sp, kOpening, kClosing) || cas(*sp, kRecording, kClosing);
}

int state(int box, int slot, int h) {
  Box* x = at(box);
  if (!x) return kGone;
  Stream* sp = by_handle(*x, slot, h);
  return sp ? (int)sp->st.load(std::memory_order_acquire) : (int)kGone;
}

unsigned transport(int box) {
  if (box < 0 || box >= clock::kSlots) return 0;
  const clock::Clock& c = clock::slot(box);   // the box's own clock (core/clock: one per link slot, never shared)
  return (unsigned)c.play_state() | (c.starts() & 0xFFFFFFu) << 8;
}

bool card_poll() {
  constexpr int kAll = kBoxes * kStreams;
  for (int k = 0; k < kAll; ++k) {
    int n = (g_next + k) % kAll, b = n / kStreams, i = n % kStreams;
    if (!g_box[b].mem) continue;
    if (step(b, i)) { g_next = (n + 1) % kAll; return true; }
  }
  return false;
}

bool stream(int box, int i, View* v) {
  Box* x = at(box);
  if (!x || i < 0 || i >= kStreams || !v) return false;
  Stream& s = x->s[i];
  v->state = s.st.load(std::memory_order_acquire);
  v->slot = s.slot, v->channels = s.ch, v->bits = s.bits;
  memcpy(v->path, s.path, sizeof v->path);
  v->path[sizeof v->path - 1] = 0;
  v->frames = s.frames;
  v->lost = s.lost_r.load(std::memory_order_relaxed);
  return true;
}
Stats stats(int box) { return box >= 0 && box < kBoxes ? g_box[box].st : Stats{}; }

void reset_for_tests() {
  for (Box& B : g_box) {
    for (Stream& s : B.s) {
      if (s.is_open) s.f.close();
      s.is_open = false;
      s.st.store(kFree);
      s.wr.store(0), s.rd.store(0);
      s.pend = 0, s.data = s.frames = 0;
      s.path[0] = 0;
    }
    B.mem = nullptr, B.cap = 0, B.st = Stats{};
  }
  g_next = 0;
}

}  // namespace recstream
}  // namespace core

// ---- the shipped-code imports: the block whose process() runs now ----
using namespace core;
extern "C" {
int scx_rec_open(const char* name, int channels, int bits) {
  int b, s;
  return proc::current(&b, &s) ? recstream::open(b, s, name, channels, bits) : -1;
}
int scx_rec_write(int h, const float* const* planes, int frames) {
  int b, s;
  return proc::current(&b, &s) ? recstream::write(b, s, h, planes, frames) : -1;
}
int scx_rec_close(int h) {
  int b, s;
  return proc::current(&b, &s) && recstream::close(b, s, h) ? 1 : 0;
}
int scx_rec_state(int h) {
  int b, s;
  return proc::current(&b, &s) ? recstream::state(b, s, h) : (int)recstream::kGone;
}
unsigned scx_in_mask(void) {
  int b;
  return proc::current(&b, nullptr) ? route::in_mask(b) : 0u;
}
unsigned scx_transport(void) {
  int b;
  return proc::current(&b, nullptr) ? recstream::transport(b) : 0u;
}
}
