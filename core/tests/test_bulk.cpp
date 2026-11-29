// core/tests/test_bulk.cpp - the generic bulk transfer (core/bulk, port step S8n): an upload in chunks with repeats,
// gaps and a resume, the hash check, refusals (size, kind, name, busy, version), a download by pulls, CLOSE and HELLO
// ending a transfer, a stall forgotten; and the same through kv::link's queue as the Pi runs it.
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "bulk/bulk.h"
#include "check.h"
#include "host/core_port.h"
#include "hooks.h"
#include "kv/kv.h"
#include "kv/link.h"
#include "lib/sha256.h"

using namespace core;

namespace {
std::vector<uint8_t> msg(uint8_t op, std::vector<uint8_t> body, uint8_t ver = 1) {
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54, 0x51, ver, op};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  return m;
}
void p32(std::vector<uint8_t>& b, uint32_t v) {
  b.push_back((uint8_t)(v >> 28 & 0x0F)), b.push_back((uint8_t)(v >> 21 & 0x7F)), b.push_back((uint8_t)(v >> 14 & 0x7F));
  b.push_back((uint8_t)(v >> 7 & 0x7F)), b.push_back((uint8_t)(v & 0x7F));
}
uint32_t g32(const uint8_t* b) {
  return (uint32_t)b[0] << 28 | (uint32_t)b[1] << 21 | (uint32_t)b[2] << 14 | (uint32_t)b[3] << 7 | b[4];
}
void name8(std::vector<uint8_t>& b, const char* n) {
  for (int i = 0; i < 8; ++i) b.push_back(i < (int)strlen(n) ? (uint8_t)n[i] : 0);
}
std::vector<uint8_t> open(int seq, int owner, int dir, int kind, uint32_t size, const char* name, const uint8_t* sha = nullptr) {
  std::vector<uint8_t> b = {(uint8_t)seq, (uint8_t)owner, (uint8_t)dir, (uint8_t)kind};
  p32(b, size);
  name8(b, name);
  if (sha) {
    uint8_t p[40];
    int n = kv::pack7(sha, 32, p);
    b.insert(b.end(), p, p + n);
  }
  return msg(bulk::kOpen, b);
}
std::vector<uint8_t> chunk(int seq, int owner, uint32_t off, const std::string& d, uint32_t k) {
  std::vector<uint8_t> b = {(uint8_t)seq, (uint8_t)owner};
  p32(b, off);
  uint8_t p[140];
  int n = kv::pack7((const uint8_t*)d.data() + off, (int)k, p);
  b.insert(b.end(), p, p + n);
  return msg(bulk::kChunk, b);
}
std::vector<uint8_t> pull(int seq, int owner, uint32_t off) {
  std::vector<uint8_t> b = {(uint8_t)seq, (uint8_t)owner};
  p32(b, off);
  return msg(bulk::kChunk, b);
}
std::vector<uint8_t> two(uint8_t op, int seq, int owner) { return msg(op, {(uint8_t)seq, (uint8_t)owner}); }

// one message as the link runs it (control core, then the card core)
int send(const std::vector<uint8_t>& m) {
  int r = bulk::from_host(m.data(), (int)m.size());
  if (r == 1) bulk::card_op(0, m.data(), (int)m.size());
  return r;
}
struct Ans { uint8_t op, seq, owner; std::vector<uint8_t> b; };
std::vector<Ans> answers() {
  std::vector<Ans> v;
  uint8_t a[200];
  for (int n; (n = bulk::take_answer(a, sizeof a)) > 0;) {
    CHECK(a[0] == 0xF0 && a[4] == 0x51 && a[5] == 1 && a[n - 1] == 0xF7);
    for (int i = 1; i < n - 1; ++i) CHECK(!(a[i] & 0x80));
    v.push_back(Ans{a[6], a[7], a[8], std::vector<uint8_t>(a + 9, a + n - 1)});
  }
  return v;
}

std::string g_got, g_name;
int g_owner = -1, g_result = 0;
int up(int owner, const char* name, const uint8_t* d, uint32_t n) {
  g_owner = owner, g_name = name, g_got.assign((const char*)d, n);
  return g_result;
}
std::string g_src;
bool down(int owner, const char* name, const uint8_t** d, uint32_t* n) {
  if (strcmp(name, "PROJ")) return false;
  *d = (const uint8_t*)g_src.data(), *n = (uint32_t)g_src.size();
  return true;
}
std::vector<std::vector<uint8_t>> g_out;
void capture(const uint8_t* d, int n) { g_out.emplace_back(d, d + n); }
}  // namespace

int main() {
  host_fake_time(true, 1000000);
  static uint8_t buf[64 * 1024];
  CHECK(bulk::begin(buf, sizeof buf));
  CHECK(bulk::set_kind(0, bulk::Kind{40000, up, down, false}) && !bulk::set_kind(8, bulk::Kind{}));
  std::string d(5000, '\0');
  for (size_t i = 0; i < d.size(); ++i) d[i] = (char)(i * 7 + (i >> 5));
  uint8_t sha[32];
  lib::sha256(d.data(), d.size(), sha);

  // ---- an upload: OPEN -> WANT 0, chunks (one repeated, one gap), COMMIT -> DONE, the kind got every byte
  CHECK(send(open(1, 4, 0, 0, (uint32_t)d.size(), "PROJ", sha)) == 1);
  auto a = answers();
  CHECK(a.size() == 1 && a[0].op == bulk::kWant && a[0].seq == 1 && a[0].owner == 4 && g32(&a[0].b[0]) == 0 && g32(&a[0].b[5]) == 5000);
  for (uint32_t off = 0; off < 2240; off += 112) CHECK(send(chunk(1, 4, off, d, 112)) == 1);
  CHECK(send(chunk(1, 4, 1120, d, 112)) == 1);   // a repeat: ignored
  CHECK(answers().empty());
  CHECK(send(chunk(1, 4, 3360, d, 112)) == 1);   // a gap: WANT from what arrived
  a = answers();
  CHECK(a.size() == 1 && a[0].op == bulk::kWant && g32(&a[0].b[0]) == 2240);
  CHECK(send(two(bulk::kCommit, 2, 4)) == 1);    // short: WANT again
  a = answers();
  CHECK(a.size() == 1 && a[0].op == bulk::kWant && a[0].seq == 2 && g32(&a[0].b[0]) == 2240);
  // a resume: the same OPEN again answers from where it is
  CHECK(send(open(3, 4, 0, 0, (uint32_t)d.size(), "PROJ", sha)) == 1);
  a = answers();
  CHECK(a.size() == 1 && a[0].op == bulk::kWant && a[0].seq == 3 && g32(&a[0].b[0]) == 2240);
  for (uint32_t off = 2240; off < d.size(); off += 112) CHECK(send(chunk(3, 4, off, d, std::min<uint32_t>(112, (uint32_t)d.size() - off))) == 1);
  g_result = 0;
  CHECK(send(two(bulk::kCommit, 4, 4)) == 1);
  a = answers();
  CHECK(a.size() == 1 && a[0].op == bulk::kDone && a[0].seq == 4 && a[0].b[0] == 0);
  CHECK(g_got == d && g_owner == 4 && g_name == "PROJ" && !bulk::stats().on);
  // the kind's own result goes back in DONE; no hash is fine
  g_result = 9;
  CHECK(send(open(5, 4, 0, 0, 100, "X")) == 1);
  answers();
  CHECK(send(chunk(5, 4, 0, d, 100)) == 1 && send(two(bulk::kCommit, 6, 4)) == 1);
  a = answers();
  CHECK(a.size() == 1 && a[0].op == bulk::kDone && a[0].b[0] == 9 && g_got == d.substr(0, 100));
  // a wrong hash: REFUSED 10, the kind never called
  g_got.clear();
  uint8_t bad[32];
  memcpy(bad, sha, 32), bad[0] ^= 1;
  CHECK(send(open(7, 4, 0, 0, 200, "X", bad)) == 1);
  answers();
  CHECK(send(chunk(7, 4, 0, d, 112)) == 1 && send(chunk(7, 4, 112, d, 88)) == 1 && send(two(bulk::kCommit, 8, 4)) == 1);
  a = answers();
  CHECK(a.size() == 1 && a[0].op == bulk::kRefused && a[0].b[0] == bulk::kHashBad && g_got.empty());

  // ---- refusals
  auto refused = [&](const std::vector<uint8_t>& m, int code) {
    CHECK(send(m) == 1);
    auto r = answers();
    return r.size() == 1 && r[0].op == bulk::kRefused && r[0].b[0] == code;
  };
  CHECK(refused(open(9, 4, 0, 0, 40001, "X"), bulk::kFull));       // past the kind's max
  CHECK(refused(open(9, 4, 0, 0, 0, "X"), bulk::kBad));            // nothing to send
  CHECK(refused(open(9, 4, 0, 3, 10, "X"), bulk::kUnknown));       // no such kind
  CHECK(refused(open(9, 4, 0, 0, 10, "proj"), bulk::kBad));        // a name in lower case
  CHECK(refused(open(9, 4, 2, 0, 10, "X"), bulk::kBad));           // no such direction
  CHECK(refused(open(9, 4, 1, 0, 0, "NONE"), bulk::kUnknown));     // nothing of that name to take
  CHECK(bulk::set_kind(1, bulk::Kind{40000, up, nullptr, true}));  // a kind that needs the hash (core/code's)
  CHECK(refused(open(9, 4, 0, 1, 10, "X"), bulk::kBad));           // ... refused without one
  CHECK(send(open(9, 4, 0, 1, 10, "X", sha)) == 1 && answers()[0].op == bulk::kWant);   // ... taken with one
  CHECK(send(two(bulk::kClose, 9, 4)) == 1 && !bulk::stats().on);
  CHECK(refused(two(bulk::kCommit, 9, 4), bulk::kBad));            // nothing under way
  CHECK(send(open(9, 4, 0, 0, 10, "X")) == 1);                     // busy: another owner is refused 3 ...
  answers();
  CHECK(refused(open(10, 5, 0, 0, 10, "Y"), bulk::kFull));
  host_fake_time(true, 1000000 + 6000000ull);                      // ... until it stalls
  bulk::card_poll();
  CHECK(!bulk::stats().on && bulk::stats().stalls == 1);
  CHECK(send(open(11, 5, 0, 0, 10, "Y")) == 1 && answers()[0].op == bulk::kWant);
  CHECK(send(two(bulk::kClose, 12, 5)) == 1 && !bulk::stats().on);   // CLOSE ends it
  // malformed: dropped at the control core
  CHECK(bulk::from_host(msg(bulk::kOpen, {1, 2, 3}).data(), 11) == -1);
  auto v2 = msg(bulk::kCommit, {1, 2}, 2);
  CHECK(bulk::from_host(v2.data(), (int)v2.size()) == 0);
  auto hi = two(bulk::kCommit, 1, 0x80 | 2);
  CHECK(bulk::from_host(hi.data(), (int)hi.size()) == -1);

  // ---- a download: OPEN down -> WANT with the size, pulls -> CHUNKs, the whole thing back
  g_src = d.substr(0, 1000);
  CHECK(send(open(20, 4, 1, 0, 0, "PROJ")) == 1);
  a = answers();
  CHECK(a.size() == 1 && a[0].op == bulk::kWant && g32(&a[0].b[5]) == 1000);
  std::string back;
  for (uint32_t off = 0; off < 1000;) {
    CHECK(send(pull(21, 4, off)) == 1);
    a = answers();
    CHECK(a.size() == 1 && a[0].op == bulk::kData && g32(&a[0].b[0]) == off);
    uint8_t raw[120];
    int rn = kv::unpack7(&a[0].b[5], (int)a[0].b.size() - 5, raw);
    CHECK(rn > 0 && rn <= 112);
    back.append((const char*)raw, rn);
    off += rn;
  }
  CHECK(back == g_src);
  CHECK(send(pull(22, 4, 1000)) == 1);   // at the end: an empty CHUNK
  a = answers();
  CHECK(a.size() == 1 && a[0].op == bulk::kData && a[0].b.size() == 5);
  CHECK(refused(pull(23, 4, 1001), bulk::kBad));
  bulk::card_hello(0);   // the link's HELLO ends it
  CHECK(!bulk::stats().on);

  // ---- through kv::link as the Pi runs it (no card core here: host_step runs the card side)
  bulk::reset_for_tests();
  CHECK(bulk::set_kind(0, bulk::Kind{40000, up, down, false}));
  hooks.to_rytm = capture;
  g_out.clear();
  auto m = open(30, 2, 0, 0, 300, "LINK", nullptr);
  CHECK(kv::link::from_host(m.data(), (int)m.size()));
  kv::link::host_step(8);
  CHECK(g_out.size() == 1 && g_out[0][6] == bulk::kWant);
  for (uint32_t off = 0; off < 300; off += 112) {
    auto c = chunk(30, 2, off, d, std::min<uint32_t>(112, 300 - off));
    CHECK(kv::link::from_host(c.data(), (int)c.size()));
  }
  auto c = two(bulk::kCommit, 31, 2);
  CHECK(kv::link::from_host(c.data(), (int)c.size()));
  g_out.clear(), g_result = 0;
  for (int i = 0; i < 4; ++i) kv::link::host_step(8);
  CHECK(g_out.size() == 1 && g_out[0][6] == bulk::kDone && g_got == d.substr(0, 300) && g_name == "LINK");

  printf("test_bulk: PASS\n");
  return 0;
}
