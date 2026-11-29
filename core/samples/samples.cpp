// core/samples/samples.cpp - see samples.h.
#include "samples.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <atomic>

#include "../browse/browse.h"
#include "../msamp/sfz.h"
#include "../fmt/fmt.h"
#include "../platform.h"
#include "../device/device.h"

namespace core {
namespace samples {

namespace {
struct Entry {
  std::atomic<uint8_t> state{kEmpty};   // READY publishes pcm..rate (or inst) to the render side
  int8_t inst = -1;                     // an instrument's table (P.in), -1 a sample
  char path[kPathMax + 1];
  int16_t* pcm;
  uint32_t frames;
  uint8_t ch;
  float rate;
  uint32_t clm;   // a 'clm ' chunk's frame size (Serum's wavetables: "<!>2048"), 0 none
  bool has_loop;  // a smpl chunk's first loop (inclusive)
  uint32_t loop_s, loop_e;
};
// one box's pool (S8f, 2026-11-29): its entries, instruments, arena, project, list, answers; nothing shared with the other
// box's but the card's files (/Samples) and the card core's scratch buffers
struct ZoneRec { Layer z; uint8_t lokey, hikey, lovel, hivel; uint16_t seq_length, seq_position; float lorand, hirand; };
struct Inst { bool used; int n; ZoneRec r[kZones]; uint16_t seq[kZones]; };   // seq: each region's round robin count
// the load under way
struct Load {
  int i = -1;
  File f;
  uint32_t left;        // bytes of data still to read
  uint32_t frames, done;
  int bits, ch, fmt;    // fmt 1 PCM, 3 float
  int16_t* dst;
};
// answers (card core -> control core): a small ring
struct Answer { uint8_t n; uint8_t d[40]; };
constexpr int kAnswers = 16;
struct Pool {
  Entry e[kEntries];
  // the instruments' zones (card core writes one before its entry is READY; the render side reads)
  Inst in[kInstruments];
  uint8_t* arena;
  size_t bytes, used;
  const char* lists = "/.rytm/samples";   // in the box's own folder (device::state_path, the card core's CardScope)
  bool ok;
  std::atomic<uint32_t> want_project{0};
  std::atomic<bool> project_changed{false};
  uint32_t project;
  bool list_dirty;
  uint32_t retire_at;   // now_ms() before which retired memory is not reused
  bool retiring;
  Stats st;
  Load ld;
  Answer ans[kAnswers];
  std::atomic<int> ans_rd{0}, ans_wr{0};
};
Pool s_pool[kBoxes];
Pool* at(int b) { return b >= 0 && b < kBoxes ? &s_pool[b] : nullptr; }

void answer(Pool& P, const uint8_t* body, int n) {
  int w = P.ans_wr.load(std::memory_order_relaxed);
  if (w - P.ans_rd.load(std::memory_order_acquire) >= kAnswers || n > 40 - 7) return;
  Answer& a = P.ans[w % kAnswers];
  static const uint8_t hdr[] = {0xF0, 0x7D, 0x52, 0x54, 0x51, 0x01};
  memcpy(a.d, hdr, 6);
  for (int k = 0; k < n; ++k) a.d[6 + k] = body[k] & 0x7F;
  a.d[6 + n] = 0xF7;
  a.n = (uint8_t)(7 + n);
  P.ans_wr.store(w + 1, std::memory_order_release);
}

const char* base_name(const char* p) {
  const char* b = strrchr(p, '/');
  return b ? b + 1 : p;
}

void list_path(Pool& P, char* out, size_t cap, uint32_t project) { sniprintf(out, cap, "%s/%08lx.lst", P.lists, (unsigned long)project); }

void save_list(Pool& P) {
  if (!P.project) return;
  static char buf[kEntries * (kPathMax + 6)];
  size_t n = 0;
  for (int i = 0; i < kEntries; ++i) {
    if (P.e[i].state.load(std::memory_order_relaxed) == kEmpty) continue;
    n += (size_t)sniprintf(buf + n, sizeof buf - n, "%d %s\n", i, P.e[i].path);
  }
  char p[64];
  list_path(P, p, sizeof p, P.project);
  fmt::write_atomic(p, (const uint8_t*)buf, (uint32_t)n);
  P.list_dirty = false;
}

// every entry unpublished, the arena to be reused once kRetireMs has passed
void retire_all(Pool& P) {
  if (P.ld.i >= 0) { P.ld.f.close(); P.ld.i = -1; }
  for (Entry& e : P.e) { e.state.store(kEmpty, std::memory_order_release); e.path[0] = 0; e.pcm = nullptr; e.inst = -1; }
  for (Inst& n : P.in) n.used = false;   // (their zones are read only through a READY entry)
  if (P.used) {   // memory the render side may have read: reused once its last read is surely over
    P.retiring = true;
    P.retire_at = now_ms() + kRetireMs;
  }
}

void read_list(Pool& P, uint32_t project) {
  char p[64];
  list_path(P, p, sizeof p, project);
  fmt::recover(p);
  File f;
  if (!f.open(p, kRead)) return;
  static char buf[kEntries * (kPathMax + 6) + 1];
  uint64_t size = f.fileSize();
  if (size >= sizeof buf) size = sizeof buf - 1;
  int got = (int)f.read(buf, (size_t)size);
  f.close();
  if (got < 0) return;
  buf[got] = 0;
  for (char* line = buf; line && *line;) {
    char* nl = strchr(line, '\n');
    if (nl) *nl = 0;
    int i = 0, off = 0;
    while (line[off] >= '0' && line[off] <= '9' && off < 4) i = i * 10 + (line[off++] - '0');
    bool num = off > 0 && line[off] == ' ';
    if (num) ++off;
    if (num && i < kEntries && line[off] == '/' && strlen(line + off) <= (size_t)kPathMax) {
      strcpy(P.e[i].path, line + off);
      P.e[i].state.store(kListed, std::memory_order_release);
    }
    line = nl ? nl + 1 : nullptr;
  }
}

uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }

// opens entry i's WAV and finds its data: false (FAILED) for anything it does not read
// a smpl chunk of len bytes at the file's position (upstream msamp's audio_parse: 36 bytes, then the loops; the first
// loop's start and end, a loop when end > start); the file left after the chunk
bool read_smpl(Entry& e, File& f, uint32_t len) {
  const uint32_t at = f.curPosition();
  if (len >= 36 + 24) {
    uint8_t d[60];
    if (f.read(d, 60) != 60) return false;
    if (le32(d + 28) >= 1) {
      e.loop_s = le32(d + 36 + 8), e.loop_e = le32(d + 36 + 12);
      e.has_loop = e.loop_e > e.loop_s;
    }
  }
  f.seekSet(at + len + (len & 1));
  return true;
}

bool open_wav(Pool& P, int i) {
  Entry& e = P.e[i];
  Load& L = P.ld;
  if (!L.f.open(e.path, kRead)) return false;
  uint8_t h[12];
  if (L.f.read(h, 12) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) return false;
  bool have_fmt = false;
  float rate = 48000.0f;
  e.clm = 0;
  e.has_loop = false;
  for (;;) {
    uint8_t c[8];
    if (L.f.read(c, 8) != 8) return false;
    uint32_t len = le32(c + 4);
    if (!memcmp(c, "fmt ", 4)) {
      uint8_t f[40];
      uint32_t k = len < sizeof f ? len : sizeof f;
      if (len < 16 || L.f.read(f, k) != (int)k) return false;
      if (len > k) L.f.seekSet(L.f.curPosition() + (len - k));
      L.fmt = le16(f);
      if (L.fmt == 0xFFFE && len >= 26) L.fmt = le16(f + 24);   // WAVE_FORMAT_EXTENSIBLE: its sub-format
      L.ch = le16(f + 2);
      rate = (float)le32(f + 4);
      L.bits = le16(f + 14);
      have_fmt = true;
    } else if (!memcmp(c, "data", 4)) {
      if (!have_fmt || (L.ch != 1 && L.ch != 2) || rate < 1000.0f) return false;
      if (!((L.fmt == 1 && (L.bits == 8 || L.bits == 16 || L.bits == 24 || L.bits == 32)) || (L.fmt == 3 && L.bits == 32)))
        return false;
      uint32_t fb = (uint32_t)(L.bits / 8 * L.ch);
      uint64_t avail = L.f.fileSize() - L.f.curPosition();
      if (len > avail) len = (uint32_t)avail;
      L.frames = len / fb;
      if (L.frames > kMaxFrames) L.frames = kMaxFrames;
      L.left = L.frames * fb;
      L.done = 0;
      e.ch = (uint8_t)L.ch;
      e.rate = rate;
      // the chunks after the data (a smpl chunk is mostly there), then back to the data
      const uint32_t at = L.f.curPosition();
      L.f.seekSet(at + len + (len & 1));
      for (int g = 0; g < 64; ++g) {
        uint8_t c2[8];
        if (L.f.read(c2, 8) != 8) break;
        uint32_t l2 = le32(c2 + 4);
        if (!memcmp(c2, "smpl", 4)) { if (!read_smpl(e, L.f, l2)) break; }
        else L.f.seekSet(L.f.curPosition() + l2 + (l2 & 1));
      }
      if (e.has_loop && e.loop_e >= L.frames) e.has_loop = false;
      L.f.seekSet(at);
      return true;
    } else if (!memcmp(c, "smpl", 4)) {
      if (!read_smpl(e, L.f, len)) return false;
    } else if (!memcmp(c, "clm ", 4)) {   // upstream wav_read's clm_size: the number after "<!>"
      uint8_t t[64];
      uint32_t k = len < sizeof t ? len : sizeof t;
      if (L.f.read(t, k) != (int)k) return false;
      for (uint32_t q = 0; q + 3 < k; ++q) {
        if (t[q] != '<' || t[q + 1] != '!' || t[q + 2] != '>') continue;
        uint32_t v = 0, j = q + 3;
        while (j < k && t[j] >= '0' && t[j] <= '9' && v < 100000) v = v * 10 + (uint32_t)(t[j++] - '0');
        e.clm = v;
        break;
      }
      L.f.seekSet(L.f.curPosition() + (len - k) + (len & 1));
    } else {
      L.f.seekSet(L.f.curPosition() + len + (len & 1));
    }
  }
}

// upstream msamp's convert (sample16): 24 / 32-bit rounded, float x 32767 clamped
inline int16_t sample16(const uint8_t* p, int bits, int fmt) {
  int32_t x;
  switch (bits) {
    case 8: x = ((int32_t)p[0] - 128) << 8; break;
    case 16: x = (int16_t)le16(p); break;
    case 24: {
      int32_t y = (int32_t)((uint32_t)p[2] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 8);
      x = (y >> 16) + ((y >> 15) & 1);
      break;
    }
    default: {
      uint32_t u = le32(p);
      if (fmt == 3) {
        float f;
        memcpy(&f, &u, 4);
        float y = f * 32767.0f;
        x = (int32_t)(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
      } else {
        x = ((int32_t)u >> 16) + (((int32_t)u >> 15) & 1);
      }
    }
  }
  return (int16_t)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
}

int find_path(Pool& P, const char* p);

bool is_inst_path(const char* p) {
  size_t n = strlen(p);
  auto ends = [&](const char* x) {
    size_t k = strlen(x);
    if (n < k) return false;
    for (size_t i = 0; i < k; ++i) {
      char c = p[n - k + i];
      if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
      if (c != x[i]) return false;
    }
    return true;
  };
  return ends(".sfz") || ends(".elmulti");
}

// entry i, an instrument: its file parsed, its samples listed, its zones kept; false (FAILED) for one that does not
bool load_inst(Pool& P, int i) {
  Entry& e = P.e[i];
  static char text[65536];
  static msamp::Region regs[kZones];
  static char paths[kZones][msamp::kPath];
  int t = -1;
  for (int k = 0; k < kInstruments && t < 0; ++k) if (!P.in[k].used) t = k;
  if (t < 0) return false;
  File f;
  if (!f.open(e.path, kRead)) return false;
  uint64_t size = f.fileSize();
  if (size >= sizeof text) { f.close(); return false; }
  int got = f.read(text, (size_t)size);
  f.close();
  if (got <= 0) return false;
  char dir[kPathMax + 1];
  strcpy(dir, e.path);
  char* slash = strrchr(dir, '/');
  if (slash == dir) dir[1] = 0; else if (slash) *slash = 0;
  msamp::Desc d{};
  d.regions = regs;
  d.max_regions = kZones;
  d.samples = paths;
  d.max_samples = kZones;
  if (!msamp::parse(text, got, slash == dir ? "" : dir, &d)) return false;
  int ent[kZones];
  for (int k = 0; k < d.nsamples; ++k) {   // each sample a pool entry (found, or listed now)
    ent[k] = -1;
    if (strlen(paths[k]) > (size_t)kPathMax || strstr(paths[k], "/..")) continue;
    int j = find_path(P, paths[k]);
    for (int q = 0; q < kEntries && j < 0; ++q)
      if (P.e[q].state.load(std::memory_order_relaxed) == kEmpty) {
        j = q;
        strcpy(P.e[q].path, paths[k]);
        P.e[q].inst = -1;
        P.e[q].state.store(kListed, std::memory_order_release);
        P.list_dirty = true;
      }
    ent[k] = j;
  }
  // each sample's loop when its file has none: the first region on it with a loop_end (upstream plan_sample)
  static bool il[kZones];
  static uint32_t ils[kZones], ile[kZones];
  for (int k = 0; k < d.nsamples; ++k) {
    il[k] = false;
    for (int r = 0; r < d.nregions; ++r) {
      const msamp::Region& g = regs[r];
      if (g.sample != k || g.loop_end == msamp::kUnset) continue;
      ils[k] = g.loop_start == msamp::kUnset ? g.offset : g.loop_start, ile[k] = g.loop_end;
      il[k] = ile[k] > ils[k];
      break;
    }
  }
  Inst& in = P.in[t];
  in.n = 0;
  for (int k = 0; k < d.nregions && in.n < kZones; ++k) {
    const msamp::Region& r = regs[k];
    if (r.sample < 0 || r.sample >= d.nsamples || ent[r.sample] < 0) continue;
    in.seq[in.n] = 0;
    ZoneRec& z = in.r[in.n++];
    z.lokey = r.lokey; z.hikey = r.hikey; z.lovel = r.lovel; z.hivel = r.hivel;
    z.seq_length = r.seq_length;
    z.seq_position = r.seq_position;
    z.lorand = r.lorand, z.hirand = r.hirand;
    Layer& y = z.z;
    y.entry = (uint8_t)ent[r.sample];
    y.keycenter = r.keycenter;
    y.trigger = r.trigger;
    y.loop_mode = r.loop_mode;
    y.transpose = r.transpose, y.pitch_keytrack = r.pitch_keytrack;
    y.tune = r.tune, y.volume = r.volume, y.amplitude = r.amplitude;
    y.pan = r.pan, y.width = r.width, y.position = r.position, y.amp_veltrack = r.amp_veltrack;
    y.offset = r.offset;
    y.end = r.end == msamp::kUnset ? kNone : r.end;
    y.loop_start = r.loop_start == msamp::kUnset ? kNone : r.loop_start;
    y.loop_end = r.loop_end == msamp::kUnset ? kNone : r.loop_end;
    y.attack = r.attack, y.hold = r.hold, y.decay = r.decay, y.sustain = r.sustain, y.release = r.release;
    y.iloop = il[r.sample], y.iloop_s = ils[r.sample], y.iloop_e = ile[r.sample];
  }
  if (!in.n) return false;
  in.used = true;
  e.inst = (int8_t)t;
  e.pcm = nullptr;
  e.frames = (uint32_t)in.n;
  e.ch = 0;
  e.rate = 0.0f;
  return true;
}

// one step of the load under way, or the next entry's start
bool load_step(Pool& P) {
  Load& L = P.ld;
  if (L.i < 0) {
    for (int i = 0; i < kEntries; ++i) {
      if (P.e[i].state.load(std::memory_order_relaxed) != kListed) continue;
      P.e[i].state.store(kLoading, std::memory_order_relaxed);
      if (is_inst_path(P.e[i].path)) {   // an instrument: in one step (its samples load after it, as entries)
        bool ok = load_inst(P, i);
        P.e[i].state.store(ok ? kReady : kFailed, std::memory_order_release);
        if (ok) ++P.st.loads; else ++P.st.fails;
        if (P.list_dirty) save_list(P);
        return true;
      }
      L.i = i;
      if (!open_wav(P, i)) {
        L.f.close();
        P.e[i].state.store(kFailed, std::memory_order_release);
        ++P.st.fails;
        L.i = -1;
        return true;
      }
      size_t need = (size_t)L.frames * L.ch * 2;
      if (P.used + need > P.bytes) {
        L.f.close();
        P.e[i].state.store(kTooBig, std::memory_order_release);
        ++P.st.fails;
        L.i = -1;
        return true;
      }
      L.dst = (int16_t*)(P.arena + P.used);
      P.used += (need + 63) & ~(size_t)63;
      return true;
    }
    return false;
  }
  static uint8_t buf[kChunk];
  const int fb = L.bits / 8 * L.ch;
  uint32_t want = L.left < kChunk ? L.left : kChunk;
  want -= want % (uint32_t)fb;
  int got = want ? L.f.read(buf, want) : 0;
  if (got <= 0 && L.left) {   // a short file or a card error: what came is the sample
    L.frames = L.done;
    L.left = 0;
  }
  const int bs = L.bits / 8;
  for (int k = 0; k + fb <= got; k += fb, ++L.done)
    for (int c = 0; c < L.ch; ++c) L.dst[(size_t)L.done * L.ch + c] = sample16(buf + k + c * bs, L.bits, L.fmt);
  L.left -= got > 0 ? (uint32_t)got : 0;
  if (L.left == 0) {
    Entry& e = P.e[L.i];
    L.f.close();
    e.pcm = L.dst;
    e.frames = L.done;
    e.state.store(L.done ? kReady : kFailed, std::memory_order_release);
    if (L.done) ++P.st.loads; else ++P.st.fails;
    L.i = -1;
  }
  return true;
}

int find_path(Pool& P, const char* p) {
  for (int i = 0; i < kEntries; ++i)
    if (P.e[i].state.load(std::memory_order_relaxed) != kEmpty && !strcmp(P.e[i].path, p)) return i;
  return -1;
}

// SADD's and SADDB's common end: p listed (or found), answered 76; p null: bad path
void add(Pool& P, uint8_t seq, uint8_t owner, const char* p) {
  uint8_t body[5] = {kIndex, seq, owner, 0x7F, kBad};
  if (!p || strstr(p, "/..")) { answer(P, body, 5); return; }
  int i = find_path(P, p);
  if (i < 0) {
    File f;
    if (!f.open(p, kRead) || f.isDir()) {
      f.close();
      body[4] = kMissing;
      answer(P, body, 5);
      return;
    }
    f.close();
    for (int k = 0; k < kEntries && i < 0; ++k)
      if (P.e[k].state.load(std::memory_order_relaxed) == kEmpty) i = k;
    if (i < 0) { body[4] = kFull; answer(P, body, 5); return; }
    strcpy(P.e[i].path, p);
    P.e[i].state.store(kListed, std::memory_order_release);
    ++P.st.adds;
    save_list(P);
  }
  body[3] = (uint8_t)i;
  body[4] = kOk;
  answer(P, body, 5);
}
}  // namespace

bool is_samples_op(uint8_t op) { return op == kAdd || op == kDrop || op == kInfo || op == kAddRef; }

bool begin(int box, void* arena, size_t bytes, const char* lists) {
  Pool* x = at(box);
  if (!x) return false;
  Pool& P = *x;
  uintptr_t a = ((uintptr_t)arena + 63) & ~(uintptr_t)63;
  if (!arena || bytes < 128 + (a - (uintptr_t)arena)) return false;
  P.arena = (uint8_t*)a;
  P.bytes = bytes - (a - (uintptr_t)arena);
  P.used = 0;
  if (lists) P.lists = lists;
  P.ok = true;
  return true;
}
bool ready(int box) { Pool* x = at(box); return x && x->ok; }

void on_project(int box, uint32_t project) {
  Pool* x = at(box);
  if (!x) return;
  Pool& P = *x;
  P.want_project.store(project, std::memory_order_relaxed);
  P.project_changed.store(true, std::memory_order_release);
}

bool card_op(int box, const uint8_t* m, int n) {
  Pool* x = at(box);
  if (!x) return false;
  Pool& P = *x;
  device::CardScope cs(box);   // its list and its relative names in the box's own folder
  if (n < 9 || m[n - 1] != 0xF7) return false;
  const uint8_t op = m[6];
  if (op == kAdd) {
    if (n < 11) return false;
    uint8_t seq = m[7], owner = m[8];
    int pl = n - 10;
    char p[kPathMax + 1];
    if (!P.ok || pl < 2 || pl > kPathMax || m[9] != '/') return add(P, seq, owner, nullptr), true;
    for (int k = 0; k < pl; ++k) {
      char c = (char)m[9 + k];
      if (c < 0x20 || c == 0x7F) return add(P, seq, owner, nullptr), true;
      p[k] = c;
    }
    p[pl] = 0;
    add(P, seq, owner, p);
    return true;
  }
  if (op == kAddRef) {   // 3D SADDB <seq> <owner> <folder hi lo> <file hi lo>: a file core/browse listed
    if (n < 14) return false;
    uint8_t seq = m[7], owner = m[8];
    int folder = (m[9] & 0x7F) << 7 | (m[10] & 0x7F), file = (m[11] & 0x7F) << 7 | (m[12] & 0x7F);
    char p[512];
    if (!P.ok) return add(P, seq, owner, nullptr), true;
    if (!browse::file_path(folder, file, p, sizeof p)) {
      uint8_t body[5] = {kIndex, seq, owner, 0x7F, kMissing};
      answer(P, body, 5);
      return true;
    }
    add(P, seq, owner, strlen(p) <= (size_t)kPathMax ? p : nullptr);   // longer than a pool entry keeps: bad path
    return true;
  }
  if (op == kDrop) {
    int i = m[8];
    if (i < kEntries && P.e[i].state.load(std::memory_order_relaxed) != kEmpty) {
      if (P.ld.i == i) { P.ld.f.close(); P.ld.i = -1; }
      P.e[i].state.store(kEmpty, std::memory_order_release);
      P.e[i].path[0] = 0;
      P.e[i].inst = -1;   // (its zone table stays taken until the next project: the render side may be reading it)
      ++P.st.drops;
      save_list(P);
    }
    return true;
  }
  if (op == kInfo) {
    if (n < 11) return false;
    int i = m[9];
    uint8_t b[9 + 16] = {kName, m[7], m[8], (uint8_t)(i & 0x7F), 0, 0, 0, 0, 0};
    int nb = 9;
    if (i < kEntries) {
      const Entry& e = P.e[i];
      uint8_t st = e.state.load(std::memory_order_acquire);
      uint32_t fr = st == kReady ? e.frames : 0;
      b[4] = st;
      b[5] = (uint8_t)(fr >> 21 & 0x7F); b[6] = (uint8_t)(fr >> 14 & 0x7F); b[7] = (uint8_t)(fr >> 7 & 0x7F);
      b[8] = (uint8_t)(fr & 0x7F);
      if (st != kEmpty)
        for (const char* s = base_name(e.path); *s && nb < 9 + 16; ++s) b[nb++] = (uint8_t)(*s & 0x7F);
    }
    answer(P, b, nb);
    return true;
  }
  return false;
}

namespace {
bool poll_pool(int box) {
  Pool& P = s_pool[box];
  if (!P.ok) return false;
  device::CardScope cs(box);
  if (P.project_changed.exchange(false, std::memory_order_acq_rel)) {
    uint32_t p = P.want_project.load(std::memory_order_relaxed);
    if (p != P.project) {
      retire_all(P);
      P.project = p;
      P.st.project = p;
      if (p) read_list(P, p);
      return true;
    }
  }
  if (P.retiring) {
    if ((int32_t)(now_ms() - P.retire_at) < 0) return false;
    P.retiring = false;
    P.used = 0;
  }
  return load_step(P);
}
int s_next;   // the box card_poll serves first (the two take turns)
}  // namespace

bool card_poll() {
  for (int k = 0; k < kBoxes; ++k) {
    int b = (s_next + k) % kBoxes;
    if (poll_pool(b)) { s_next = (b + 1) % kBoxes; return true; }
  }
  return false;
}

int take_answer(int box, uint8_t* out, int cap) {
  Pool* x = at(box);
  if (!x) return 0;
  Pool& P = *x;
  int r = P.ans_rd.load(std::memory_order_relaxed);
  if (r == P.ans_wr.load(std::memory_order_acquire)) return 0;
  const Answer& a = P.ans[r % kAnswers];
  if (a.n > cap) return 0;
  memcpy(out, a.d, a.n);
  int n = a.n;
  P.ans_rd.store(r + 1, std::memory_order_release);
  return n;
}

bool instrument(int box, int i) {
  Pool* x = at(box);
  return x && i >= 0 && i < kEntries && x->e[i].state.load(std::memory_order_acquire) == kReady && x->e[i].inst >= 0;
}
int layers(int box, int i, int key, int vel, int trigger, float r01, Layer* out, int max) {
  if (!instrument(box, i)) return 0;
  Pool& P = s_pool[box];
  Inst& in = P.in[P.e[i].inst];
  int n = 0;
  for (int k = 0; k < in.n && n < max; ++k) {   // upstream play_key
    const ZoneRec& r = in.r[k];
    if (r.z.trigger != trigger || key < r.lokey || key > r.hikey || vel < r.lovel || vel > r.hivel) continue;
    uint16_t c = ++in.seq[k];
    if (r.seq_length > 1 && (c - 1) % r.seq_length != (uint32_t)(r.seq_position - 1) % r.seq_length) continue;
    if (r01 < r.lorand || r01 >= r.hirand) continue;
    out[n++] = r.z;
  }
  return n;
}

bool get(int box, int i, View* v) {
  Pool* x = at(box);
  if (!x || i < 0 || i >= kEntries) return false;
  Pool& P = *x;
  const Entry& e = P.e[i];
  if (e.state.load(std::memory_order_acquire) != kReady || e.inst >= 0) return false;
  v->pcm = e.pcm;
  v->frames = e.frames;
  v->ch = e.ch;
  v->rate = e.rate;
  v->clm = e.clm;
  v->has_loop = e.has_loop;
  v->loop_s = e.loop_s, v->loop_e = e.loop_e;
  return true;
}

Stats stats(int box) {
  Pool* x = at(box);
  if (!x) return Stats{};
  Pool& P = *x;
  Stats s = P.st;
  s.bytes_used = (uint32_t)(P.used > 0xFFFFFFFFu ? 0xFFFFFFFFu : P.used);
  s.bytes_total = (uint32_t)(P.bytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : P.bytes);
  s.listed = s.ready = 0;
  for (const Entry& e : P.e) {
    uint8_t st = e.state.load(std::memory_order_relaxed);
    s.listed += st != kEmpty;
    s.ready += st == kReady;
  }
  return s;
}
State state(int box, int i) { Pool* x = at(box); return !x || i < 0 || i >= kEntries ? kEmpty : (State)x->e[i].state.load(std::memory_order_acquire); }
const char* path(int box, int i) { Pool* x = at(box); return !x || i < 0 || i >= kEntries ? "" : x->e[i].path; }

bool list_file(int box, uint32_t project, char* out, int cap) {
  Pool* x = at(box);
  if (!x || !project || cap < 1) return false;
  list_path(*x, out, (size_t)cap, project);
  return true;
}
int parse_list(const char* t, uint32_t n, Row* rows, int max) {
  int k = 0;
  bool seen[kEntries] = {};
  for (uint32_t i = 0; i < n && k < max;) {
    uint32_t e = i;
    while (e < n && t[e] != '\n') ++e;
    uint32_t le = e > i && t[e - 1] == '\r' ? e - 1 : e;
    int idx = 0, off = 0;
    while (i + off < le && t[i + off] >= '0' && t[i + off] <= '9' && off < 4) idx = idx * 10 + (t[i + off++] - '0');
    const uint32_t ps = i + off + 1, pl = le > ps ? le - ps : 0;
    if (off > 0 && i + off < le && t[i + off] == ' ' && idx < kEntries && !seen[idx] && pl && pl <= (uint32_t)kPathMax &&
        t[ps] == '/') {
      rows[k].index = (uint8_t)idx;
      memcpy(rows[k].path, t + ps, pl);
      rows[k].path[pl] = 0;
      seen[idx] = true;
      ++k;
    }
    i = e + 1;
  }
  return k;
}
int format_list(const Row* rows, int n, char* out, int cap) {
  int at = 0;
  for (int i = 0; i < n; ++i) {
    int w = sniprintf(out + at, (size_t)(cap - at), "%d %s\n", rows[i].index, rows[i].path);
    if (w < 0 || w >= cap - at) return -1;
    at += w;
  }
  return at;
}

void reset_for_tests() {
  s_next = 0;
  for (Pool& P : s_pool) {
  if (P.ld.i >= 0) { P.ld.f.close(); P.ld.i = -1; }
  for (Entry& e : P.e) { e.state.store(kEmpty); e.path[0] = 0; e.pcm = nullptr; e.inst = -1; }
  for (Inst& n : P.in) n.used = false;
  P.used = 0;
  P.project = 0;
  P.retiring = false;
  P.project_changed.store(false);
  P.ans_rd.store(0);
  P.ans_wr.store(0);
  P.st = Stats{};
  }
}

}  // namespace samples
}  // namespace core
