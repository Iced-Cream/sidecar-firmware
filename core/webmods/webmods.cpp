// core/webmods/webmods.cpp - see webmods.h.
#include "webmods.h"

#include <stdarg.h>
#include <string.h>

#include "../bulk/bulk.h"
#include "../kv/kv_card.h"
#include "../lib/sha256.h"
#include "../platform.h"

namespace core {
namespace webmods {

namespace {
constexpr uint8_t kVer = 1;
constexpr char kIndex[] = "/.sidecar/www-mods/index.txt";

// ---- single producer, single consumer ring (as core/code's) ----
template <class T, uint32_t N>
struct Ring {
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

struct Answer { uint8_t n, box; uint8_t d[20]; };
Ring<Answer, 16> s_ans_ctl;    // the control core's (malformed OFFERs)
Ring<Answer, 32> s_ans_card;   // the card core's
Stats s_st;
uint32_t s_cap_bundle = kMaxBundle;
uint64_t s_cap_card = kCardCap;

uint32_t get32(const uint8_t* b) {
  return (uint32_t)b[0] << 28 | (uint32_t)b[1] << 21 | (uint32_t)b[2] << 14 | (uint32_t)b[3] << 7 | b[4];
}
uint32_t le32(const uint8_t* b) { return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }

Answer make(int key, const uint8_t* body, int n) {
  Answer a{};
  static const uint8_t hdr[] = {0xF0, 0x7D, 0x52, 0x54, 0x51, kVer};
  memcpy(a.d, hdr, 6);
  memcpy(a.d + 6, body, (size_t)n);
  a.d[6 + n] = 0xF7;
  a.n = (uint8_t)(7 + n);
  a.box = (uint8_t)kv::owner_box(key);
  return a;
}
void name8(uint8_t* out, const char* name) {
  for (int i = 0; i < 8; ++i) out[i] = 0;
  for (int i = 0; i < 8 && name[i]; ++i) out[i] = (uint8_t)(name[i] & 0x7F);
}
bool name_from(const uint8_t* b, char* out) {
  int k = 0;
  while (k < 8 && b[k]) { out[k] = (char)b[k]; ++k; }
  out[k] = 0;
  for (int i = k; i < 8; ++i) if (b[i]) return false;
  return name_ok(out);
}
void refuse_on(Ring<Answer, 32>& q, int seq, int key, int code) {
  const uint8_t b[] = {kRefused, (uint8_t)seq, (uint8_t)(key & 0x7F), (uint8_t)code};
  q.push(make(key, b, 4));
  ++s_st.refused;
  s_st.last_refused = code;
}
void refuse_ctl(int seq, int key, int code) {
  const uint8_t b[] = {kRefused, (uint8_t)seq, (uint8_t)(key & 0x7F), (uint8_t)code};
  s_ans_ctl.push(make(key, b, 4));
  ++s_st.refused;
  s_st.last_refused = code;
}

bool path_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
         c == '/';
}
// a relative path: the safe alphabet, no segment starting with '.' or empty, no trailing '/'
bool rel_ok(const char* p, size_t n) {
  if (n == 0) return false;
  bool seg = true;
  for (size_t i = 0; i < n; ++i) {
    char c = p[i];
    if (!path_char(c)) return false;
    if (seg && (c == '.' || c == '/')) return false;
    seg = c == '/';
  }
  return p[n - 1] != '/';
}

// ================= card core =================
kv::CardBackend s_card_default;
kv::Backend* s_card;
bool s_card_up;

struct Entry { char name[kNameMax + 1]; uint8_t hash[32]; uint32_t size, last; };
Entry s_idx[kIndexMax];
int s_nidx;
uint32_t s_gen;

struct Listed { bool used; char name[kNameMax + 1]; uint8_t hash[32]; uint32_t bytes; int key; };
Listed s_list[kBoxes][kPerBox];

struct Pending { bool on; uint8_t seq; int key; uint8_t hash[32]; uint32_t size; char name[kNameMax + 1]; };
Pending s_pend[kPending];

struct Ready { uint8_t seq; int key; char name[kNameMax + 1]; uint8_t code; };
Ready s_ready[kPending];   // an upload's answer, sent from card_poll once BULK has queued its DONE
int s_nready;

char s_text[kIndexMax * 110 + 64];
char s_meta[kMaxFiles * (kPathMax + 2) + 128];
File s_files[kMaxFiles];

int idx_find(const char* name) {
  for (int i = 0; i < s_nidx; ++i) if (!strcmp(s_idx[i].name, name)) return i;
  return -1;
}
uint64_t idx_bytes() {
  uint64_t n = 0;
  for (int i = 0; i < s_nidx; ++i) n += s_idx[i].size;
  return n;
}
bool listed_anywhere(const char* name) {
  for (auto& box : s_list)
    for (const Listed& l : box) if (l.used && !strcmp(l.name, name)) return true;
  return false;
}
void dir_of(const char* name, char* out, int cap) {
  char f[kNameMax + 1];
  folder(name, f);
  sniprintf(out, (size_t)cap, "%s/%s", kDir, f);
}
// the bundle's meta file beside its folder (never under it, so never served): /.sidecar/www-mods/<name>.bundle
void meta_of(const char* name, char* out, int cap) {
  char f[kNameMax + 1];
  folder(name, f);
  sniprintf(out, (size_t)cap, "%s/%s.bundle", kDir, f);
}
void write_index() {
  int n = sniprintf(s_text, sizeof s_text, "webmods-index 1 gen %lu\n", (unsigned long)s_gen);
  for (int i = 0; i < s_nidx && n < (int)sizeof s_text - 110; ++i) {
    char hx[65];
    lib::hex(s_idx[i].hash, 32, hx);
    n += sniprintf(s_text + n, sizeof s_text - (size_t)n, "%s %s %lu %lu\n", s_idx[i].name, hx,
                   (unsigned long)s_idx[i].size, (unsigned long)s_idx[i].last);
  }
  s_card->write_atomic(kIndex, (const uint8_t*)s_text, (uint32_t)n);
}
bool parse_u32(const char*& p, uint32_t* v) {
  if (*p < '0' || *p > '9') return false;
  uint64_t x = 0;
  while (*p >= '0' && *p <= '9') { x = x * 10 + (uint64_t)(*p++ - '0'); if (x > 0xFFFFFFFFull) return false; }
  *v = (uint32_t)x;
  return true;
}
bool parse_name(const char*& p, char* out) {
  int k = 0;
  while (*p && *p != ' ' && *p != '\n' && k < kNameMax) out[k++] = *p++;
  out[k] = 0;
  return name_ok(out);
}
bool parse_index(int n) {
  s_text[n] = 0;
  const char* p = s_text;
  if (strncmp(p, "webmods-index 1 gen ", 20)) return false;
  p += 20;
  if (!parse_u32(p, &s_gen) || *p++ != '\n') return false;
  while (*p && s_nidx < kIndexMax) {
    Entry e{};
    if (!parse_name(p, e.name) || *p++ != ' ') return false;
    if (!lib::unhex_prefix(p, e.hash, 32) || p[64] != ' ') return false;
    p += 65;
    if (!parse_u32(p, &e.size) || *p++ != ' ' || !parse_u32(p, &e.last) || *p++ != '\n') return false;
    s_idx[s_nidx++] = e;
  }
  return true;
}
// a meta file "scwb-meta 1 <name> <sha hex> <size>\n<path>\n..." into s_meta; the header's fields out; *paths at the first
// path line
bool read_meta(const char* name, Entry* e, const char** paths) {
  char p[64];
  meta_of(name, p, sizeof p);
  int n = s_card->read(p, (uint8_t*)s_meta, sizeof s_meta - 1);
  if (n <= 0) return false;
  s_meta[n] = 0;
  const char* q = s_meta;
  if (strncmp(q, "scwb-meta 1 ", 12)) return false;
  q += 12;
  *e = Entry{};
  if (!parse_name(q, e->name) || *q++ != ' ' || !lib::unhex_prefix(q, e->hash, 32) || q[64] != ' ') return false;
  q += 65;
  if (!parse_u32(q, &e->size) || *q++ != '\n') return false;
  if (paths) *paths = q;
  return true;
}
// a lost index: every <name>.bundle
void rebuild_each(const char* fname, void*) {
  const size_t L = strlen(fname);
  if (s_nidx >= kIndexMax || L < 8 || L > kNameMax + 7 || strcmp(fname + L - 7, ".bundle")) return;
  char up[kNameMax + 1];
  size_t k = 0;
  for (; k < L - 7; ++k) up[k] = fname[k] >= 'a' && fname[k] <= 'z' ? (char)(fname[k] - 32) : fname[k];
  up[k] = 0;
  if (!name_ok(up)) return;
  Entry e;
  if (read_meta(up, &e, nullptr) && !strcmp(e.name, up)) s_idx[s_nidx++] = e;
}
void card_up() {
  if (s_card_up) return;
  s_card_up = true;
  if (!s_card) s_card = &s_card_default;
  s_nidx = 0;
  s_gen = 0;
  int n = s_card->read(kIndex, (uint8_t*)s_text, sizeof s_text - 1);
  if (n < 0 || !parse_index(n)) {
    s_nidx = 0;
    if (s_card->list(kDir, rebuild_each, nullptr)) {
      write_index();
      log("webmods: index rebuilt, %d bundles", s_nidx);
    }
  }
}
// the files of the stored bundle name removed (its folder's own files; the folder itself stays)
void remove_files(const char* name) {
  Entry e;
  const char* q = nullptr;
  char dir[64];
  dir_of(name, dir, sizeof dir);
  if (read_meta(name, &e, &q)) {
    char path[64 + kPathMax + 2];
    while (*q) {
      const char* nl = strchr(q, '\n');
      size_t L = nl ? (size_t)(nl - q) : strlen(q);
      if (L && L <= (size_t)kPathMax && rel_ok(q, L)) {
        sniprintf(path, sizeof path, "%s/%.*s", dir, (int)L, q);
        s_card->remove(path);
      }
      if (!nl) break;
      q = nl + 1;
    }
  }
  char meta[80];
  meta_of(name, meta, sizeof meta);
  s_card->remove(meta);
}
void idx_remove(int i) {
  for (int k = i; k + 1 < s_nidx; ++k) s_idx[k] = s_idx[k + 1];
  --s_nidx;
}
// room for need more bytes: the oldest offered bundle that no box lists goes first (never keep)
bool make_room(uint64_t need, const char* keep) {
  while (idx_bytes() + need > s_cap_card || s_nidx >= kIndexMax) {
    int old = -1;
    for (int i = 0; i < s_nidx; ++i) {
      const Entry& e = s_idx[i];
      if (!strcmp(e.name, keep) || listed_anywhere(e.name)) continue;
      if (old < 0 || e.last < s_idx[old].last) old = i;
    }
    if (old < 0) return false;
    log("webmods: %s evicted from the card", s_idx[old].name);
    remove_files(s_idx[old].name);
    idx_remove(old);
    ++s_st.evicted;
  }
  return true;
}

// box's list: name with hash, owner key
void list_put(int box, const char* name, const uint8_t* hash, uint32_t bytes, int key) {
  Listed* free_one = nullptr;
  for (Listed& l : s_list[box]) {
    if (l.used && !strcmp(l.name, name)) { free_one = &l; break; }
    if (!l.used && !free_one) free_one = &l;
  }
  if (!free_one) free_one = &s_list[box][kPerBox - 1];   // full: the last row goes (a box's mods: 16 pages at most)
  Listed n{};
  n.used = true;
  memcpy(n.name, name, sizeof n.name);
  memcpy(n.hash, hash, 32);
  n.bytes = bytes;
  n.key = key;
  *free_one = n;
}
void answer_ready(int seq, int key, const char* name) {
  uint8_t b[11] = {kReady, (uint8_t)seq, (uint8_t)(key & 0x7F)};
  name8(b + 3, name);
  s_ans_card.push(make(key, b, 11));
  ++s_st.ready;
}
// another box lists name with another hash
bool clash(int box, const char* name, const uint8_t* hash) {
  for (int b = 0; b < kBoxes; ++b) {
    if (b == box) continue;
    for (const Listed& l : s_list[b]) if (l.used && !strcmp(l.name, name) && memcmp(l.hash, hash, 32)) return true;
  }
  return false;
}
Pending* pend_of(int key) {
  for (Pending& p : s_pend) if (p.on && p.key == key) return &p;
  return nullptr;
}
Pending* pend_new(int key, const char* name) {
  for (Pending& p : s_pend) if (p.on && p.key == key && !strcmp(p.name, name)) return &p;
  for (Pending& p : s_pend) if (!p.on) return &p;
  return &s_pend[0];   // full: the oldest slot (a box re-offers after its HELLO anyway)
}

void card_offer(int box, const uint8_t* b) {
  const int seq = b[0], key = kv::owner_key(box, b[1]);
  uint8_t hash[40];
  if (kv::unpack7(b + 2, 37, hash) < 32) { refuse_on(s_ans_card, seq, key, kBad); return; }
  const uint32_t size = get32(b + 39);
  char name[kNameMax + 1];
  if (!name_from(b + 44, name)) { refuse_on(s_ans_card, seq, key, kBad); return; }
  if (size < 8) { refuse_on(s_ans_card, seq, key, kBad); return; }
  if (size > s_cap_bundle || size > s_cap_card) { refuse_on(s_ans_card, seq, key, kFull); return; }
  if (clash(box, name, hash)) { refuse_on(s_ans_card, seq, key, kClash); return; }
  const int i = idx_find(name);
  if (i >= 0 && !memcmp(s_idx[i].hash, hash, 32) && s_idx[i].size == size) {   // on the card: listed at once
    s_idx[i].last = ++s_gen;
    write_index();
    list_put(box, name, hash, size, key);
    ++s_st.fast;
    answer_ready(seq, key, name);
    return;
  }
  Pending* p = pend_new(key, name);
  *p = Pending{true, (uint8_t)seq, key, {0}, size, {0}};
  memcpy(p->hash, hash, 32);
  memcpy(p->name, name, sizeof p->name);
  const uint8_t s[] = {kSend, (uint8_t)seq, (uint8_t)(key & 0x7F)};
  s_ans_card.push(make(key, s, 3));
  ++s_st.sends;
}

// the parsed bundle d onto the card under name (the old version's files removed first). false: a write failed (what was
// written is removed again)
bool store(const char* name, const uint8_t* hash, const uint8_t* d, uint32_t n, int nf) {
  char dir[64];
  dir_of(name, dir, sizeof dir);
  remove_files(name);   // the old version's (or a stray folder's without an index line)
  char path[64 + kPathMax + 2];
  char hx[65];
  lib::hex(hash, 32, hx);
  int mn = sniprintf(s_meta, sizeof s_meta, "scwb-meta 1 %s %s %lu\n", name, hx, (unsigned long)n);
  int written = 0;
  bool ok = true;
  for (int f = 0; f < nf && ok; ++f) {
    sniprintf(path, sizeof path, "%s/%.*s", dir, (int)s_files[f].path_len, s_files[f].path);
    ok = s_card->write_atomic(path, d + s_files[f].off, s_files[f].size);
    if (ok) ++written;
    mn += sniprintf(s_meta + mn, sizeof s_meta - (size_t)mn, "%.*s\n", (int)s_files[f].path_len, s_files[f].path);
  }
  if (ok) {
    meta_of(name, path, sizeof path);
    ok = s_card->write_atomic(path, (const uint8_t*)s_meta, (uint32_t)mn);
  }
  if (!ok) {
    for (int f = 0; f < written; ++f) {
      sniprintf(path, sizeof path, "%s/%.*s", dir, (int)s_files[f].path_len, s_files[f].path);
      s_card->remove(path);
    }
    return false;
  }
  return true;
}

// BULK kind 2 committed (card core; d valid only during the call)
int bulk_committed(int key, const char* bname, const uint8_t* d, uint32_t n) {
  card_up();
  Pending* p = pend_of(key);
  char name[kNameMax + 1];
  memcpy(name, bname, kNameMax);
  name[kNameMax] = 0;
  if (p && strcmp(p->name, name)) p = nullptr;
  if (!p || p->size != n) return kUnknown;   // no OFFER from this owner by that name and size
  const Pending o = *p;
  *p = Pending{};
  uint8_t h[32];
  lib::sha256(d, n, h);
  if (memcmp(h, o.hash, 32)) { ++s_st.refused, s_st.last_refused = kHashBad; return kHashBad; }
  int nf = 0;
  int c = parse(d, n, s_files, kMaxFiles, &nf);
  if (c != kOk) { ++s_st.refused, s_st.last_refused = c; return c; }
  const int box = kv::owner_box(key);
  if (clash(box, name, h)) { ++s_st.refused, s_st.last_refused = kClash; return kClash; }
  if (!make_room(n, name)) { ++s_st.refused, s_st.last_refused = kFull; return kFull; }
  ++s_st.uploads;
  uint8_t code = kOk;
  int i = idx_find(name);
  if (store(name, h, d, n, nf)) {
    if (i < 0 && s_nidx < kIndexMax) i = s_nidx++;
    if (i >= 0) {
      Entry& e = s_idx[i];
      e = Entry{};
      memcpy(e.name, name, sizeof e.name);
      memcpy(e.hash, h, 32);
      e.size = n;
      e.last = ++s_gen;
    }
    write_index();
    list_put(box, name, h, n, key);
    log("webmods: %s stored (%u bytes, %d files), box %d", name, (unsigned)n, nf, box);
  } else {
    if (i >= 0) idx_remove(i), write_index();   // its old files went: not on the card any more
    ++s_st.write_fail;
    code = kFull;
    log("webmods: %s not written to the card", name);
  }
  if (s_nready < kPending) {
    s_ready[s_nready] = Ready{o.seq, key, {0}, code};
    memcpy(s_ready[s_nready++].name, name, sizeof name);
  }
  return kOk;
}

void forget_box(int box) {
  for (Listed& l : s_list[box]) l = Listed{};
  for (Pending& p : s_pend) if (p.on && kv::owner_box(p.key) == box) p = Pending{};
}

bool num_param(const char* q, const char* key, int* v) {
  const char* p = strstr(q, key);
  while (p && p != q && p[-1] != '?' && p[-1] != '&') p = strstr(p + 1, key);
  if (!p) return false;
  p += strlen(key);
  if (*p < '0' || *p > '9') return false;
  *v = *p - '0';
  return p[1] == 0 || p[1] == '&';
}
}  // namespace

// ================= format =================
bool name_ok(const char* name) {
  int k = 0;
  for (; name[k]; ++k) {
    char c = name[k];
    if (k >= kNameMax || !((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
  }
  return k > 0;
}
void folder(const char* name, char* out) {
  int k = 0;
  for (; name[k] && k < kNameMax; ++k) out[k] = name[k] >= 'A' && name[k] <= 'Z' ? (char)(name[k] + 32) : name[k];
  out[k] = 0;
}

int parse(const uint8_t* d, uint32_t n, File* files, int max, int* nfiles) {
  *nfiles = 0;
  if (n < 8 || memcmp(d, "SCWB", 4) || d[4] != 1 || d[5] != 0) return kBad;
  const int count = d[6] | d[7] << 8;
  if (count < 1) return kBad;
  if (count > kMaxFiles || count > max) return kFull;
  uint64_t at = 8, data = 0;
  bool index = false;
  for (int f = 0; f < count; ++f) {
    if (at + 1 > n) return kBad;
    const int L = d[at];
    if (L < 1 || L > kPathMax || at + 1 + (uint64_t)L + 4 > n) return kBad;
    const char* p = (const char*)d + at + 1;
    if (!rel_ok(p, (size_t)L)) return kBad;
    for (int g = 0; g < f; ++g)
      if (files[g].path_len == L && !memcmp(files[g].path, p, (size_t)L)) return kBad;   // a repeat
    // a path that is a folder of another ("a" and "a/b") cannot be both
    for (int g = 0; g < f; ++g) {
      const int s = files[g].path_len < L ? files[g].path_len : L;
      const char* lo = files[g].path_len < L ? files[g].path : p;
      const char* hi = files[g].path_len < L ? p : files[g].path;
      if (files[g].path_len != L && !memcmp(lo, hi, (size_t)s) && hi[s] == '/') return kBad;
    }
    if (L == 10 && !memcmp(p, "index.html", 10)) index = true;
    files[f] = File{p, (uint8_t)L, 0, le32(d + at + 1 + L)};
    data += files[f].size;
    at += 1 + (uint64_t)L + 4;
  }
  if (!index || at + data != n) return kBad;
  for (int f = 0; f < count; ++f) {
    files[f].off = (uint32_t)at;
    at += files[f].size;
  }
  *nfiles = count;
  return kOk;
}

// ================= service =================
bool begin(kv::Backend* card) {
  s_card = card;
  return bulk::set_kind(kBulkKind, bulk::Kind{s_cap_bundle, bulk_committed, nullptr, true});
}
void set_cap(uint32_t bundle, uint64_t card) {
  s_cap_bundle = bundle ? bundle : kMaxBundle;
  s_cap_card = card ? card : kCardCap;
  bulk::set_kind(kBulkKind, bulk::Kind{s_cap_bundle, bulk_committed, nullptr, true});
}

bool is_web_op(uint8_t op) { return op == kOffer || op == kDrop; }

int from_host(int box, const uint8_t* m, int n) {
  if (n < 8 || m[0] != 0xF0 || m[4] != 0x51 || m[n - 1] != 0xF7 || !is_web_op(m[6])) { ++s_st.ops_bad; return -1; }
  box = box & 1;
  const uint8_t* b = m + 7;
  const int bn = n - 8;
  for (int i = 0; i < bn; ++i) if (b[i] & 0x80) { ++s_st.ops_bad; return -1; }
  if (m[6] == kOffer) {
    if (m[5] != kVer || bn != 52) {
      ++s_st.ops_bad;
      if (bn >= 2) refuse_ctl(b[0], kv::owner_key(box, b[1]), kBad);
      return 0;
    }
    ++s_st.offers;
    return 1;
  }
  if (m[5] != kVer || bn != 9) { ++s_st.ops_bad; return -1; }   // DROP <owner> <name 8>
  return 1;
}

int take_answer(uint8_t* out, int cap, int* box) {
  Answer a;
  if (!s_ans_ctl.pop(&a) && !s_ans_card.pop(&a)) return 0;
  if (a.n > cap) return 0;
  memcpy(out, a.d, a.n);
  if (box) *box = a.box;
  return a.n;
}

void card_op(int box, const uint8_t* m, int n) {
  card_up();
  box = box & 1;
  const uint8_t* b = m + 7;
  const int bn = n - 8;
  if (m[6] == kOffer && bn == 52) { card_offer(box, b); return; }
  if (m[6] == kDrop && bn == 9) {
    char name[kNameMax + 1];
    if (!name_from(b + 1, name)) { ++s_st.ops_bad; return; }
    const int key = kv::owner_key(box, b[0]);
    for (Listed& l : s_list[box])
      if (l.used && l.key == key && !strcmp(l.name, name)) { l = Listed{}; ++s_st.drops; return; }
    return;
  }
  ++s_st.ops_bad;
}

void card_poll() {
  card_up();
  for (int i = 0; i < s_nready; ++i) {
    const Ready& r = s_ready[i];
    if (r.code == kOk) answer_ready(r.seq, r.key, r.name);
    else refuse_on(s_ans_card, r.seq, r.key, r.code);
  }
  s_nready = 0;
  s_st.card_bundles = (uint32_t)s_nidx;
  s_st.card_bytes = idx_bytes();
}
void card_hello(int box) { card_up(); forget_box(box & 1); }
void card_slot_gone(int box) { card_up(); forget_box(box & 1); }

int listed(int box) {
  int n = 0;
  for (const Listed& l : s_list[box & 1]) n += l.used;
  return n;
}
bool list(int box, int i, View* v) {
  for (const Listed& l : s_list[box & 1]) {
    if (!l.used) continue;
    if (i-- == 0) {
      memcpy(v->name, l.name, sizeof v->name);
      v->name[kNameMax] = 0;
      memcpy(v->hash, l.hash, 32);
      v->bytes = l.bytes;
      v->owner = l.key & 0x7F;
      return true;
    }
  }
  return false;
}

namespace {
struct Out { char* p; size_t max, n; bool ok; };
__attribute__((format(printf, 2, 3))) void put(Out& o, const char* fmt, ...) {
  if (!o.ok) return;
  va_list ap;
  va_start(ap, fmt);
  int k = vsniprintf(o.p + o.n, o.max - o.n, fmt, ap);
  va_end(ap);
  if (k < 0 || (size_t)k >= o.max - o.n) o.ok = false;
  else o.n += (size_t)k;
}
}  // namespace

size_t json(char* out, size_t max) {
  if (!max) return 0;
  Out o{out, max, 0, true};
  put(o, "{\"boxes\":[");
  for (int b = 0; b < kBoxes; ++b) {
    put(o, "%s{\"slot\":%d,\"mods\":[", b ? "," : "", b);
    View v;
    for (int i = 0; list(b, i, &v); ++i) {
      char f[kNameMax + 1], hx[17];
      folder(v.name, f);
      lib::hex(v.hash, 8, hx);
      put(o, "%s{\"name\":\"%s\",\"url\":\"/next/mods/%s/\",\"sha\":\"%s\",\"bytes\":%lu,\"owner\":%d}", i ? "," : "", v.name,
          f, hx, (unsigned long)v.bytes, v.owner);
    }
    put(o, "]}");
  }
  const Stats s = stats();
  put(o, "],\"card\":{\"bundles\":%lu,\"bytes\":%lu,\"cap\":%lu}}", (unsigned long)s.card_bundles,
      (unsigned long)s.card_bytes, (unsigned long)s_cap_card);
  return o.ok ? o.n : 0;
}

bool path(const char* url, char* out, size_t max) {
  static const char kPre[] = "/next/mods/";
  const size_t pl = sizeof kPre - 1;
  if (strncmp(url, kPre, pl)) return false;
  const char* nm = url + pl;
  const char* sl = strchr(nm, '/');
  if (!sl) return false;   // "/next/mods/foo" (no slash): the page asks for "/next/mods/foo/"
  const size_t L = (size_t)(sl - nm);
  if (L < 1 || L > (size_t)kNameMax) return false;
  for (size_t i = 0; i < L; ++i) {
    char c = nm[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
  }
  const char* rel = sl[1] ? sl + 1 : "index.html";
  const size_t rn = strlen(rel);
  if (rn > (size_t)kPathMax || !rel_ok(rel, rn)) return false;
  const int k = sniprintf(out, max, "SD:%s/%.*s/%s", kDir, (int)L, nm, rel);
  return k > 0 && (size_t)k < max;
}

bool scope_of(const char* query, Scope* s) {
  const char* q = strchr(query, '?');
  q = q ? q + 1 : query;
  const char* m = strstr(q, "mod=");
  while (m && m != q && m[-1] != '&') m = strstr(m + 1, "mod=");
  if (!m) return false;
  m += 4;
  char name[kNameMax + 1];
  int k = 0;
  for (; m[k] && m[k] != '&'; ++k) {
    if (k >= kNameMax) return false;
    char c = m[k];
    name[k] = c >= 'a' && c <= 'z' ? (char)(c - 32) : c;
  }
  name[k] = 0;
  if (!name_ok(name)) return false;
  int want = -1;
  if (strstr(q, "box=") && (!num_param(q, "box=", &want) || want >= kBoxes)) return false;
  int found = -1, key = -1;
  for (int b = 0; b < kBoxes; ++b) {
    if (want >= 0 && b != want) continue;
    for (const Listed& l : s_list[b])
      if (l.used && !strcmp(l.name, name)) {
        if (found >= 0) return false;   // two boxes list it: box= says which
        found = b, key = l.key;
      }
  }
  if (found < 0) return false;
  s->box = found;
  s->owner = key;
  memcpy(s->name, name, sizeof s->name);
  return true;
}

Stats stats() { return s_st; }

void card_reboot_for_test() {
  s_card_up = false;
  for (auto& box : s_list) for (Listed& l : box) l = Listed{};
  for (Pending& p : s_pend) p = Pending{};
  s_nready = 0;
  s_ans_card.clear();
  s_ans_ctl.clear();
}

}  // namespace webmods
}  // namespace core
