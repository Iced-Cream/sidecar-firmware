// core/bulk/bulk.cpp - see bulk.h. (The transfer as core/code's card_offer / card_chunk / card_commit, generalised.)
#include "bulk.h"

#include <string.h>

#include "../kv/kv.h"
#include "../lib/sha256.h"
#include "../platform.h"

namespace core {
namespace bulk {

namespace {
constexpr uint8_t kVer = 1;
constexpr int kAnsMax = 7 + 7 + 128 + 1;   // a 6D CHUNK: header, seq owner offset, 112 bytes 7-in-8, F7

template <class T, uint32_t N>
struct Ring {   // single producer (card core), single consumer (control core)
  T buf[N];
  alignas(64) uint32_t wr = 0;
  alignas(64) uint32_t rd = 0;
  bool push(const T& v) {
    uint32_t w = __atomic_load_n(&wr, __ATOMIC_RELAXED), r = __atomic_load_n(&rd, __ATOMIC_ACQUIRE);
    if (w - r >= N) return false;
    buf[w % N] = v;
    __atomic_store_n(&wr, w + 1, __ATOMIC_RELEASE);
    return true;
  }
  bool pop(T* v) {
    uint32_t r = __atomic_load_n(&rd, __ATOMIC_RELAXED), w = __atomic_load_n(&wr, __ATOMIC_ACQUIRE);
    if (r == w) return false;
    *v = buf[r % N];
    __atomic_store_n(&rd, r + 1, __ATOMIC_RELEASE);
    return true;
  }
  void clear() { __atomic_store_n(&rd, __atomic_load_n(&wr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE); }
};
struct Answer { uint8_t n, box; uint8_t d[kAnsMax]; };
Ring<Answer, 16> s_ans;

struct Transfer {
  bool on;
  uint8_t dir, kind, seq, owner;
  char name[kNameMax + 1];
  uint32_t size, got;
  bool has_hash;
  uint8_t hash[32];
  const uint8_t* src;   // down: the kind's bytes
  uint32_t last_ms, asked_at;
  int asks;
};
Transfer s_tx;
Kind s_kinds[kKinds];
uint8_t* s_buf;
uint32_t s_cap;
Stats s_st;

void put32(uint8_t* b, uint32_t v) {
  b[0] = (uint8_t)(v >> 28 & 0x0F), b[1] = (uint8_t)(v >> 21 & 0x7F), b[2] = (uint8_t)(v >> 14 & 0x7F);
  b[3] = (uint8_t)(v >> 7 & 0x7F), b[4] = (uint8_t)(v & 0x7F);
}
uint32_t get32(const uint8_t* b) {
  return (uint32_t)b[0] << 28 | (uint32_t)b[1] << 21 | (uint32_t)b[2] << 14 | (uint32_t)b[3] << 7 | b[4];
}
void answer(const uint8_t* body, int n) {
  Answer a{};
  static const uint8_t hdr[] = {0xF0, 0x7D, 0x52, 0x54, 0x51, kVer};
  memcpy(a.d, hdr, 6);
  memcpy(a.d + 6, body, (size_t)n);
  a.d[6 + n] = 0xF7;
  a.n = (uint8_t)(7 + n);
  a.box = (uint8_t)kv::owner_box(a.d[8]);   // every answer: <op> <seq> <owner key>; the wire gets the box's own byte
  a.d[8] &= 0x7F;
  s_ans.push(a);
}
void refuse(int seq, int owner, int code) {
  const uint8_t b[] = {kRefused, (uint8_t)seq, (uint8_t)owner, (uint8_t)code};
  answer(b, 4);
  ++s_st.refused;
  s_st.last_refused = code;
}
void want(uint32_t off) {
  uint8_t b[13] = {kWant, s_tx.seq, s_tx.owner};
  put32(b + 3, off);
  put32(b + 8, s_tx.size);
  answer(b, 13);
  s_tx.asked_at = now_ms();
  ++s_st.wants;
}
// a name from 8 wire bytes: NUL padded, 1..8 characters A-Z 0-9 _ - ., nothing after the first NUL
bool name_from(const uint8_t* b, char* out) {
  int k = 0;
  while (k < kNameMax && b[k]) {
    const char c = (char)b[k];
    if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return false;
    out[k++] = c;
  }
  out[k] = 0;
  if (!k) return false;
  for (int i = k; i < kNameMax; ++i)
    if (b[i]) return false;
  return true;
}
void end() { s_tx = Transfer{}; }

void open(int box, const uint8_t* b, int bn) {
  const int seq = b[0], owner = kv::owner_key(box, b[1]), dir = b[2], kind = b[3];
  const uint32_t size = get32(b + 4);
  char name[kNameMax + 1];
  ++s_st.opens;
  if (dir > kDown || !name_from(b + 9, name)) return refuse(seq, owner, kBad);
  uint8_t hash[40];
  const bool has_hash = bn == 54;
  if (has_hash && kv::unpack7(b + 17, 37, hash) < 32) return refuse(seq, owner, kBad);
  if (kind >= kKinds || (dir == kUp ? !s_kinds[kind].committed : !s_kinds[kind].source)) return refuse(seq, owner, kUnknown);
  if (s_tx.on && s_tx.owner != owner && now_ms() - s_tx.last_ms < kStallMs) return refuse(seq, owner, kFull);   // busy
  if (dir == kUp) {
    if (!size || size > s_kinds[kind].max || size > s_cap) return refuse(seq, owner, !size ? kBad : kFull);
    if (s_kinds[kind].need_hash && !has_hash) return refuse(seq, owner, kBad);
    if (s_tx.on && s_tx.dir == kUp && s_tx.owner == owner && s_tx.kind == kind && s_tx.size == size && !strcmp(s_tx.name, name) &&
        s_tx.has_hash == has_hash && (!has_hash || !memcmp(s_tx.hash, hash, 32))) {   // the same upload again: resume
      s_tx.seq = (uint8_t)seq, s_tx.asks = 0, s_tx.last_ms = now_ms();
      return want(s_tx.got);
    }
    end();
    s_tx.on = true, s_tx.dir = kUp, s_tx.kind = (uint8_t)kind, s_tx.seq = (uint8_t)seq, s_tx.owner = (uint8_t)owner;
    memcpy(s_tx.name, name, sizeof name);
    s_tx.size = size, s_tx.has_hash = has_hash;
    if (has_hash) memcpy(s_tx.hash, hash, 32);
    s_tx.last_ms = now_ms();
    return want(0);
  }
  if (size || has_hash) return refuse(seq, owner, kBad);
  const uint8_t* d = nullptr;
  uint32_t n = 0;
  end();
  if (!s_kinds[kind].source(owner, name, &d, &n) || (!d && n)) return refuse(seq, owner, kUnknown);
  s_tx.on = true, s_tx.dir = kDown, s_tx.kind = (uint8_t)kind, s_tx.seq = (uint8_t)seq, s_tx.owner = (uint8_t)owner;
  memcpy(s_tx.name, name, sizeof name);
  s_tx.size = n, s_tx.src = d;
  s_tx.last_ms = now_ms();
  want(0);
}

void chunk(int box, const uint8_t* b, int bn) {
  const int seq = b[0], owner = kv::owner_key(box, b[1]);
  if (!s_tx.on || owner != s_tx.owner) { ++s_st.ops_bad; return; }
  const uint32_t off = get32(b + 2);
  ++s_st.chunks;
  s_tx.last_ms = now_ms();
  if (s_tx.dir == kDown) {   // a pull: the bytes at off
    if (bn != 7 || off > s_tx.size) { ++s_st.ops_bad; return refuse(seq, owner, kBad); }
    const uint32_t k = s_tx.size - off < (uint32_t)kv::kChunk ? s_tx.size - off : (uint32_t)kv::kChunk;
    uint8_t m[7 + 128 + 2] = {kData, (uint8_t)seq, (uint8_t)owner};
    put32(m + 3, off);
    const int pn = k ? kv::pack7(s_tx.src + off, (int)k, m + 8) : 0;
    answer(m, 8 + pn);
    ++s_st.data;
    return;
  }
  uint8_t raw[kv::kChunk + 8];
  const int rn = bn > 7 ? kv::unpack7(b + 7, bn - 7, raw) : -1;
  if (rn <= 0 || rn > kv::kChunk) { ++s_st.ops_bad; return; }
  if (off < s_tx.got) return;   // a repeat
  if (off > s_tx.got) {         // a gap: ask once from where it is, again only after a second
    if (s_tx.asks == 0 || now_ms() - s_tx.asked_at > 1000) { ++s_tx.asks; want(s_tx.got); }
    return;
  }
  if ((uint64_t)off + (uint32_t)rn > s_tx.size) { ++s_st.ops_bad; return; }
  memcpy(s_buf + off, raw, (size_t)rn);
  s_tx.got += (uint32_t)rn;
  s_tx.asks = 0;
}

void commit(int box, const uint8_t* b) {
  const int seq = b[0], owner = kv::owner_key(box, b[1]);
  ++s_st.commits;
  if (!s_tx.on || owner != s_tx.owner || s_tx.dir != kUp) return refuse(seq, owner, kBad);
  s_tx.seq = (uint8_t)seq;
  if (s_tx.got < s_tx.size) return want(s_tx.got);
  if (s_tx.has_hash) {
    uint8_t h[32];
    lib::sha256(s_buf, s_tx.size, h);
    if (memcmp(h, s_tx.hash, 32)) { end(); return refuse(seq, owner, kHashBad); }
  }
  const Transfer t = s_tx;
  end();
  int r = s_kinds[t.kind].committed(owner, t.name, s_buf, t.size);
  if (r < 0 || r > 127) r = kBad;
  const uint8_t m[] = {kDone, (uint8_t)seq, (uint8_t)owner, (uint8_t)r};
  answer(m, 4);
  ++s_st.done;
}
}  // namespace

bool set_kind(int kind, const Kind& k) {
  if (kind < 0 || kind >= kKinds) return false;
  s_kinds[kind] = k;
  return true;
}
bool begin(uint8_t* buf, uint32_t bytes) {
  s_buf = buf, s_cap = buf ? bytes : 0;
  return buf && bytes;
}
bool is_bulk_op(uint8_t op) { return op >= kOpen && op <= kClose; }

int from_host(const uint8_t* m, int n) {
  if (n < 8 || m[0] != 0xF0 || m[4] != 0x51 || m[n - 1] != 0xF7 || !is_bulk_op(m[6])) { ++s_st.ops_bad; return -1; }
  const int bn = n - 8;
  for (int i = 0; i < bn; ++i)
    if (m[7 + i] & 0x80) { ++s_st.ops_bad; return -1; }
  if (m[5] != kVer) { ++s_st.ops_bad; return 0; }
  bool ok = false;
  switch (m[6]) {
    case kOpen: ok = bn == 17 || bn == 54; break;
    case kChunk: ok = bn == 7 || (bn > 7 && bn <= 7 + 128); break;
    case kCommit: case kClose: ok = bn == 2; break;
  }
  if (!ok) { ++s_st.ops_bad; return -1; }
  return 1;
}

int take_answer(uint8_t* out, int cap, int* box) {
  Answer a;
  const uint32_t r = __atomic_load_n(&s_ans.rd, __ATOMIC_RELAXED), w = __atomic_load_n(&s_ans.wr, __ATOMIC_ACQUIRE);
  if (r == w || s_ans.buf[r % 16].n > cap) return 0;
  s_ans.pop(&a);
  memcpy(out, a.d, a.n);
  if (box) *box = a.box;
  return a.n;
}

void card_op(int box, const uint8_t* m, int n) {
  const uint8_t* b = m + 7;
  const int bn = n - 8;
  switch (m[6]) {
    case kOpen: return open(box, b, bn);
    case kChunk: return chunk(box, b, bn);
    case kCommit: return commit(box, b);
    case kClose:
      ++s_st.closes;
      if (s_tx.on && kv::owner_key(box, b[1]) == s_tx.owner) end();
      return;
  }
}
void card_poll() {
  if (!s_tx.on) return;
  const uint32_t now = now_ms();
  if (now - s_tx.last_ms > kStallMs) { ++s_st.stalls; end(); return; }
  // an upload that stopped short: ask again from where it is, at most three times
  if (s_tx.dir == kUp && s_tx.got < s_tx.size && now - s_tx.last_ms > 1000 && now - s_tx.asked_at > 1000 && s_tx.asks < 3) {
    ++s_tx.asks;
    want(s_tx.got);
  }
}
void card_hello(int box) {
  if (s_tx.on && kv::owner_box(s_tx.owner) == (box & 1)) end();
}

Stats stats() {
  Stats s = s_st;
  s.on = s_tx.on, s.dir = s_tx.dir, s.kind = s_tx.kind, s.owner = s_tx.owner, s.got = s_tx.got, s.size = s_tx.size;
  return s;
}
void reset_for_tests() {
  end();
  s_ans.clear();
  s_st = Stats{};
  for (Kind& k : s_kinds) k = Kind{};
}

}  // namespace bulk
}  // namespace core
