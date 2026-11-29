// core/tests/test_webmods.cpp - mods' web bundles (core/webmods, S8j): the bundle format's refusals, the web ops through the
// host link from both boxes (OFFER, SEND, the upload as BULK kind 2, READY; REFUSED for a bad name, over the cap, a name
// clash between boxes, a hash mismatch), the card store (files, .bundle, index; a new version replaces the old files; the
// card's cap evicts the oldest unlisted bundle), the fast path after a HELLO and after a reboot, the per-box lists (a box's
// HELLO empties only its own), the URL mapping for /next/mods/<name>/ and the /ws scope.
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bulk/bulk.h"
#include "check.h"
#include "device/a4.h"
#include "device/device.h"
#include "generic/generic.h"
#include "hooks.h"
#include "kv/kv.h"
#include "kv/link.h"
#include "lib/sha256.h"
#include "platform.h"
#include "webmods/webmods.h"

namespace core { void host_fake_time(bool on, uint64_t us); }
using namespace core;
using Bytes = std::vector<uint8_t>;
using Msgs = std::vector<Bytes>;

static Msgs g_out0, g_out1;
static std::string g_card;
static void out0(const uint8_t* m, int n) { g_out0.emplace_back(m, m + n); }
static void out1(const uint8_t* m, int n) { g_out1.emplace_back(m, m + n); }
static uint64_t g_us = 1000000;
static void drain() { for (int i = 0; i < 64 && kv::link::host_step(8); ++i) {} }
static void run(uint32_t ms) {
  for (uint32_t i = 0; i < ms; i += 10) g_us += 10000, host_fake_time(true, g_us), gen::tick((uint32_t)(g_us / 1000));
  drain();
}
static void in(int t, Bytes body) {
  Bytes m = {0xF0, 0x7D, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  gen::sysex_link(t, m.data(), (int)m.size());
  drain();
}
static void clear() { g_out0.clear(), g_out1.clear(); }
static Msgs& outs(int t) { return t ? g_out1 : g_out0; }
static int ops(const Msgs& o, uint8_t op) {
  int k = 0;
  for (auto& m : o) k += m.size() > 8 && m[4] == 0x51 && m[6] == op;
  return k;
}
static const Bytes* last_op(const Msgs& o, uint8_t op) {
  for (auto it = o.rbegin(); it != o.rend(); ++it)
    if (it->size() > 8 && (*it)[4] == 0x51 && (*it)[6] == op) return &*it;
  return nullptr;
}
static int index_of(const Msgs& o, uint8_t op) {
  for (size_t i = 0; i < o.size(); ++i) if (o[i].size() > 8 && o[i][4] == 0x51 && o[i][6] == op) return (int)i;
  return -1;
}
static void p32(Bytes& b, uint32_t v) {
  b.push_back((uint8_t)(v >> 28 & 0x0F)), b.push_back((uint8_t)(v >> 21 & 0x7F)), b.push_back((uint8_t)(v >> 14 & 0x7F));
  b.push_back((uint8_t)(v >> 7 & 0x7F)), b.push_back((uint8_t)(v & 0x7F));
}
static void name8(Bytes& b, const char* name) { for (int i = 0; i < 8; ++i) b.push_back(i < (int)strlen(name) ? (uint8_t)name[i] : 0); }
static Bytes sha37(const Bytes& d) {
  uint8_t h[32], p[40];
  lib::sha256(d.data(), d.size(), h);
  int n = kv::pack7(h, 32, p);
  return Bytes(p, p + n);
}
static Bytes kv_hello(uint32_t p) {
  return {0x51, 1, kv::kOpHello, (uint8_t)(p >> 28 & 0x0F), (uint8_t)(p >> 21 & 0x7F), (uint8_t)(p >> 14 & 0x7F),
          (uint8_t)(p >> 7 & 0x7F), (uint8_t)(p & 0x7F)};
}
static Bytes offer(int seq, int owner, const Bytes& bundle, const char* name, uint32_t size = 0xFFFFFFFF) {
  Bytes b = {0x51, 1, webmods::kOffer, (uint8_t)seq, (uint8_t)owner};
  Bytes h = sha37(bundle);
  b.insert(b.end(), h.begin(), h.end());
  p32(b, size == 0xFFFFFFFF ? (uint32_t)bundle.size() : size);
  name8(b, name);
  return b;
}
static Bytes drop(int owner, const char* name) {
  Bytes b = {0x51, 1, webmods::kDrop, (uint8_t)owner};
  name8(b, name);
  return b;
}

// a bundle: "SCWB" 1 0 <count u16> (<len> <path> <size u32>)* data
struct F { std::string path, body; };
static Bytes make_bundle(const std::vector<F>& files) {
  Bytes b = {'S', 'C', 'W', 'B', 1, 0, (uint8_t)(files.size() & 0xFF), (uint8_t)(files.size() >> 8)};
  for (auto& f : files) {
    b.push_back((uint8_t)f.path.size());
    b.insert(b.end(), f.path.begin(), f.path.end());
    uint32_t s = (uint32_t)f.body.size();
    for (int i = 0; i < 4; ++i) b.push_back((uint8_t)(s >> (8 * i)));
  }
  for (auto& f : files) b.insert(b.end(), f.body.begin(), f.body.end());
  return b;
}

// the upload over BULK kind 2 after 7C: OPEN up with the hash, CHUNKs, COMMIT
static void upload(int t, int seq, int owner, const Bytes& d, const char* name, const Bytes* hash_of = nullptr) {
  Bytes o = {0x51, 1, bulk::kOpen, (uint8_t)seq, (uint8_t)owner, bulk::kUp, (uint8_t)webmods::kBulkKind};
  p32(o, (uint32_t)d.size());
  name8(o, name);
  Bytes h = sha37(hash_of ? *hash_of : d);
  o.insert(o.end(), h.begin(), h.end());
  in(t, o);
  for (uint32_t off = 0; off < d.size(); off += kv::kChunk) {
    Bytes c = {0x51, 1, bulk::kChunk, (uint8_t)seq, (uint8_t)owner};
    p32(c, off);
    uint8_t pk[140];
    const int n = kv::pack7(d.data() + off, (int)std::min<size_t>(kv::kChunk, d.size() - off), pk);
    c.insert(c.end(), pk, pk + n);
    in(t, c);
  }
  in(t, {0x51, 1, bulk::kCommit, (uint8_t)seq, (uint8_t)owner});
  run(30);
}

static std::string read_file(const std::string& rel) {
  FILE* f = fopen((g_card + rel).c_str(), "rb");
  if (!f) return "<none>";
  std::string s;
  char b[4096];
  size_t k;
  while ((k = fread(b, 1, sizeof b, f)) > 0) s.append(b, k);
  fclose(f);
  return s;
}
static bool exists(const std::string& rel) {
  struct stat st;
  return stat((g_card + rel).c_str(), &st) == 0;
}

static void test_format() {
  webmods::File fs[webmods::kMaxFiles];
  int n = 0;
  Bytes ok = make_bundle({{"index.html", "<p>hi</p>"}, {"assets/app.js", "x()"}});
  CHECK(webmods::parse(ok.data(), (uint32_t)ok.size(), fs, webmods::kMaxFiles, &n) == 0 && n == 2);
  CHECK(fs[1].size == 3 && !memcmp(ok.data() + fs[1].off, "x()", 3) && fs[1].path_len == 13);
  auto bad = [&](const Bytes& b) { return webmods::parse(b.data(), (uint32_t)b.size(), fs, webmods::kMaxFiles, &n); };
  CHECK(bad(make_bundle({{"app.js", "x"}})) == webmods::kBad);                               // no index.html
  CHECK(bad(make_bundle({{"index.html", "a"}, {"../x", "b"}})) == webmods::kBad);            // ".."
  CHECK(bad(make_bundle({{"index.html", "a"}, {".secret", "b"}})) == webmods::kBad);         // hidden
  CHECK(bad(make_bundle({{"index.html", "a"}, {"a//b", "b"}})) == webmods::kBad);            // empty segment
  CHECK(bad(make_bundle({{"index.html", "a"}, {"/abs", "b"}})) == webmods::kBad);            // absolute
  CHECK(bad(make_bundle({{"index.html", "a"}, {"dir/", "b"}})) == webmods::kBad);            // trailing slash
  CHECK(bad(make_bundle({{"index.html", "a"}, {"a b", "b"}})) == webmods::kBad);             // alphabet
  CHECK(bad(make_bundle({{"index.html", "a"}, {"index.html", "b"}})) == webmods::kBad);      // a repeat
  CHECK(bad(make_bundle({{"index.html", "a"}, {"a", "b"}, {"a/b", "c"}})) == webmods::kBad); // a file and a folder
  Bytes cut = ok;
  cut.pop_back();
  CHECK(bad(cut) == webmods::kBad);   // shorter than its table says
  Bytes longer = ok;
  longer.push_back(0);
  CHECK(bad(longer) == webmods::kBad);
  Bytes magic = ok;
  magic[0] = 'X';
  CHECK(bad(magic) == webmods::kBad);
  std::vector<F> many = {{"index.html", "a"}};
  for (int i = 0; i < webmods::kMaxFiles; ++i) many.push_back({"f" + std::to_string(i), "b"});
  CHECK(bad(make_bundle(many)) == webmods::kFull);   // 65 files
  CHECK(webmods::name_ok("SCOPE") && webmods::name_ok("A_B-9") && !webmods::name_ok("scope") && !webmods::name_ok("") &&
        !webmods::name_ok("TOOLONGNM") && !webmods::name_ok("A.B"));
  printf("test_webmods: format ok\n");
}

static void test_path() {
  char p[200];
  CHECK(webmods::path("/next/mods/scope/", p, sizeof p) && !strcmp(p, "SD:/.sidecar/www-mods/scope/index.html"));
  CHECK(webmods::path("/next/mods/scope/assets/app.js", p, sizeof p) &&
        !strcmp(p, "SD:/.sidecar/www-mods/scope/assets/app.js"));
  CHECK(!webmods::path("/next/mods/scope", p, sizeof p));
  CHECK(!webmods::path("/next/mods/../x", p, sizeof p));
  CHECK(!webmods::path("/next/mods/scope/../index.html", p, sizeof p));
  CHECK(!webmods::path("/next/mods/scope/.x", p, sizeof p));   // hidden names
  CHECK(!webmods::path("/next/mods/scope.bundle", p, sizeof p));   // the meta file is never served
  CHECK(!webmods::path("/next/mods/SCOPE/", p, sizeof p));          // the folder's name is lower case
  CHECK(!webmods::path("/next/mods/index.txt", p, sizeof p));
  CHECK(!webmods::path("/next/index.html", p, sizeof p));
  CHECK(!webmods::path("/next/mods/toolongnm/", p, sizeof p));
  CHECK(!webmods::path("/next/mods/scope/a", p, 20));   // does not fit
  printf("test_webmods: path ok\n");
}

int main() {
  char tmpl[] = "/tmp/core-webmods-XXXXXX";
  CHECK(mkdtemp(tmpl));
  g_card = tmpl;
  host_set_card(tmpl);
  host_fake_time(true, g_us);
  test_format();
  test_path();

  hooks.to_rytm = out0;
  CHECK(gen::begin());
  CHECK(kv::link::attach_generic());
  device::set_out(1, out1);
  device::rytm_on_usb(true);
  static uint8_t buf[2u << 20];
  CHECK(bulk::begin(buf, sizeof buf));
  CHECK(webmods::begin());
  in(0, {0x35, 1, 0, 100, 1});
  in(1, {device::kCmdHello, 1, (uint8_t)(device::kIdA4 >> 7), (uint8_t)(device::kIdA4 & 0x7F), device::kProto, 'A', '4'});
  CHECK(device::g_links[1].box == &device::kA4);
  in(0, kv_hello(0x101));
  in(1, kv_hello(0x202));
  run(300);

  // ---- from each box alike: OFFER -> 7C SEND, upload, DONE 0 then 7B READY, on the asking box's own link
  const Bytes scope = make_bundle({{"index.html", "<h1>scope</h1>"}, {"assets/app.js", "console.log(1)"}});
  const Bytes keys = make_bundle({{"index.html", "<h1>keys</h1>"}});
  struct Case { int t; int owner; const char* name; const Bytes* b; const char* dir; };
  const Case cases[] = {{0, 3, "SCOPE", &scope, "scope"}, {1, 3, "KEYS", &keys, "keys"}};
  for (const Case& c : cases) {
    clear();
    in(c.t, offer(11, c.owner, *c.b, c.name));
    run(30);
    const Bytes* s = last_op(outs(c.t), webmods::kSend);
    CHECK(s && (*s)[7] == 11 && (*s)[8] == c.owner && ops(outs(1 - c.t), webmods::kSend) == 0);
    clear();
    upload(c.t, 12, c.owner, *c.b, c.name);
    const Bytes* d = last_op(outs(c.t), bulk::kDone);
    CHECK(d && (*d)[9] == 0);
    const Bytes* r = last_op(outs(c.t), webmods::kReady);
    CHECK(r && (*r)[7] == 11 && (*r)[8] == c.owner && !memcmp(&(*r)[9], c.name, strlen(c.name)));
    CHECK(index_of(outs(c.t), bulk::kDone) < index_of(outs(c.t), webmods::kReady));   // DONE before READY
    CHECK(ops(outs(1 - c.t), webmods::kReady) == 0);
    CHECK(webmods::listed(c.t) == 1 && webmods::listed(1 - c.t) == (c.t ? 1 : 0));
  }
  CHECK(read_file("/.sidecar/www-mods/scope/index.html") == "<h1>scope</h1>");
  CHECK(read_file("/.sidecar/www-mods/scope/assets/app.js") == "console.log(1)");
  CHECK(read_file("/.sidecar/www-mods/keys/index.html") == "<h1>keys</h1>");
  CHECK(read_file("/.sidecar/www-mods/scope.bundle").rfind("scwb-meta 1 SCOPE ", 0) == 0);
  CHECK(read_file("/.sidecar/www-mods/index.txt").find("SCOPE ") != std::string::npos);
  webmods::View v;
  CHECK(webmods::list(0, 0, &v) && !strcmp(v.name, "SCOPE") && v.owner == 3 && v.bytes == scope.size());
  CHECK(webmods::list(1, 0, &v) && !strcmp(v.name, "KEYS"));
  char js[1024];
  CHECK(webmods::json(js, sizeof js) && strstr(js, "\"slot\":0,\"mods\":[{\"name\":\"SCOPE\",\"url\":\"/next/mods/scope/\"") &&
        strstr(js, "\"slot\":1,\"mods\":[{\"name\":\"KEYS\"") && strstr(js, "\"bundles\":2"));
  CHECK(webmods::json(js, 20) == 0);
  printf("test_webmods: both boxes shipped and listed\n");

  // ---- the /ws scope: the page's mod and box (/ws/mods/<name>[/<slot>])
  webmods::Scope sc;
  CHECK(webmods::scope_of("/ws/mods/scope", &sc) && sc.box == 0 && sc.owner == kv::owner_key(0, 3));
  CHECK(webmods::scope_allows(sc, 0, kv::owner_key(0, 3)));
  CHECK(!webmods::scope_allows(sc, 1, kv::owner_key(1, 3)));   // the other box's owner 3 is another owner
  CHECK(!webmods::scope_allows(sc, 0, kv::owner_key(0, 4)));   // another mod on the same box
  CHECK(webmods::scope_box(sc, 0) && !webmods::scope_box(sc, 1) && !webmods::scope_box(sc, -1));   // no Pi-wide topics
  CHECK(webmods::scope_of("/ws/mods/KEYS/1", &sc) && sc.box == 1 && sc.owner == kv::owner_key(1, 3));
  CHECK(!webmods::scope_of("/ws/mods/keys/0", &sc));   // not listed on slot 0
  CHECK(!webmods::scope_of("/ws/mods/none", &sc) && !webmods::scope_of("/ws", &sc) && !webmods::scope_of("/ws/mods/", &sc));
  CHECK(!webmods::scope_of("/ws/mods/keys/7", &sc) && !webmods::scope_of("/ws/mods/keys/1x", &sc) &&
        !webmods::scope_of("/ws/mods/keys/", &sc) && !webmods::scope_of("/ws/modsx/keys", &sc));
  webmods::Scope none{0, -1, ""};
  CHECK(!webmods::scope_box(none, 0) && !webmods::scope_allows(none, 0, -1));
  CHECK(webmods::json_box(1, js, sizeof js) && !strncmp(js, "{\"slot\":1,\"mods\":[{\"name\":\"KEYS\"", 30));
  CHECK(!webmods::json_box(2, js, sizeof js));

  // ---- a name clash: the A4 offers SCOPE with other bytes while the Rytm lists it -> 7D 12 on the A4's link
  const Bytes scope2 = make_bundle({{"index.html", "<h1>scope v2</h1>"}});
  clear();
  in(1, offer(13, 5, scope2, "SCOPE"));
  run(30);
  const Bytes* r = last_op(g_out1, webmods::kRefused);
  CHECK(r && (*r)[7] == 13 && (*r)[8] == 5 && (*r)[9] == webmods::kClash && ops(g_out0, webmods::kRefused) == 0);
  // the same bytes from the A4: listed for the A4 too, no transfer (both boxes run the mod); scope needs box= now
  clear();
  in(1, offer(14, 5, scope, "SCOPE"));
  run(30);
  CHECK(last_op(g_out1, webmods::kReady) && ops(g_out1, webmods::kSend) == 0 && webmods::listed(1) == 2);
  CHECK(!webmods::scope_of("/ws/mods/scope", &sc) && webmods::scope_of("/ws/mods/scope/1", &sc) &&
        sc.owner == kv::owner_key(1, 5));
  in(1, drop(5, "SCOPE"));   // off the A4's list; the files stay
  CHECK(webmods::listed(1) == 1 && exists("/.sidecar/www-mods/scope/index.html"));

  // ---- refusals: a bad name, over the cap, a size too small; a hash mismatch at the upload (DONE 10, no READY)
  clear();
  in(0, offer(15, 3, scope, "scope"));
  run(30);
  r = last_op(g_out0, webmods::kRefused);
  CHECK(r && (*r)[9] == webmods::kBad);
  webmods::set_cap(32, 0);   // scope2 is 40 bytes
  clear();
  in(0, offer(16, 3, scope2, "BIG"));
  run(30);
  r = last_op(g_out0, webmods::kRefused);
  CHECK(r && (*r)[7] == 16 && (*r)[9] == webmods::kFull);
  webmods::set_cap(0, 0);
  clear();
  in(0, offer(17, 3, scope, "TINY", 4));
  run(30);
  r = last_op(g_out0, webmods::kRefused);
  CHECK(r && (*r)[9] == webmods::kBad);
  clear();
  const Bytes other = make_bundle({{"index.html", "other"}});
  in(0, offer(18, 6, other, "OTHER"));
  run(30);
  CHECK(last_op(g_out0, webmods::kSend));
  Bytes forged = other;
  forged[forged.size() - 1] = 'X';
  clear();
  upload(0, 19, 6, forged, "OTHER", &forged);   // OPEN's hash matches the bytes; the OFFER's does not
  const Bytes* d = last_op(g_out0, bulk::kDone);
  CHECK(d && (*d)[9] == webmods::kHashBad && ops(g_out0, webmods::kReady) == 0 && !exists("/.sidecar/www-mods/other"));
  // a bad bundle under the right hash: DONE 5
  const Bytes broken = make_bundle({{"app.js", "no index"}});
  clear();
  in(0, offer(20, 6, broken, "BROKEN"));
  run(30);
  upload(0, 21, 6, broken, "BROKEN");
  d = last_op(g_out0, bulk::kDone);
  CHECK(d && (*d)[9] == webmods::kBad && ops(g_out0, webmods::kReady) == 0);
  // an upload nobody offered: DONE 6
  clear();
  upload(0, 22, 9, other, "NOBODY");
  d = last_op(g_out0, bulk::kDone);
  CHECK(d && (*d)[9] == webmods::kUnknown);
  printf("test_webmods: refusals ok\n");

  // ---- a new version under a known name replaces the old files
  const Bytes scope3 = make_bundle({{"index.html", "<h1>scope v3</h1>"}, {"v3.css", "b{}"}});
  clear();
  in(0, offer(23, 3, scope3, "SCOPE"));
  run(30);
  CHECK(last_op(g_out0, webmods::kSend));
  upload(0, 24, 3, scope3, "SCOPE");
  CHECK(last_op(g_out0, webmods::kReady));
  CHECK(read_file("/.sidecar/www-mods/scope/index.html") == "<h1>scope v3</h1>");
  CHECK(!exists("/.sidecar/www-mods/scope/assets/app.js") && exists("/.sidecar/www-mods/scope/v3.css"));

  // ---- a box's HELLO empties its own list only; the fast path lists again without a transfer
  in(1, kv_hello(0x202));
  run(30);
  CHECK(webmods::listed(1) == 0 && webmods::listed(0) == 1);
  clear();
  in(1, offer(25, 3, keys, "KEYS"));
  run(30);
  CHECK(last_op(g_out1, webmods::kReady) && ops(g_out1, webmods::kSend) == 0 && webmods::listed(1) == 1);
  // after a reboot (the card side forgotten): the index is read, and without it rebuilt from the folders
  webmods::card_reboot_for_test();
  CHECK(unlink((g_card + "/.sidecar/www-mods/index.txt").c_str()) == 0);
  clear();
  in(0, offer(26, 3, scope3, "SCOPE"));
  run(30);
  CHECK(last_op(g_out0, webmods::kReady) && ops(g_out0, webmods::kSend) == 0);
  CHECK(exists("/.sidecar/www-mods/index.txt"));
  printf("test_webmods: replace, HELLO per box, fast path, reboot ok\n");

  // ---- the card's cap: the oldest bundle no box lists goes first; listed ones stay
  in(1, kv_hello(0x202));   // KEYS no longer listed
  run(30);
  const uint64_t have = webmods::stats().card_bytes;
  webmods::set_cap(0, have + 60);
  const Bytes extra = make_bundle({{"index.html", std::string(60, 'e')}});
  clear();
  in(0, offer(27, 7, extra, "EXTRA"));
  run(30);
  upload(0, 28, 7, extra, "EXTRA");
  CHECK(last_op(g_out0, webmods::kReady));
  CHECK(!exists("/.sidecar/www-mods/keys/index.html") && exists("/.sidecar/www-mods/scope/index.html"));
  CHECK(webmods::stats().evicted >= 1);
  // nothing left to evict (both listed): over the cap is refused at the upload (DONE 3)
  webmods::set_cap(0, webmods::stats().card_bytes + 10);
  const Bytes more = make_bundle({{"index.html", std::string(80, 'm')}});
  clear();
  in(0, offer(29, 8, more, "MORE"));
  run(30);
  upload(0, 30, 8, more, "MORE");
  d = last_op(g_out0, bulk::kDone);
  CHECK(d && (*d)[9] == webmods::kFull && !exists("/.sidecar/www-mods/more"));
  webmods::set_cap(0, 0);

  // ---- BULK takes one transfer a Pi: the Rytm's upload refused busy (6F 3) while the A4's is under way keeps the OFFER
  // pending; the Rytm opens again once the A4's ends, and its bundle is stored
  const Bytes late = make_bundle({{"index.html", "late"}});
  const Bytes a4web = make_bundle({{"index.html", "a4 web"}});
  clear();
  in(1, offer(40, 6, a4web, "A4WEB"));
  run(30);
  CHECK(last_op(g_out1, webmods::kSend));
  {   // the A4 opens its upload and stops after the OPEN
    Bytes o = {0x51, 1, bulk::kOpen, 41, 6, bulk::kUp, (uint8_t)webmods::kBulkKind};
    p32(o, (uint32_t)a4web.size());
    name8(o, "A4WEB");
    Bytes h = sha37(a4web);
    o.insert(o.end(), h.begin(), h.end());
    in(1, o);
    run(30);
    CHECK(bulk::stats().on);
  }
  in(0, offer(42, 3, late, "LATE"));
  run(30);
  CHECK(last_op(g_out0, webmods::kSend));
  clear();
  upload(0, 43, 3, late, "LATE");
  const int ib = index_of(g_out0, bulk::kRefused);   // the OPEN's 6F 3 (the COMMIT after it: 6F 5, no transfer)
  const Bytes* busy = ib >= 0 ? &g_out0[(size_t)ib] : nullptr;
  CHECK(busy && (*busy)[9] == bulk::kFull && ops(g_out0, webmods::kReady) == 0);
  upload(1, 41, 6, a4web, "A4WEB");   // the A4 finishes its own
  CHECK(last_op(g_out1, webmods::kReady));
  clear();
  upload(0, 44, 3, late, "LATE");     // open again: the OFFER was still pending
  d = last_op(g_out0, bulk::kDone);
  CHECK(d && (*d)[9] == 0 && last_op(g_out0, webmods::kReady));
  CHECK(exists("/.sidecar/www-mods/late/index.html") && exists("/.sidecar/www-mods/a4web/index.html"));
  in(0, drop(3, "LATE"));
  in(1, drop(6, "A4WEB"));

  // ---- a box's HELLO empties its own list (the other box's stays)
  in(1, offer(31, 3, keys, "KEYS"));   // evicted above: uploaded again
  run(30);
  CHECK(last_op(g_out1, webmods::kSend));
  upload(1, 32, 3, keys, "KEYS");
  CHECK(webmods::listed(1) == 1);
  in(0, kv_hello(0x101));
  run(30);
  CHECK(webmods::listed(0) == 0 && webmods::listed(1) == 1);
  printf("test_webmods: card cap, per-box lists ok\n");
  printf("test_webmods: ALL OK\n");
  return 0;
}
