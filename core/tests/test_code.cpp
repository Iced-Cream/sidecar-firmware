// core/tests/test_code.cpp - shipped code (core/code): the SCX checker's refusals, the code ops through the host link
// (OFFER, DROP; SEND, LOADED, REFUSED; the upload as BULK kind 1, 34 / 35 retired), the card cache (a temp folder as the card: the file by
// hash, the index, the cap's eviction, the crash mark), resuming a transfer, the name clash with a built-in.
//
// The blob's code runs only on AArch64 (make -C core test-aarch64: this suite under qemu-aarch64 user mode). There,
// with SCX_TGAIN=<tgain.scx> (sidecar-core blobs/), it also loads TGAIN through the whole path: transfer, card,
// relocation, constructors, the page protection (mprotect: W^X), the DSP library (INFO, PLACE by name), a graph
// stem -> TGAIN -> OUT with params through the lock service, DROP while placed, the HELLO, the card's fast path and the
// crash mark. Without SCX_TGAIN on AArch64 the test fails (a gate step that cannot run is a failure).
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cmath>
#include <cstddef>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "check.h"
#include "bulk/bulk.h"
#include "code/code.h"
#include "code/loader.h"
#include "device/device.h"
#include "dsp/dsp.h"
#include "fmt/fmt.h"
#include "hooks.h"
#include "kv/kv.h"
#include "kv/link.h"
#include "lib/sha256.h"
#include "locks/locks.h"
#include "platform.h"
#include "proc/proc.h"
#include "route/route.h"

using namespace core;
using Bytes = std::vector<uint8_t>;

static std::vector<Bytes> g_out;
static std::vector<int> g_out_link;   // the link each answer went out on (device::cur() while it was sent)
static int g_box = 0;                 // the link send() speaks on: 0 the host link's box, 1 the second box's (S8 gap 4)
static void capture(const uint8_t* m, int n) { g_out.emplace_back(m, m + n), g_out_link.push_back(device::cur().index); }
static bool send(Bytes body) {
  Bytes m = {0xF0, 0x7D, 0x52, 0x54, 0x51, 1};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  device::Scope sc(device::g_links[g_box]);
  return kv::link::from_host(m.data(), (int)m.size());
}
static std::vector<Bytes> answers() {
  g_out.clear(), g_out_link.clear();
  for (int i = 0; i < 8; ++i) kv::link::host_step(64);   // (no card core: host_step runs the card ops)
  return g_out;
}
static void put32(Bytes& b, uint32_t v) {
  b.push_back((uint8_t)(v >> 28 & 0x0F)), b.push_back((uint8_t)(v >> 21 & 0x7F)), b.push_back((uint8_t)(v >> 14 & 0x7F));
  b.push_back((uint8_t)(v >> 7 & 0x7F)), b.push_back((uint8_t)(v & 0x7F));
}
static uint32_t get32(const uint8_t* b) {
  return (uint32_t)b[0] << 28 | (uint32_t)b[1] << 21 | (uint32_t)b[2] << 14 | (uint32_t)b[3] << 7 | b[4];
}
static void name8(Bytes& b, const char* name) {
  for (int i = 0; i < 8; ++i) b.push_back(i < (int)strlen(name) ? (uint8_t)name[i] : 0);
}
static std::string str8(const uint8_t* b) {
  std::string s;
  for (int i = 0; i < 8 && b[i]; ++i) s += (char)b[i];
  return s;
}

// ---- the wire ----
struct Ans { int op = -1, seq = -1, owner = -1, code = -1; uint32_t offset = 0; std::string name; };
static Ans parse(const Bytes& m) {
  Ans r;
  r.op = m[6], r.seq = m[7], r.owner = m[8];
  if (r.op == code::kSend) { CHECK(m.size() == 15); r.offset = get32(&m[9]); }
  else if (r.op == code::kLoaded) { CHECK(m.size() == 18); r.name = str8(&m[9]); }
  else if (r.op == code::kRefused) { CHECK(m.size() == 11); r.code = m[9]; }
  else if (r.op == bulk::kWant) { CHECK(m.size() == 20); r.offset = get32(&m[9]); }
  else if (r.op == bulk::kDone || r.op == bulk::kRefused) { CHECK(m.size() == 11); r.code = m[9]; }
  else CHECK(false);
  return r;
}
static Ans one(const std::vector<Bytes>& a) {

  CHECK(a.size() == 1);
  return a.empty() ? Ans{} : parse(a[0]);
}
static std::vector<Ans> all(const std::vector<Bytes>& a) {
  std::vector<Ans> v;
  for (const Bytes& m : a) v.push_back(parse(m));
  return v;
}
static const Ans* find(const std::vector<Ans>& v, int op) {
  for (const Ans& a : v) if (a.op == op) return &a;
  return nullptr;
}
static Ans offer(int seq, int owner, const Bytes& blob, const char* name, int size = -1) {
  uint8_t h[32], p[40];
  lib::sha256(blob.data(), blob.size(), h);
  Bytes b = {code::kOffer, (uint8_t)seq, (uint8_t)owner};
  int pn = kv::pack7(h, 32, p);
  CHECK(pn == 37);
  b.insert(b.end(), p, p + pn);
  put32(b, size < 0 ? (uint32_t)blob.size() : (uint32_t)size);
  name8(b, name);
  send(b);
  return one(answers());
}
// the upload after 73 SEND: BULK OPEN up kind 1 with the hash (hash_of: the bytes the hash is taken of; null: none)
static Ans bulk_open(int seq, int owner, uint32_t size, const char* name, const Bytes* hash_of) {
  Bytes b = {bulk::kOpen, (uint8_t)seq, (uint8_t)owner, bulk::kUp, (uint8_t)bulk::kKindCode};
  put32(b, size);
  name8(b, name);
  if (hash_of) {
    uint8_t h[32], p[40];
    lib::sha256(hash_of->data(), hash_of->size(), h);
    int pn = kv::pack7(h, 32, p);
    b.insert(b.end(), p, p + pn);
  }
  send(b);
  return one(answers());
}
// BULK CHUNKs from `from` up to `to` (112 raw bytes each); skip: a chunk offset left out (a gap). Sent without the
// answers when quiet (they stay queued for the next answers()).
static std::vector<Bytes> chunks(int seq, int owner, const Bytes& blob, uint32_t from, uint32_t to, int64_t skip = -1,
                                 bool quiet = false) {
  std::vector<Bytes> got;
  for (uint32_t off = from; off < to; off += kv::kChunk) {
    if ((int64_t)off == skip) continue;
    uint32_t n = to - off < (uint32_t)kv::kChunk ? to - off : (uint32_t)kv::kChunk;
    uint8_t p[140];
    int pn = kv::pack7(blob.data() + off, (int)n, p);
    Bytes b = {bulk::kChunk, (uint8_t)seq, (uint8_t)owner};
    put32(b, off);
    b.insert(b.end(), p, p + pn);
    send(b);
    if (quiet) continue;
    auto a = answers();
    got.insert(got.end(), a.begin(), a.end());
  }
  return got;
}
// BULK COMMIT: every answer it brings (6E DONE, and 74 / 75 for the OFFER once loaded; or 6C, 6F)
static std::vector<Ans> commit(int seq, int owner) {
  send({bulk::kCommit, (uint8_t)seq, (uint8_t)owner});
  return all(answers());
}
// the whole upload of a blob the Pi does not hold: OFFER -> 73 SEND -> BULK OPEN (with the hash) -> 6C WANT 0 ->
// CHUNKs -> COMMIT -> 6E DONE 0 and the OFFER's 74 / 75 (the OFFER's seq). DONE non-zero: that, as op kDone.
static Ans ship(int seq, int owner, const Bytes& blob, const char* name) {
  Ans w = offer(seq, owner, blob, name);
  if (w.op != code::kSend) return w;
  CHECK(w.offset == 0 && w.seq == seq && w.owner == owner);
  const int bs = seq ^ 0x40;   // the upload's own seq (7-bit)
  Ans o = bulk_open(bs, owner, (uint32_t)blob.size(), name, &blob);
  CHECK(o.op == bulk::kWant && o.offset == 0);
  CHECK(chunks(bs, owner, blob, 0, (uint32_t)blob.size()).empty());
  auto v = commit(bs, owner);
  const Ans* d = find(v, bulk::kDone);
  CHECK(d && d->seq == bs);
  if (!d) return Ans{};
  if (d->code) { CHECK(v.size() == 1); return *d; }   // non-zero: the OFFER ends there, no 75
  CHECK(v.size() == 2 && v[0].op == bulk::kDone);     // DONE first, then the OFFER's answer
  const Ans* l = find(v, code::kLoaded);
  if (!l) l = find(v, code::kRefused);
  CHECK(l && l->seq == seq && l->owner == owner);
  return l ? *l : Ans{};
}

// ---- synthetic blobs: a valid header and tables around an image of zeros (never run) ----
struct Synth {
  const char* name = "SYN";
  uint32_t image = 256, bss = 0, entry = 0;
  uint16_t abi = SCX_ABI;
  std::vector<std::pair<uint32_t, uint64_t>> relocs;   // offset, addend
  std::vector<std::pair<uint32_t, uint32_t>> imports;  // hash, offset
  uint32_t init_off = 0, init_count = 0;
  int extra = 0;                                       // trailing bytes
  uint32_t fill = 0;                                   // image bytes: (i * 7 + fill) & 0xFF, so hashes differ
  uint16_t flags = 0;
  uint32_t data_off = 0;
};
static Bytes synth(const Synth& s) {
  scx_header h{};
  h.magic = SCX_MAGIC;
  h.abi = s.abi;
  strncpy(h.name, s.name, sizeof h.name);
  h.image_size = s.image, h.bss_size = s.bss, h.entry = s.entry;
  h.flags = s.flags, h.data_off = s.data_off;
  h.init_off = s.init_off, h.init_count = s.init_count;
  h.reloc_off = code::kHeader + s.image, h.reloc_count = (uint32_t)s.relocs.size();
  h.import_off = h.reloc_off + 4 * h.reloc_count, h.import_count = (uint32_t)s.imports.size();
  Bytes b((uint8_t*)&h, (uint8_t*)&h + sizeof h);
  Bytes img(s.image);
  for (uint32_t i = 0; i < s.image; ++i) img[i] = (uint8_t)(i * 7 + s.fill);
  for (auto& r : s.relocs) if (r.first + 8 <= s.image) memcpy(&img[r.first], &r.second, 8);
  for (auto& im : s.imports) if (im.second + 8 <= s.image) memset(&img[im.second], 0, 8);
  b.insert(b.end(), img.begin(), img.end());
  for (auto& r : s.relocs) b.insert(b.end(), (uint8_t*)&r.first, (uint8_t*)&r.first + 4);
  for (auto& im : s.imports) {
    scx_import x{im.first, im.second};
    b.insert(b.end(), (uint8_t*)&x, (uint8_t*)&x + sizeof x);
  }
  b.resize(b.size() + (size_t)s.extra, 0);
  return b;
}
static int chk(const Bytes& b) { return code::check(b.data(), (uint32_t)b.size(), nullptr); }

static void test_check() {
  Synth ok;
  ok.relocs = {{8, 16}};
  ok.imports = {{scx_hash("memcpy"), 24}};
  CHECK(chk(synth(ok)) == code::kOk);
  Bytes b = synth(ok);
  b[0] ^= 1;
  CHECK(chk(b) == code::kBad);                                    // magic
  { Synth s = ok; s.abi = 2; CHECK(chk(synth(s)) == code::kAbi); }
  { Synth s = ok; s.name = "lower"; CHECK(chk(synth(s)) == code::kBad); }
  { Synth s = ok; s.name = ""; CHECK(chk(synth(s)) == code::kBad); }
  { Synth s = ok; s.extra = 1; CHECK(chk(synth(s)) == code::kBad); }   // the tables end the file
  { Synth s = ok; s.relocs = {{252, 0}}; CHECK(chk(synth(s)) == code::kBad); }   // a slot past the image
  { Synth s = ok; s.relocs = {{8, 256}}; CHECK(chk(synth(s)) == code::kBad); }   // pointing past image + bss
  { Synth s = ok; s.bss = 64; s.relocs = {{8, 300}}; CHECK(chk(synth(s)) == code::kOk); }   // into the bss
  { Synth s = ok; s.imports = {{scx_hash("fopen"), 24}}; CHECK(chk(synth(s)) == code::kImport); }
  // the writable part (SCX_F_DATA): from a 64 KB boundary inside the image, above the entry; none without the flag
  { Synth s = ok; s.image = 0x10100; s.flags = SCX_F_DATA; s.data_off = 0x10000; CHECK(chk(synth(s)) == code::kOk); }
  { Synth s = ok; s.image = 0x10100; s.flags = SCX_F_DATA; s.data_off = 0x8000; CHECK(chk(synth(s)) == code::kBad); }
  { Synth s = ok; s.image = 0x10100; s.flags = SCX_F_DATA; s.data_off = 0x20000; CHECK(chk(synth(s)) == code::kBad); }
  { Synth s = ok; s.image = 0x10100; s.flags = SCX_F_DATA; s.data_off = 0; CHECK(chk(synth(s)) == code::kBad); }
  { Synth s = ok; s.image = 0x10100; s.data_off = 0x10000; CHECK(chk(synth(s)) == code::kBad); }
  { Synth s = ok; s.image = 0x10100; s.flags = SCX_F_DATA; s.data_off = 0x10000; s.entry = 0x10010; CHECK(chk(synth(s)) == code::kBad); }
  { Synth s = ok; s.flags = 2; CHECK(chk(synth(s)) == code::kBad); }
  { Synth s = ok; s.entry = 254; CHECK(chk(synth(s)) == code::kBad); }
  { Synth s = ok; s.init_off = 32, s.init_count = 1; CHECK(chk(synth(s)) == code::kBad); }   // not relocated
  { Synth s = ok; s.init_off = 8, s.init_count = 1; CHECK(chk(synth(s)) == code::kOk); }
  { Synth s = ok; s.image = 0; CHECK(chk(synth(s)) == code::kBad); }
  { Synth s = ok; s.image = code::kMaxBlob; CHECK(chk(synth(s)) == code::kFull); }
  b = synth(ok);
  CHECK(code::check(b.data(), 63, nullptr) == code::kBad);
  // place: copy, bss zeroed, relocation = base + addend, import = the export's address
  alignas(64) static uint8_t mem[512];
  memset(mem, 0xEE, sizeof mem);
  { Synth s = ok; s.bss = 64; b = synth(s); }
  CHECK(code::place(b.data(), (uint32_t)b.size(), mem, 256) == code::kFull);
  CHECK(code::place(b.data(), (uint32_t)b.size(), mem, sizeof mem) == code::kOk);
  uint64_t v;
  memcpy(&v, mem + 8, 8);
  CHECK(v == (uint64_t)(uintptr_t)mem + 16);
  memcpy(&v, mem + 24, 8);
  CHECK(v == (uint64_t)(uintptr_t)code::find_export(scx_hash("memcpy")) && v);
  CHECK(mem[256] == 0 && mem[319] == 0 && mem[320] == 0xEE && mem[1] == 7);
  // the export table: every name hashes to a distinct entry
  for (int i = 0; i < code::export_count(); ++i)
    for (int k = 0; k < i; ++k) CHECK(scx_hash(code::export_name(i)) != scx_hash(code::export_name(k)));
}

// ---- the board on the host: mprotect for real W^X (where it can run blob code) ----
static bool host_protect(void* p, size_t n, code::Prot prot) {
  int pr = prot == code::kProtRW ? PROT_READ | PROT_WRITE : prot == code::kProtRWX ? PROT_READ | PROT_WRITE | PROT_EXEC
                                                                                  : PROT_READ | PROT_EXEC;
  if (mprotect(p, n, pr)) return false;
  if (prot != code::kProtRW) __builtin___clear_cache((char*)p, (char*)p + n);
  return true;
}
static const code::Board kBoard = {host_protect};

static std::string g_card;
static bool exists(const std::string& rel) {
  struct stat st;
  return stat((g_card + rel).c_str(), &st) == 0;
}
static std::string hexhash(const Bytes& b) {
  uint8_t h[32];
  char hx[65];
  lib::sha256(b.data(), b.size(), h);
  lib::hex(h, 32, hx);
  return hx;
}
static std::string slurp(const std::string& rel) {
  std::string s;
  FILE* f = fopen((g_card + rel).c_str(), "rb");
  if (!f) return s;
  char buf[4096];
  size_t k;
  while ((k = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, k);
  fclose(f);
  return s;
}

static void test_wire() {
  // malformed and refused before any code runs
  Synth a;
  a.name = "DELAY";   // a built-in's name: stored, then refused by the library
  a.fill = 1;
  Bytes ba = synth(a);
  Ans r = ship(1, 7, ba, "DELAY");
  CHECK(r.op == code::kRefused && r.code == code::kClash && r.seq == 1 && r.owner == 7);
  CHECK(exists("/.rytm/code/" + hexhash(ba) + ".scx"));
  CHECK(slurp("/.rytm/code/index.txt").find(hexhash(ba) + " " + std::to_string(ba.size()) + " DELAY ") != std::string::npos);
  CHECK(code::loaded() == 0);
  // offered again: the card has it (no transfer), still a clash
  r = offer(2, 7, ba, "DELAY");
  CHECK(r.op == code::kRefused && r.code == code::kClash);
  CHECK(code::stats().fast >= 1);

  // the name offered must be the blob's: DONE 5, and the OFFER ends there (no 75)
  Synth s2;
  s2.name = "SYNB";
  s2.fill = 2;
  Bytes b2 = synth(s2);
  r = ship(3, 7, b2, "OTHER");
  CHECK(r.op == bulk::kDone && r.code == code::kBad);
  CHECK(code::stats().sends >= 1);

  // a hash that does not match the bytes: BULK checks the OPEN's (6F 10); bytes whose hash is not the OFFER's: DONE 10
  CHECK(offer(4, 7, b2, "SYNB").op == code::kSend);
  Bytes wrong = b2;
  wrong[100] ^= 0x55;
  CHECK(bulk_open(104, 7, (uint32_t)b2.size(), "SYNB", &b2).op == bulk::kWant);
  CHECK(chunks(104, 7, wrong, 0, (uint32_t)wrong.size()).empty());
  auto v = commit(104, 7);
  CHECK(v.size() == 1 && v[0].op == bulk::kRefused && v[0].code == bulk::kHashBad);
  CHECK(offer(5, 7, b2, "SYNB").op == code::kSend);
  CHECK(bulk_open(105, 7, (uint32_t)b2.size(), "SYNB", &wrong).op == bulk::kWant);
  CHECK(chunks(105, 7, wrong, 0, (uint32_t)wrong.size()).empty());
  v = commit(105, 7);
  CHECK(v.size() == 1 && v[0].op == bulk::kDone && v[0].code == code::kHashBad);
  CHECK(!exists("/.rytm/code/" + hexhash(b2) + ".scx") && !exists("/.rytm/code/" + hexhash(wrong) + ".scx"));

  // the upload's OPEN without the hash: refused 5 by BULK (kind 1 needs it)
  CHECK(offer(6, 7, b2, "SYNB").op == code::kSend);
  r = bulk_open(106, 7, (uint32_t)b2.size(), "SYNB", nullptr);
  CHECK(r.op == bulk::kRefused && r.code == bulk::kBad);
  // an upload with no OFFER behind it (another owner), or not the OFFER's size: DONE 5
  r = bulk_open(107, 8, (uint32_t)b2.size(), "SYNB", &b2);
  CHECK(r.op == bulk::kWant);
  CHECK(chunks(107, 8, b2, 0, (uint32_t)b2.size()).empty());
  v = commit(107, 8);
  CHECK(v.size() == 1 && v[0].op == bulk::kDone && v[0].code == code::kBad);
  Bytes longer = b2;
  longer.push_back(0);
  CHECK(bulk_open(108, 7, (uint32_t)longer.size(), "SYNB", &longer).op == bulk::kWant);
  CHECK(chunks(108, 7, longer, 0, (uint32_t)longer.size()).empty());
  v = commit(108, 7);
  CHECK(v.size() == 1 && v[0].op == bulk::kDone && v[0].code == code::kBad);

  // an import the engine does not export: DONE 11, after the transfer
  Synth s3;
  s3.name = "SYNC";
  s3.imports = {{scx_hash("fopen"), 40}};
  Bytes b3 = synth(s3);
  r = ship(9, 7, b3, "SYNC");
  CHECK(r.op == bulk::kDone && r.code == code::kImport);

  // too big for a blob: 3, at the offer
  r = offer(10, 7, b3, "SYNC", (int)code::kMaxBlob + 1);
  CHECK(r.op == code::kRefused && r.code == code::kFull);

  // BULK's gap, repeat, early COMMIT and resume: the OFFER again answers 73, the same OPEN resumes from where it is;
  // the OFFER's answer carries the last OFFER's seq
  Synth s4;
  s4.name = "DELAY";
  s4.image = 2000;
  s4.fill = 4;
  Bytes b4 = synth(s4);
  CHECK(offer(11, 7, b4, "DELAY").op == code::kSend);
  CHECK(bulk_open(111, 7, (uint32_t)b4.size(), "DELAY", &b4).op == bulk::kWant);
  auto ga = all(chunks(111, 7, b4, 0, 560, 336));   // 0, 112, 224, (336 left out), 448
  CHECK(ga.size() == 1 && ga[0].op == bulk::kWant && ga[0].offset == 336);
  CHECK(chunks(111, 7, b4, 112, 224).empty());   // a repeat
  v = commit(111, 7);
  CHECK(v.size() == 1 && v[0].op == bulk::kWant && v[0].offset == 336);
  r = offer(12, 7, b4, "DELAY");
  CHECK(r.op == code::kSend && r.seq == 12);
  r = bulk_open(112, 7, (uint32_t)b4.size(), "DELAY", &b4);
  CHECK(r.op == bulk::kWant && r.offset == 336 && r.seq == 112);
  CHECK(chunks(112, 7, b4, 336, (uint32_t)b4.size()).empty());
  v = commit(112, 7);
  CHECK(v.size() == 2 && v[0].op == bulk::kDone && v[0].code == 0);
  CHECK(find(v, code::kRefused) && find(v, code::kRefused)->code == code::kClash && find(v, code::kRefused)->seq == 12);
  CHECK(exists("/.rytm/code/" + hexhash(b4) + ".scx"));   // landed (and on the card); the name is a built-in's

  // a HELLO between the OFFER and the upload: the OFFER is forgotten, the upload's DONE is 5
  Synth s5;
  s5.name = "SYNE";
  s5.fill = 5;
  Bytes b5 = synth(s5);
  CHECK(offer(13, 7, b5, "SYNE").op == code::kSend);
  send({0x00, 0, 0, 0, 0, 1});
  answers();
  CHECK(bulk_open(113, 7, (uint32_t)b5.size(), "SYNE", &b5).op == bulk::kWant);
  CHECK(chunks(113, 7, b5, 0, (uint32_t)b5.size()).empty());
  v = commit(113, 7);
  CHECK(v.size() == 1 && v[0].op == bulk::kDone && v[0].code == code::kBad);

  // the load buffer still the control core's when the upload commits (an OFFER the card held, read in the same card
  // step): the upload waits on the card core and is loaded next; both OFFERs answered
  Synth s7;
  s7.name = "DELAY";
  s7.fill = 7;
  Bytes b7 = synth(s7);
  CHECK(offer(14, 7, b7, "DELAY").op == code::kSend);
  CHECK(bulk_open(114, 7, (uint32_t)b7.size(), "DELAY", &b7).op == bulk::kWant);
  CHECK(chunks(114, 7, b7, 0, (uint32_t)b7.size()).empty());
  const uint32_t up0 = code::stats().uploads, waited0 = code::stats().waited;
  {
    uint8_t h[32], p[40];
    lib::sha256(ba.data(), ba.size(), h);
    Bytes o = {code::kOffer, 15, 6};   // owner 6 offers ba (on the card): the fast path takes the load buffer
    o.insert(o.end(), p, p + kv::pack7(h, 32, p));
    put32(o, (uint32_t)ba.size());
    name8(o, "DELAY");
    send(o);
  }
  send({bulk::kCommit, 114, 7});
  v = all(answers());
  CHECK(v.size() == 3 && code::stats().uploads == up0 + 1 && code::stats().waited == waited0 + 1);
  int clashes = 0;
  for (const Ans& x : v) clashes += x.op == code::kRefused && x.code == code::kClash && (x.seq == 14 || x.seq == 15);
  CHECK(clashes == 2 && find(v, bulk::kDone) && find(v, bulk::kDone)->code == 0);

  // code's own 34 CHUNK / 35 COMMIT are retired: dropped and counted, nothing answered
  uint32_t bad = code::stats().ops_bad;
  send({code::kRetiredChunk, 1, 7, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8});
  send({code::kRetiredCommit, 1, 7});
  CHECK(answers().empty() && code::stats().ops_bad == bad + 2);
  // malformed ops are dropped and counted
  bad = code::stats().ops_bad;
  send({code::kOffer, 1, 7, 0});
  CHECK(answers().size() == 1);   // OFFER too short: refused 5
  send({code::kDrop, 7, 'N', 'O', 'P', 'E', 0, 0, 0, 0});
  CHECK(answers().empty());
  CHECK(code::stats().ops_bad > bad);

  // the card cannot be written: the blob is still loaded (refused here by its name, after the load's checks)
  if (geteuid() != 0) {
    Synth s8;
    s8.name = "DELAY";
    s8.fill = 8;
    Bytes b8 = synth(s8);
    const std::string dir = g_card + "/.rytm/code";
    CHECK(chmod(dir.c_str(), 0555) == 0);
    r = ship(16, 7, b8, "DELAY");
    CHECK(chmod(dir.c_str(), 0755) == 0);
    CHECK(r.op == code::kRefused && r.code == code::kClash && !exists("/.rytm/code/" + hexhash(b8) + ".scx"));
  } else {
    printf("test_code: card-write failure not run (root ignores the folder's mode)\n");
  }

  // the cache's cap: the oldest offered goes first, never one offered this boot
  code::card_reboot_for_test();       // a new boot: everything on the card is from before it
  code::set_cache_cap(ba.size() + b4.size() + 64);   // room for the two DELAYs now on the card
  Synth s6;
  s6.name = "FILTER";   // refused by the library after it is stored: never run
  s6.fill = 6;
  Bytes b6 = synth(s6);
  CHECK(offer(10, 7, b4, "DELAY").code == code::kClash);   // b4 offered this boot: kept
  r = ship(11, 7, b6, "FILTER");
  CHECK(r.op == code::kRefused && r.code == code::kClash);
  CHECK(!exists("/.rytm/code/" + hexhash(ba) + ".scx"));    // the oldest-offered (ba) evicted
  CHECK(exists("/.rytm/code/" + hexhash(b4) + ".scx") && exists("/.rytm/code/" + hexhash(b6) + ".scx"));
  code::set_cache_cap(0);   // back to 16 MB
}

#if defined(__aarch64__)
// ---- the real blob: TGAIN (sidecar-core blobs/tgain) ----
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
  route::process_in(0, b.in, b.out, si, n);   // box 0's (per box since S8d)
  proc::begin(0);
  uint8_t order[route::kSlots];
  route::order(0, order);
  for (int i = 0; i < route::kSlots; ++i) {
    proc::run(0, order[i], b, si, so);
    route::process_slot(0, order[i], so, b.out, si, n);
  }
  proc::end(0);
  route::end_block(0, n);
  // box 1's (S8 gap 4: a shared blob's slots on the second box), on its own buffers: box 0's stay what the tests read
  static float in1[12][256], out1[12][256], si1[route::kSlotChans][256], so1[route::kSlotChans][256];
  static float* psi1[route::kSlotChans];
  static float* pso1[route::kSlotChans];
  for (int k = 0; k < route::kSlotChans; ++k) psi1[k] = si1[k], pso1[k] = so1[k];
  proc::Block b1{};
  for (int c = 0; c < 12; ++c) b1.in[c] = in1[c], b1.out[c] = out1[c];
  b1.frames = n;
  route::process_in(1, b1.in, b1.out, psi1, n);
  proc::begin(1);
  route::order(1, order);
  for (int i = 0; i < route::kSlots; ++i) {
    proc::run(1, order[i], b1, psi1, pso1);
    route::process_slot(1, order[i], pso1, b1.out, psi1, n);
  }
  proc::end(1);
  route::end_block(1, n);
}
static int place(int seq, int owner, int slot, const char* name) {
  Bytes b = {0x30, (uint8_t)seq, (uint8_t)owner, (uint8_t)slot};
  for (const char* p = name; *p; ++p) b.push_back((uint8_t)*p);
  send(b);
  auto a = answers();
  CHECK(a.size() == 1);
  return a[0][6] == 0x70 ? a[0][9] : -a[0][9];
}
static int rt(int seq, int owner, int src, int dst, int gain) {
  send({0x20, (uint8_t)seq, (uint8_t)owner, (uint8_t)src, (uint8_t)dst, (uint8_t)(gain >> 7), (uint8_t)(gain & 0x7F)});
  auto a = answers();
  CHECK(a.size() == 1);
  return a[0][6] == 0x60 ? a[0][9] : -a[0][9];
}
static void base(int set, int slot, int first, std::vector<int> v) {
  CHECK(send({0x10, (uint8_t)set, 1, (uint8_t)slot, (uint8_t)first, (uint8_t)v.size()}));
  Bytes b = {0x11, (uint8_t)set, 0, (uint8_t)v.size()};
  for (int x : v) b.push_back((uint8_t)(x >> 7)), b.push_back((uint8_t)(x & 0x7F));
  CHECK(send(b));
}
static void settle() { for (int i = 0; i < 40; ++i) { block(128); answers(); } }

static void test_tgain(const Bytes& tg) {
  CHECK(tg.size() > code::kHeader);
  const int lib0 = dsp::library_size();
  // the first time: a full transfer, then LOADED
  Ans r = ship(20, 9, tg, "TGAIN");
  CHECK(r.op == code::kLoaded && r.name == "TGAIN" && r.seq == 20 && r.owner == 9);
  CHECK(code::loaded() == 1 && dsp::library_size() == lib0 + 1);
  CHECK(exists("/.rytm/code/" + hexhash(tg) + ".scx"));
  CHECK(exists("/.rytm/code/.armed"));   // its constructors ran less than a second ago
  // INFO lists it like a built-in, with its params
  send({0x32, 1, 0, (uint8_t)lib0, 0});
  auto a = answers();
  CHECK(a.size() == 1 && a[0][11] == 5 && !memcmp(&a[0][12], "TGAIN", 5) && a[0][17] == 2);
  send({0x32, 2, 1, (uint8_t)lib0, 0});
  a = answers();
  CHECK(a.size() == 1 && !memcmp(&a[0][12], "GAIN", 4) && (a[0][16] << 7 | a[0][17]) == 8192);
  // only its offerer may PLACE it
  CHECK(place(21, 8, 0x7F, "TGAIN") == -dsp::kUnknown);
  int slot = place(22, 9, 0x7F, "TGAIN");
  CHECK(slot >= 0 && proc::slot(0, slot) && !strcmp(proc::slot(0, slot)->name(), "TGAIN"));
  code::BlobView v;
  CHECK(code::blob(0, &v) && v.users == 1 && v.owner == 9);
  // the blob's pages: read + execute after loading (a write would fault): checked through /proc/self/maps? qemu
  // user mode keeps its own map; the protect calls themselves are checked by host_protect returning true.
  // a graph: stem IN 3 -> TGAIN -> OUT 2 / 3
  CHECK(rt(23, 9, 3, route::slot_chan(slot, 0), 8192) >= 0);
  CHECK(rt(24, 9, 3, route::slot_chan(slot, 1), 8192) >= 0);
  CHECK(rt(25, 9, route::slot_chan(slot, 0), 2, 8192) >= 0);
  CHECK(rt(26, 9, route::slot_chan(slot, 1), 3, 8192) >= 0);
  auto run_const = [&](float x) {
    for (int i = 0; i < 30; ++i) {
      for (int f = 0; f < 128; ++f) g_in[3][f] = x;
      block(128);
      answers();
    }
  };
  run_const(0.5f);
  CHECK(std::fabs(g_o[2][127] - 0.5f) < 1e-3f && std::fabs(g_o[3][127] - 0.5f) < 1e-3f);   // unity at the default
  // GAIN to 16383 (~x2) and INVERT on, through the lock service's BASE values
  base(9, slot, 0, {16383, 16383});
  run_const(0.25f);
  CHECK(std::fabs(g_o[2][127] - 0.25f * 127.0f / 64.0f) < 0.01f && std::fabs(g_o[3][127] + 0.25f * 127.0f / 64.0f) < 0.01f);
  base(9, slot, 0, {0, 0});
  run_const(0.25f);
  CHECK(std::fabs(g_o[2][127]) < 1e-6f);
  // a second after the first PLACE the crash mark is gone
  struct timespec ts = {1, 100000000};
  nanosleep(&ts, nullptr);
  answers();
  answers();
  CHECK(!exists("/.rytm/code/.armed"));
  // offered again in the same session: answered at once, no transfer
  uint32_t fast = code::stats().fast;
  r = offer(27, 9, tg, "TGAIN");
  CHECK(r.op == code::kLoaded && code::stats().fast == fast + 1);
  // another owner offering the same blob: a clash
  r = offer(28, 5, tg, "TGAIN");
  CHECK(r.op == code::kRefused && r.code == code::kClash);
  // DROP while a slot holds it: unloaded only once the slot is freed
  send({code::kDrop, 9, 'T', 'G', 'A', 'I', 'N', 0, 0, 0});
  answers();
  CHECK(code::loaded() == 1);
  CHECK(place(29, 9, 0x7F, "TGAIN") == -dsp::kUnknown);   // nobody may PLACE a dropped blob
  CHECK(send({0x31, 9, 0x7F}));   // FREE every slot of owner 9
  settle();
  CHECK(code::loaded() == 0 && dsp::library_size() == lib0 && code::stats().unloaded >= 1);
  // offered again: the card holds it, loaded without a transfer
  uint32_t from_card = code::stats().from_card, sends0 = code::stats().sends;
  r = offer(30, 9, tg, "TGAIN");
  CHECK(r.op == code::kLoaded && code::stats().from_card == from_card + 1 && code::stats().sends == sends0);
  CHECK(place(31, 9, 0x7F, "TGAIN") >= 0);
  // the companion's HELLO: the slots freed, the owner forgotten (blob still loaded); PLACE needs a new OFFER
  send({0x00, 0, 0, 0, 0, 1});
  settle();
  CHECK(code::loaded() == 1 && place(32, 9, 0x7F, "TGAIN") == -dsp::kUnknown);
  CHECK(offer(33, 9, tg, "TGAIN").op == code::kLoaded && place(34, 9, 0x7F, "TGAIN") >= 0);
  // the crash mark: a boot that finds .armed with its hash refuses it with 13 until a new version
  CHECK(send({0x31, 9, 0x7F}));
  send({code::kDrop, 9, 'T', 'G', 'A', 'I', 'N', 0, 0, 0});
  settle();
  CHECK(code::loaded() == 0);
  {
    std::string p = g_card + "/.rytm/code/.armed";
    FILE* f = fopen(p.c_str(), "wb");
    CHECK(f);
    std::string line = hexhash(tg) + "\n";
    fwrite(line.data(), 1, line.size(), f);
    fclose(f);
  }
  code::card_reboot_for_test();
  r = offer(35, 9, tg, "TGAIN");
  CHECK(r.op == code::kRefused && r.code == code::kCrashed);
  CHECK(!exists("/.rytm/code/.armed"));
  CHECK(slurp("/.rytm/code/index.txt").find(" TGAIN ") != std::string::npos);
  // a new version (other bytes, the same name) is taken
  Bytes tg2 = tg;
  tg2[offsetof(scx_header, reserved)] ^= 0x01;   // a header byte nothing reads: other bytes, another hash
  r = ship(36, 9, tg2, "TGAIN");
  CHECK(r.op == code::kLoaded);
  CHECK(place(37, 9, 0x7F, "TGAIN") >= 0);
  printf("test_code: TGAIN loaded, placed and run (%zu bytes)\n", tg.size());
}

// ---- one blob, two boxes (S8 gap 4): one load shared, each box's owner may PLACE it, each box lets go alone ----
static bool all_on(int link) {
  for (int l : g_out_link) if (l != link) return false;
  return !g_out_link.empty();
}
static void test_two_boxes(const Bytes& tg) {
  // the state test_tgain left: box 0's owner 9 holds a TGAIN in a slot. Freed and dropped first
  g_box = 0;
  CHECK(send({0x31, 9, 0x7F}));
  send({code::kDrop, 9, 'T', 'G', 'A', 'I', 'N', 0, 0, 0});
  settle();
  CHECK(code::loaded() == 0);
  const int lib0 = dsp::library_size();
  Bytes t3 = tg;
  t3[offsetof(scx_header, reserved)] ^= 0x02;   // another hash (tg itself is marked crashed by test_tgain)

  // box 0 ships it; box 1 offers the same blob with the same owner byte: 74 at once on box 1's link, no second load
  Ans r = ship(40, 9, t3, "TGAIN");
  CHECK(r.op == code::kLoaded && code::loaded() == 1);
  const uint32_t fast = code::stats().fast, sends = code::stats().sends, loads = code::stats().loaded;
  g_box = 1;
  r = offer(41, 9, t3, "TGAIN");
  CHECK(r.op == code::kLoaded && r.seq == 41 && r.owner == 9 && all_on(1));
  CHECK(code::stats().fast == fast + 1 && code::stats().sends == sends && code::stats().loaded == loads);
  CHECK(code::loaded() == 1 && dsp::library_size() == lib0 + 1);
  code::BlobView v;
  CHECK(code::blob(0, &v) && v.owner == 9 && v.owner1 == kv::owner_key(1, 9));
  // either box's owner PLACEs it, in its own slots; another owner byte on box 1 is refused (unknown) and its OFFER clashes
  const int s1 = place(42, 9, 0x7F, "TGAIN");
  CHECK(s1 >= 0 && all_on(1) && proc::slot(1, s1) && !strcmp(proc::slot(1, s1)->name(), "TGAIN"));
  CHECK(place(43, 5, 0x7F, "TGAIN") == -dsp::kUnknown);
  r = offer(44, 5, t3, "TGAIN");
  CHECK(r.op == code::kRefused && r.code == code::kClash && all_on(1));
  g_box = 0;
  const int s0 = place(45, 9, 0x7F, "TGAIN");
  CHECK(s0 >= 0 && all_on(0) && proc::slot(0, s0) && !strcmp(proc::slot(0, s0)->name(), "TGAIN"));
  CHECK(code::blob(0, &v) && v.users == 2);
  settle();

  // box 0 drops it: box 1 still holds it (loaded, PLACEable by box 1, not by box 0); box 0's slot runs on until freed
  send({code::kDrop, 9, 'T', 'G', 'A', 'I', 'N', 0, 0, 0});
  settle();
  CHECK(code::loaded() == 1 && code::blob(0, &v) && v.owner == -1 && v.owner1 == kv::owner_key(1, 9));
  CHECK(place(46, 9, 0x7F, "TGAIN") == -dsp::kUnknown);
  CHECK(send({0x31, 9, 0x7F}));
  settle();
  CHECK(code::loaded() == 1);
  g_box = 1;
  CHECK(place(47, 9, 0x7F, "TGAIN") >= 0);
  // box 0's HELLO leaves box 1's hold alone; box 1's HELLO lets go (the blob stays loaded, evictable, PLACE needs an OFFER)
  g_box = 0;
  send({0x00, 0, 0, 0, 0, 1});
  settle();
  g_box = 1;
  CHECK(code::blob(0, &v) && v.owner1 == kv::owner_key(1, 9));
  send({0x00, 0, 0, 0, 0, 1});
  settle();
  CHECK(code::loaded() == 1 && code::blob(0, &v) && v.owner == -1 && v.owner1 == -1 && v.users == 0);
  CHECK(place(48, 9, 0x7F, "TGAIN") == -dsp::kUnknown);
  // offered again by both: shared again; box 1 drops while box 0 holds it, then box 0 drops: unloaded
  CHECK(offer(49, 9, t3, "TGAIN").op == code::kLoaded);
  g_box = 0;
  CHECK(offer(50, 3, t3, "TGAIN").op == code::kLoaded && code::blob(0, &v) && v.owner == 3);
  g_box = 1;
  send({code::kDrop, 9, 'T', 'G', 'A', 'I', 'N', 0, 0, 0});
  settle();
  CHECK(code::loaded() == 1);
  g_box = 0;
  CHECK(place(51, 3, 0x7F, "TGAIN") >= 0 && send({0x31, 3, 0x7F}));
  send({code::kDrop, 3, 'T', 'G', 'A', 'I', 'N', 0, 0, 0});
  settle();
  CHECK(code::loaded() == 0 && dsp::library_size() == lib0);

  // both boxes offer a blob neither has: both 73. Box 0 uploads (74); box 1's upload after it is the same load (74)
  Bytes t4 = tg;
  t4[offsetof(scx_header, reserved)] ^= 0x04;
  CHECK(offer(52, 9, t4, "TGAIN").op == code::kSend);
  g_box = 1;
  CHECK(offer(53, 9, t4, "TGAIN").op == code::kSend && all_on(1));
  g_box = 0;
  CHECK(bulk_open(100, 9, (uint32_t)t4.size(), "TGAIN", &t4).op == bulk::kWant);
  CHECK(chunks(100, 9, t4, 0, (uint32_t)t4.size()).empty());
  auto c = commit(100, 9);
  CHECK(c.size() == 2 && c[0].op == bulk::kDone && c[0].code == 0 && c[1].op == code::kLoaded && all_on(0));
  const uint32_t loads2 = code::stats().loaded;
  g_box = 1;
  CHECK(bulk_open(101, 9, (uint32_t)t4.size(), "TGAIN", &t4).op == bulk::kWant);
  CHECK(chunks(101, 9, t4, 0, (uint32_t)t4.size()).empty());
  c = commit(101, 9);
  CHECK(c.size() == 2 && c[0].op == bulk::kDone && c[0].code == 0 && c[1].op == code::kLoaded && c[1].seq == 53 && all_on(1));
  CHECK(code::loaded() == 1 && code::stats().loaded == loads2);
  CHECK(code::blob(0, &v) && v.owner == 9 && v.owner1 == kv::owner_key(1, 9));
  CHECK(place(54, 9, 0x7F, "TGAIN") >= 0);
  g_box = 0;
  CHECK(place(55, 9, 0x7F, "TGAIN") >= 0);
  printf("test_code: one TGAIN load shared by both boxes\n");
}

// ---- a voice blob (SCX_VOICE=<plaits.scx>, sidecar-mods' PLAITS voice): trigs and knobs through TRIG / PARAM ----
static float peak_of(int ch, int from, int to) {
  float m = 0.0f;
  for (int f = from; f < to; ++f) m = std::fmax(m, std::fabs(g_o[ch][f]));
  return m;
}
static void test_voice_blob(const Bytes& vb) {
  Ans r = ship(40, 0x44, vb, "PLAITS");
  CHECK(r.op == code::kLoaded && r.name == "PLAITS");
  int slot = place(41, 0x44, 0x7F, "PLAITS");
  CHECK(slot >= 0);
  if (slot < 0) return;
  CHECK(rt(42, 0x44, route::slot_chan(slot, 0), 4, 8192) >= 0);   // onto BD's Overbridge input
  settle();
  memset(g_in, 0, sizeof g_in);
  block(128);
  CHECK(peak_of(4, 0, 128) < 1e-4f);                            // silent before a trig
  // knobs: LEV 100, ENG zone 5 (VA), HRM TIM MOR 64, DEC 80, LPG 64, TUN 64 (as the Rytm's words >> 2: value x 64)
  CHECK(send({0x38, 0x44, (uint8_t)slot, 0, 8, 100 * 64 >> 7, 0, 40 * 64 >> 7, 0, 64 * 64 >> 7, 0, 64 * 64 >> 7, 0,
              64 * 64 >> 7, 0, 80 * 64 >> 7, 0, 64 * 64 >> 7, 0, 64 * 64 >> 7, 0}));
  CHECK(send({0x37, 0x44, (uint8_t)slot, 0, 48, 110, 0, 0, 0, 1}));
  float early = 0.0f, late = 0.0f;
  bool finite = true;
  for (int i = 0; i < 375; ++i) {                                 // 1 s at 48 kHz
    block(128);
    for (int f = 0; f < 128; ++f) finite = finite && std::isfinite(g_o[4][f]);
    if (i < 20) early = std::fmax(early, peak_of(4, 0, 128));
    if (i >= 360) late = std::fmax(late, peak_of(4, 0, 128));
    CHECK(peak_of(5, 0, 128) == 0.0f);                            // nothing on SD's input
  }
  CHECK(finite && early > 0.05f && early <= 1.5f);               // sounds on the trig
  // each zone of ENG renders without NaN, after a trig with its knobs as the tail
  for (int z = 0; z < 17; ++z) {
    int v = (z * 128 + 64) / 17;
    CHECK(send({0x37, 0x44, (uint8_t)slot, 0, 60, 100, 0, 0, 0, 2, 1, 1, (uint8_t)(v * 64 >> 7), 0}));
    bool ok = true;
    float pk = 0.0f;
    for (int i = 0; i < 40; ++i) {
      block(128);
      for (int f = 0; f < 128; ++f) ok = ok && std::isfinite(g_o[4][f]);
      pk = std::fmax(pk, peak_of(4, 0, 128));
    }
    CHECK(ok && pk < 4.0f);
    if (!ok || pk >= 4.0f) printf("test_code: PLAITS zone %d: finite %d peak %f\n", z, (int)ok, pk);
  }
  // page 2 (params 8..14: TMD MMD FM AUX FIN VEL GLD) at their ends: still sounds, finite; VEL 127 follows velocity
  {
    auto pk_after = [&](uint8_t vel) {
      CHECK(send({0x37, 0x44, (uint8_t)slot, 0, 60, vel, 0, 0, 0, 3}));
      float pk = 0.0f;
      bool ok = true;
      for (int i = 0; i < 40; ++i) {
        block(128);
        for (int f = 0; f < 128; ++f) ok = ok && std::isfinite(g_o[4][f]);
        pk = std::fmax(pk, peak_of(4, 0, 128));
      }
      CHECK(ok);
      return pk;
    };
    CHECK(send({0x38, 0x44, (uint8_t)slot, 1, 1, 40 * 64 >> 7, 0}));   // ENG back to VA
    CHECK(send({0x38, 0x44, (uint8_t)slot, 8, 7, 127, 0, 0, 0, 127, 0, 64, 0, 0, 0, 127, 0, 127, 0}));
    float loud = pk_after(127), soft = pk_after(16);
    CHECK(loud > 0.02f && loud < 4.0f && soft < loud * 0.5f);
    if (!(soft < loud * 0.5f)) printf("test_code: PLAITS page 2: loud %f soft %f\n", loud, soft);
    CHECK(send({0x38, 0x44, (uint8_t)slot, 8, 7, 64, 0, 64, 0, 64, 0, 0, 0, 64, 0, 0, 0, 0, 0}));
  }
  printf("test_code: PLAITS loaded, placed, trigged (peak %.3f, after 1 s %.3f; %zu bytes)\n", early, late, vb.size());
}
#endif
#if defined(__aarch64__)
// DAISYSP (sidecar-mods 0034): its own exciter on each model, a noise burst, and a Rytm voice's stem as the exciter
static void test_daisysp_blob(const Bytes& vb) {
  Ans r = ship(50, 0x51, vb, "DAISYSP");
  CHECK(r.op == code::kLoaded && r.name == "DAISYSP");
  int slot = place(51, 0x51, 0x7F, "DAISYSP");
  CHECK(slot >= 0);
  if (slot < 0) return;
  CHECK(rt(52, 0x51, route::slot_chan(slot, 0), 11, 8192) >= 0);  // onto CY/CB's Overbridge input
  settle();
  memset(g_in, 0, sizeof g_in);
  block(128);
  CHECK(peak_of(11, 0, 128) < 1e-4f);                             // silent before a trig
  // one ENG / INP pair: the knobs (LEV 100, STR BRI DMP 64, EXC 64, TUN 64), a trig, ~0.3 s; the peak, all finite
  auto run = [&](int eng, int inp, bool stem) {
    uint8_t ev = (uint8_t)(((eng * 128 + 64) / 3) * 64 >> 7), iv = (uint8_t)(((inp * 128 + 64) / 11) * 64 >> 7);
    CHECK(send({0x38, 0x51, (uint8_t)slot, 0, 8, 100 * 64 >> 7, 0, ev, 0, 64 * 64 >> 7, 0, 64 * 64 >> 7, 0,
                64 * 64 >> 7, 0, iv, 0, 64 * 64 >> 7, 0, 64 * 64 >> 7, 0}));
    for (int i = 0; i < 40; ++i) block(128);                       // the last ring dies down
    CHECK(send({0x37, 0x51, (uint8_t)slot, 0, 60, 100, 0, 0, 0, 3}));
    float pk = 0.0f;
    bool ok = true;
    for (int i = 0; i < 110; ++i) {
      if (stem) for (int f = 0; f < 128; ++f) g_in[2][f] = i == 0 && f < 48 ? (f & 1 ? 0.8f : -0.8f) : 0.0f;
      block(128);
      for (int f = 0; f < 128; ++f) ok = ok && std::isfinite(g_o[11][f]);
      pk = std::fmax(pk, peak_of(11, 0, 128));
    }
    memset(g_in, 0, sizeof g_in);
    CHECK(ok && pk < 1.01f);
    return ok ? pk : -1.0f;
  };
  float p[3][3];
  for (int e = 0; e < 3; ++e) {
    p[e][0] = run(e, 0, false);                                      // INT
    p[e][1] = run(e, 2, false);                                      // NOISE
    p[e][2] = run(e, 3, true);                                       // BD's stem (the route gives it the block's input)
    printf("test_code: DAISYSP %s: INT %.3f NOISE %.3f BD %.3f\n", e == 0 ? "MODAL" : e == 1 ? "STRING" : "RESON",
           p[e][0], p[e][1], p[e][2]);
    CHECK(p[e][0] > 0.01f && p[e][1] > 0.01f);
  }
  // BD's stem reaches the block only once routed: route it, and every model rings from it
  CHECK(rt(53, 0x51, 2, route::slot_chan(slot, 0), 8192) >= 0);
  settle();
  for (int e = 0; e < 3; ++e) {
    float pk = run(e, 3, true);
    printf("test_code: DAISYSP %s from BD's stem: %.3f\n", e == 0 ? "MODAL" : e == 1 ? "STRING" : "RESON", pk);
    CHECK(pk > 0.01f && p[e][2] < 1e-4f);
  }
  // page 2 (params 8..10: XTN XDC XMX): NOISE into RESON, dark and long, the burst mixed in: finite, louder with XMX
  {
    CHECK(send({0x38, 0x51, (uint8_t)slot, 8, 3, 0, 0, 127, 0, 0, 0}));
    float plain = run(2, 2, false);
    CHECK(send({0x38, 0x51, (uint8_t)slot, 10, 1, 127, 0}));
    float mixed = run(2, 2, false);
    printf("test_code: DAISYSP page 2: dark long NOISE %.3f, burst mixed in %.3f\n", plain, mixed);
    CHECK(plain > 1e-3f && plain < 4.0f && mixed > plain && mixed < 4.0f);
    CHECK(send({0x38, 0x51, (uint8_t)slot, 8, 3, 127, 0, 64, 0, 0, 0}));
  }
  printf("test_code: DAISYSP loaded, placed, trigged (%zu bytes)\n", vb.size());
}
#endif

int main() {
  char tmpl[] = "/tmp/core-code-XXXXXX";
  CHECK(mkdtemp(tmpl));
  g_card = tmpl;
  host_set_card(tmpl);
  Fs fs;
  CHECK(fs.begin());
  hooks.to_rytm = capture;
  CHECK(kv::link::attach_generic());
  test_check();

  void* dsp_arena = std::aligned_alloc(64, dsp::kArenaSlots * dsp::kSlotBytes);
  CHECK(dsp::begin(dsp_arena, dsp::kArenaSlots * dsp::kSlotBytes));
  // the code arena: 2 MB, 64 KB aligned, from mmap so mprotect applies
  const size_t arena_n = 2u << 20;
  uint8_t* raw = (uint8_t*)mmap(nullptr, arena_n + code::kUnit, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(raw != MAP_FAILED);
  uint8_t* arena = (uint8_t*)(((uintptr_t)raw + code::kUnit - 1) & ~(uintptr_t)(code::kUnit - 1));
  static uint8_t buf_a[code::kMaxBlob], buf_b[code::kMaxBlob];
  CHECK(!code::begin(arena + 1, arena_n, buf_a, buf_b, &kBoard));
  static uint8_t bulk_buf[code::kMaxBlob];   // the upload's (core/bulk): code registers kind 1 at begin
  CHECK(bulk::begin(bulk_buf, sizeof bulk_buf));
  CHECK(code::begin(arena, arena_n, buf_a, buf_b, &kBoard));
  send({0x00, 0, 0, 0, 0, 1});   // the companion's HELLO
  answers();
  test_wire();
#if defined(__aarch64__)
  const char* tp = getenv("SCX_TGAIN");
  if (!tp) { fprintf(stderr, "test_code: SCX_TGAIN=<tgain.scx> is needed on AArch64\n"); return 1; }
  FILE* f = fopen(tp, "rb");
  CHECK(f);
  Bytes tg;
  uint8_t buf[4096];
  size_t k;
  while ((k = fread(buf, 1, sizeof buf, f)) > 0) tg.insert(tg.end(), buf, buf + k);
  fclose(f);
  test_tgain(tg);
  test_two_boxes(tg);
  // The voice blob needs core/dsp's TRIG (37) / PARAM (38) ops: in since the voice-graphs port (S8f).
  constexpr bool kVoiceOps = true;
  if (const char* vp = getenv("SCX_VOICE"); vp && kVoiceOps) {
    FILE* g = fopen(vp, "rb");
    CHECK(g);
    Bytes vb;
    while (g && (k = fread(buf, 1, sizeof buf, g)) > 0) vb.insert(vb.end(), buf, buf + k);
    if (g) fclose(g);
    test_voice_blob(vb);
  } else {
    printf(kVoiceOps ? "test_code: no voice blob (SCX_VOICE=<plaits.scx> runs one)\n"
                     : "test_code: voice blob not run (needs TRIG / PARAM, voice-graphs port)\n");
  }
  if (const char* dp = getenv("SCX_DAISYSP")) {
    FILE* g = fopen(dp, "rb");
    CHECK(g);
    Bytes db;
    while (g && (k = fread(buf, 1, sizeof buf, g)) > 0) db.insert(db.end(), buf, buf + k);
    if (g) fclose(g);
    test_daisysp_blob(db);
  } else {
    printf("test_code: no DAISYSP blob (SCX_DAISYSP=<daisysp.scx> runs it)\n");
  }
#else
  printf("test_code: blob code not run (not AArch64; make -C core test-aarch64 runs it)\n");
#endif
  return 0;
}
