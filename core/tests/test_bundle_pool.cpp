// core/tests/test_bundle_pool.cpp - a project's pool samples in its bundle (core/bundle/service, S8n part 3), through
// kv::link as the Pi runs it, with a job buffer (8 MB) smaller than the pool (over 9 MB): the samples stream.
//   export: the pool list carried, two paths of the same content in one entry, a path outside /Samples by its hash,
//           a listed file gone from the card in "missing";
//   import: everything already there (reused; the list under the new ID, the pool switched to it finds every index),
//           then a changed and a removed file (one relocated under /Samples/Projects/<project>/, one written back);
//   refusals: one flipped byte in a sample (nothing written), CANCEL in the middle of a restore (what it wrote removed);
//   export ends: CANCEL while hashing / writing, HELLO, a file changed between hash and write (no bundle, no .tmp);
//   a pool row a bundle cannot carry left out; a project ID held only by a pool list not reused.
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "bulk/bulk.h"
#include "bundle/manifest.h"
#include "bundle/pack.h"
#include "bundle/service.h"
#include "bundle/zip.h"
#include "check.h"
#include "hooks.h"
#include "host/core_port.h"
#include "kv/kv.h"
#include "kv/link.h"
#include "platform.h"
#include "samples/samples.h"

using namespace core;
namespace svc = core::bundle::service;

namespace {
std::string g_card;
std::vector<std::vector<uint8_t>> g_out;
void capture(const uint8_t* d, int n) { g_out.emplace_back(d, d + n); }

std::vector<uint8_t> msg(uint8_t op, std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54, 0x51, 1, op};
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
void send(const std::vector<uint8_t>& m) { CHECK(kv::link::from_host(m.data(), (int)m.size())); }
void pump(int n = 64) {
  for (int i = 0; i < n; ++i) kv::link::host_step(32);
}
std::vector<std::vector<uint8_t>> take(uint8_t op) {
  std::vector<std::vector<uint8_t>> r;
  for (auto& m : g_out)
    if (m.size() > 7 && m[6] == op) r.push_back(m);
  g_out.clear();
  return r;
}
std::vector<std::vector<uint8_t>> peek(uint8_t op) {
  std::vector<std::vector<uint8_t>> r;
  for (auto& m : g_out)
    if (m.size() > 7 && m[6] == op) r.push_back(m);
  return r;
}
struct Done { int seq, code; uint32_t project, size; std::string text; };
Done done_of(const std::vector<uint8_t>& m) { return Done{m[7], m[9], g32(&m[10]), g32(&m[15]), std::string((const char*)&m[21], m[20])}; }
// pumps until the job's DONE (the samples go a 64 KB piece a card_poll)
Done wait_done() {
  for (int i = 0; i < 400; ++i) {
    pump();
    auto d = peek(svc::kDone);
    if (!d.empty()) {
      g_out.clear();
      return done_of(d.back());
    }
  }
  CHECK(!"no DONE");
  return Done{};
}

void hello(uint32_t project) {
  std::vector<uint8_t> b;
  p32(b, project);
  send(msg(kv::kOpHello, b));
  pump();
}
void write_record(int seq, int scope, const std::string& d) {
  std::vector<uint8_t> b = {(uint8_t)seq, (uint8_t)scope, (uint8_t)(d.size() >> 7), (uint8_t)(d.size() & 0x7F), 0, 0};
  uint8_t p[140];
  int n = kv::pack7((const uint8_t*)d.data(), (int)d.size(), p);
  b.insert(b.end(), p, p + n);
  send(msg(kv::kOpWrite, b));
  pump();
  CHECK(!take(kv::kOpWritten).empty());
}
std::vector<uint8_t> text_op(uint8_t op, int seq, int owner, const std::string& t) {
  std::vector<uint8_t> b = {(uint8_t)seq, (uint8_t)owner, (uint8_t)t.size()};
  b.insert(b.end(), t.begin(), t.end());
  return msg(op, b);
}
void upload(int owner, const std::string& d) {
  std::vector<uint8_t> b = {9, (uint8_t)owner, 0, 0};
  p32(b, (uint32_t)d.size());
  for (char c : std::string("PROJECT\0", 8)) b.push_back((uint8_t)c);
  send(msg(bulk::kOpen, b));
  pump();
  CHECK(take(bulk::kWant).size() == 1);
  for (uint32_t off = 0; off < d.size(); off += 112) {
    std::vector<uint8_t> c = {9, (uint8_t)owner};
    p32(c, off);
    uint8_t p[140];
    int n = kv::pack7((const uint8_t*)d.data() + off, (int)std::min<size_t>(112, d.size() - off), p);
    c.insert(c.end(), p, p + n);
    send(msg(bulk::kChunk, c));
    if (off % (112 * 16) == 0) pump(4);
  }
  send(msg(bulk::kCommit, {10, (uint8_t)owner}));
}
// a pool entry added through the link (3A SADD): its index
int sadd(int seq, const std::string& path) {
  std::vector<uint8_t> b = {(uint8_t)seq, 0x45};
  b.insert(b.end(), path.begin(), path.end());
  send(msg(samples::kAdd, b));
  pump(4);
  auto a = take(samples::kIndex);
  CHECK(a.size() == 1 && a[0][10] == samples::kOk);
  return a[0][9];
}

std::string slurp(const std::string& p) {
  FILE* f = fopen((g_card + p).c_str(), "rb");
  if (!f) return "";
  std::string s;
  char b[65536];
  for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
  fclose(f);
  return s;
}
void put(const std::string& p, const std::string& d) {
  system(("mkdir -p \"$(dirname '" + g_card + p + "')\"").c_str());
  FILE* f = fopen((g_card + p).c_str(), "wb");
  CHECK(f);
  fwrite(d.data(), 1, d.size(), f);
  fclose(f);
}
bool exists(const std::string& p) {
  struct stat st;
  return stat((g_card + p).c_str(), &st) == 0;
}
int count(const std::string& cmd_tail) {
  std::string cmd = "cd '" + g_card + "' && " + cmd_tail + " 2>/dev/null | wc -l";
  FILE* f = popen(cmd.c_str(), "r");
  int n = 0;
  if (fscanf(f, "%d", &n) != 1) n = -1;
  pclose(f);
  return n;
}
int files_now() { return count("find . -type f"); }
std::string noise(size_t n, uint32_t seed) {
  std::string s(n, '\0');
  for (size_t i = 0; i < n; ++i) seed = seed * 1664525u + 1013904223u, s[i] = (char)(seed >> 24);
  return s;
}
std::string list_of(uint32_t project) {
  char p[64];
  snprintf(p, sizeof p, "/.rytm/samples/%08x.lst", project);
  return slurp(p);
}
}  // namespace

int main() {
  char tmpl[] = "/tmp/core-bundle-pool-XXXXXX";
  CHECK(mkdtemp(tmpl));
  g_card = tmpl;
  host_set_card(tmpl);
  Fs fs;
  CHECK(fs.begin());
  hooks.to_rytm = capture;
  CHECK(kv::link::attach_generic());
  static uint8_t bulkbuf[1 << 20];
  static uint8_t job[8 << 20];   // smaller than the pool: the samples must stream
  static uint8_t arena[1 << 20];
  CHECK(bulk::begin(bulkbuf, sizeof bulkbuf));
  CHECK(svc::begin(job, sizeof job));
  CHECK(samples::begin(0, arena, sizeof arena));

  // ---- a project: one record, a pool of five (two paths with the same content, one outside /Samples, one that goes)
  const std::string kick = noise(5u << 20, 1), pad = noise(4u << 20, 2), loop = noise(70000, 3), gone = noise(900, 4);
  put("/Samples/Drums/kick.wav", kick);
  put("/Samples/Drums/kick copy.wav", kick);
  put("/Samples/Pads/pad.wav", pad);
  put("/Other/loop.wav", loop);
  put("/Samples/gone.wav", gone);
  hello(0x91);
  pump();
  write_record(1, 1, "kit record");
  samples::on_project(0, 0x91);   // (kv::link's NAME does this on the Pi)
  for (int i = 0; i < 4; ++i) samples::card_poll();
  const char* paths[5] = {"/Samples/Drums/kick.wav", "/Samples/Drums/kick copy.wav", "/Samples/Pads/pad.wav", "/Other/loop.wav",
                          "/Samples/gone.wav"};
  for (int i = 0; i < 5; ++i) CHECK(sadd(20 + i, paths[i]) == i);
  const std::string list0 = list_of(0x91);
  CHECK(list0 == "0 /Samples/Drums/kick.wav\n1 /Samples/Drums/kick copy.wav\n2 /Samples/Pads/pad.wav\n3 /Other/loop.wav\n4 /Samples/gone.wav\n");
  unlink((g_card + "/Samples/gone.wav").c_str());
  const std::string box = noise(3000, 9);

  // ---- EXPORT
  send(text_op(svc::kExport, 2, 3, "POOL SET"));
  pump();
  take(svc::kProgress);
  upload(3, box);
  Done r = wait_done();
  CHECK(r.code == 0 && r.text == "POOL SET.sidecar.zip");
  const std::string z = slurp("/Bundles/POOL SET.sidecar.zip");
  CHECK(z.size() == r.size && z.size() > sizeof job);   // a bundle past the job buffer
  CHECK(!exists("/Bundles/POOL SET.sidecar.zip.tmp"));
  using namespace core::bundle;
  Manifest m{};
  m.alloc(2000, 300, 200);
  {
    uint64_t moff;
    uint32_t msz;
    CHECK(sniff_zip((const uint8_t*)z.data(), (uint32_t)z.size(), &moff, &msz));
    char err[160];
    CHECK(read_manifest(z.data() + moff, msz, &m, err, sizeof err));
    CHECK(m.count(kKindSample) == 3 && m.count(kKindPool) == 1 && m.count(kKindStore) == 1);
    CHECK(m.nmissing == 1 && !strcmp(m.missing[0], "/Samples/gone.wav"));
    const int ek = m.find_entry("samples/Drums/kick.wav");
    CHECK(ek >= 0 && m.e[ek].npaths == 2 && m.e[ek].size == kick.size());
    CHECK(!strcmp(m.p[m.e[ek].first_path + 1].path, "/Samples/Drums/kick copy.wav"));
    int el = -1;
    for (int i = 0; i < m.ne; ++i)
      if (m.e[i].kind == kKindSample && !strncmp(m.e[i].name, "samples/_/", 10)) el = i;
    CHECK(el >= 0 && strstr(m.e[el].name, "-loop.wav") && !strcmp(m.p[m.e[el].first_path].path, "/Other/loop.wav"));
    const int ep = m.find_entry("pool/samples.lst");
    CHECK(ep >= 0 && !strcmp(m.e[ep].fmt, "samplepool") && m.e[ep].size == list0.size());
  }
  if (system("python3 -c 1 >/dev/null 2>&1") == 0)
    CHECK(system(("python3 -I -c \"import zipfile,sys\nz=zipfile.ZipFile(sys.argv[1])\nassert z.testzip() is None\n"
                  "assert z.read('samples/Pads/pad.wav')==open(sys.argv[2],'rb').read()\n"
                  "assert z.read('pool/samples.lst').decode().startswith('0 /Samples/Drums/kick.wav')\" '" +
                  g_card + "/Bundles/POOL SET.sidecar.zip' '" + g_card + "/Samples/Pads/pad.wav'").c_str()) == 0);

  // ---- IMPORT, everything already there: reused; the list under the new ID; the pool on that ID finds every index
  const int before = files_now();
  send(text_op(svc::kImport, 3, 3, "POOL SET.sidecar.zip"));
  r = wait_done();
  CHECK(r.code == 0 && r.project != 0x91 && r.text == "POOL SET");
  const uint32_t id1 = r.project;
  // new: the record, the list, the loop (outside /Samples: placed under /Samples/Projects/POOL SET/)
  CHECK(files_now() == before + 3);
  CHECK(slurp("/Samples/Projects/POOL SET/loop.wav") == loop);
  CHECK(list_of(id1) == "0 /Samples/Drums/kick.wav\n1 /Samples/Drums/kick copy.wav\n2 /Samples/Pads/pad.wav\n"
                        "3 /Samples/Projects/POOL SET/loop.wav\n4 /Samples/gone.wav\n");
  samples::on_project(0, id1);
  for (int i = 0; i < 4; ++i) samples::card_poll();
  CHECK(samples::stats(0).project == id1);
  CHECK(!strcmp(samples::path(0, 0), "/Samples/Drums/kick.wav") && !strcmp(samples::path(0, 2), "/Samples/Pads/pad.wav"));
  CHECK(!strcmp(samples::path(0, 3), "/Samples/Projects/POOL SET/loop.wav") && !strcmp(samples::path(0, 4), "/Samples/gone.wav"));
  samples::on_project(0, 0x91);
  for (int i = 0; i < 4; ++i) samples::card_poll();

  // ---- IMPORT after the card changed: kick.wav is another file now (relocated), pad.wav is gone (written back)
  put("/Samples/Drums/kick.wav", noise(5u << 20, 77));
  unlink((g_card + "/Samples/Pads/pad.wav").c_str());
  send(text_op(svc::kImport, 4, 3, "POOL SET.sidecar.zip"));
  r = wait_done();
  CHECK(r.code == 0 && r.project != id1 && r.project != 0x91);
  const uint32_t id2 = r.project;
  CHECK(slurp("/Samples/Projects/POOL SET/Drums/kick.wav") == kick && slurp("/Samples/Pads/pad.wav") == pad);
  CHECK(list_of(id2) == "0 /Samples/Projects/POOL SET/Drums/kick.wav\n1 /Samples/Drums/kick copy.wav\n2 /Samples/Pads/pad.wav\n"
                        "3 /Samples/Projects/POOL SET/loop.wav\n4 /Samples/gone.wav\n");
  CHECK(count("find . -name '*.tmp'") == 0);

  // ---- one flipped byte inside a sample entry: refused, nothing written
  unlink((g_card + "/Samples/Pads/pad.wav").c_str());
  {
    std::string bad = z;
    const int ep = m.find_entry("samples/Pads/pad.wav");
    // the entry's data: find it by content (its first 64 bytes are unique noise)
    const size_t at = bad.find(pad.substr(0, 64));
    CHECK(ep >= 0 && at != std::string::npos);
    bad[at + pad.size() / 2] ^= 0x01;
    put("/Bundles/BAD.sidecar.zip", bad);
  }
  const int files_bad = files_now();
  send(text_op(svc::kImport, 5, 3, "BAD.sidecar.zip"));
  r = wait_done();
  CHECK(r.code == svc::kDamaged && files_now() == files_bad && !exists("/Samples/Pads/pad.wav"));

  // ---- CANCEL in the middle of the restore: the samples it wrote and the one under way removed, no record, no list
  unlink((g_card + "/Samples/Projects/POOL SET/Drums/kick.wav").c_str());
  const int files_c = files_now();
  send(text_op(svc::kImport, 6, 3, "POOL SET.sidecar.zip"));
  bool restoring = false;
  for (int i = 0; i < 2000 && !restoring; ++i) {
    kv::link::host_step(32);
    restoring = svc::stats().phase == svc::kRestoring;
  }
  CHECK(restoring);
  for (int i = 0; i < 90; ++i) kv::link::host_step(32);   // the first sample written (80 pieces), the second under way
  CHECK(svc::stats().busy && svc::stats().phase == svc::kRestoring);
  CHECK(exists("/Samples/Projects/POOL SET/Drums/kick.wav") || exists("/Samples/Pads/pad.wav"));
  g_out.clear();
  send(msg(svc::kCancel, {7, 3}));
  pump();
  auto d = take(svc::kDone);
  CHECK(d.size() == 1 && done_of(d[0]).code == svc::kCancelled && !svc::stats().busy);
  CHECK(files_now() == files_c && count("find . -name '*.tmp'") == 0);
  CHECK(!exists("/Samples/Projects/POOL SET/Drums/kick.wav") && !exists("/Samples/Pads/pad.wav"));

  // ---- export: CANCEL while hashing, CANCEL and HELLO while writing, a file changed between its hash and its write:
  // each ends the job with no bundle and no .tmp left
  put("/Samples/Pads/pad.wav", pad);
  auto export_until = [&](int seq, int zero_progress) {   // the export started and stepped until its n-th PROGRESS 0
    g_out.clear();
    send(text_op(svc::kExport, seq, 3, "STOPPED"));
    pump(2);
    take(svc::kProgress);
    upload(3, box);
    int seen = 0;
    for (int i = 0; i < 5000 && seen < zero_progress; ++i) {
      kv::link::host_step(32);
      for (auto& m : take(svc::kProgress))
        if (g32(&m[10]) == 0) ++seen;
    }
    CHECK(seen == zero_progress && svc::stats().busy);
  };
  const int files_e = files_now();
  export_until(30, 1);   // hashing
  for (int i = 0; i < 20; ++i) kv::link::host_step(32);
  send(msg(svc::kCancel, {31, 3}));
  r = wait_done();
  CHECK(r.code == svc::kCancelled && files_now() == files_e);
  export_until(32, 2);   // writing
  for (int i = 0; i < 20; ++i) kv::link::host_step(32);
  CHECK(count("find . -name '*.tmp'") == 1);
  send(msg(svc::kCancel, {33, 3}));
  r = wait_done();
  CHECK(r.code == svc::kCancelled && files_now() == files_e && count("find . -name '*.tmp'") == 0);
  export_until(34, 2);
  for (int i = 0; i < 20; ++i) kv::link::host_step(32);
  g_out.clear();
  hello(0x91);
  CHECK(!svc::stats().busy && done_of(take(svc::kDone).at(0)).code == svc::kCancelled && files_now() == files_e);
  export_until(35, 2);
  put("/Samples/Pads/pad.wav", noise(pad.size(), 55));   // the same size, another content
  r = wait_done();
  CHECK(r.code == svc::kBad && files_now() == files_e && !exists("/Bundles/STOPPED.sidecar.zip"));
  put("/Samples/Pads/pad.wav", pad);

  // ---- a pool row a bundle cannot carry ("//") is left out, the export goes on
  {
    FILE* f = fopen((g_card + "/.rytm/samples/00000091.lst").c_str(), "ab");
    fputs("9 /Samples//odd.wav\n", f);
    fclose(f);
  }
  send(text_op(svc::kExport, 36, 3, "ODD"));
  pump(2);
  upload(3, box);
  r = wait_done();
  CHECK(r.code == 0 && r.text == "ODD.sidecar.zip");

  // ---- a project ID held only by a pool list (no records) is not reused by an import
  hello(0xaa);
  samples::on_project(0, 0xaa);
  for (int i = 0; i < 4; ++i) samples::card_poll();
  CHECK(sadd(40, "/Samples/Pads/pad.wav") == 0);
  CHECK(!list_of(0xaa).empty() && count("ls .rytm/store/000000aa") == 0);
  send(text_op(svc::kExport, 41, 3, "LIST ONLY"));
  pump(2);
  upload(3, box);
  r = wait_done();
  CHECK(r.code == 0 && r.project == 0xaa);
  send(text_op(svc::kImport, 42, 3, "LIST ONLY.sidecar.zip"));
  r = wait_done();
  CHECK(r.code == 0 && r.project != 0xaa && list_of(r.project) == "0 /Samples/Pads/pad.wav\n");
  CHECK(list_of(0xaa) == "0 /Samples/Pads/pad.wav\n");

  system(("rm -rf '" + g_card + "'").c_str());
  printf("test_bundle_pool: PASS\n");
  return 0;
}
