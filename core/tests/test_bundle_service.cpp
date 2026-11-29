// core/tests/test_bundle_service.cpp - the Pi's bundle service (core/bundle/service, port step S8n) through kv::link as
// the Pi runs it, on a card folder: a project's STORE records written, EXPORT -> the box project over BULK -> the bundle
// on the card (its manifest, entries and hashes read back; a second export takes " 2"); IMPORT -> checked, the STORE
// folder restored under a new ID (the old one holds records), the box stream back over BULK down; refusals (no project,
// busy, no such bundle, a bad name, one damaged byte with nothing written), CANCEL and HELLO ending a job.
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
#include "device/device.h"
#include "hooks.h"
#include "host/core_port.h"
#include "kv/kv.h"
#include "kv/link.h"
#include "lib/sha256.h"
#include "platform.h"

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
void pump() {
  for (int i = 0; i < 64; ++i) kv::link::host_step(32);
}
// the answers with this op since the last take
std::vector<std::vector<uint8_t>> take(uint8_t op) {
  std::vector<std::vector<uint8_t>> r;
  for (auto& m : g_out)
    if (m.size() > 7 && m[6] == op) r.push_back(m);
  g_out.clear();
  return r;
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
struct Done { int seq, code; uint32_t project, size; std::string text; };
Done done_of(const std::vector<uint8_t>& m) {
  Done d{m[7], m[9], g32(&m[10]), g32(&m[15]), std::string((const char*)&m[21], m[20])};
  return d;
}
// a box project over BULK: OPEN up kind 0, chunks, COMMIT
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
    if (off % (112 * 16) == 0) pump();
  }
  send(msg(bulk::kCommit, {10, (uint8_t)owner}));
}
std::string download(int owner, uint32_t size) {
  std::vector<uint8_t> b = {11, (uint8_t)owner, 1, 0, 0, 0, 0, 0, 0};
  for (char c : std::string("PROJECT\0", 8)) b.push_back((uint8_t)c);
  send(msg(bulk::kOpen, b));
  pump();
  auto w = take(bulk::kWant);
  CHECK(w.size() == 1 && g32(&w[0][14]) == size);
  std::string got;
  while (got.size() < size) {
    std::vector<uint8_t> c = {12, (uint8_t)owner};
    p32(c, (uint32_t)got.size());
    send(msg(bulk::kChunk, c));
    pump();
    auto d = take(bulk::kData);
    CHECK(d.size() == 1);
    uint8_t raw[120];
    int rn = kv::unpack7(&d[0][14], (int)d[0].size() - 15, raw);
    CHECK(rn > 0);
    got.append((const char*)raw, rn);
  }
  send(msg(bulk::kClose, {13, (uint8_t)owner}));
  pump();
  return got;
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
bool exists(const std::string& p) {
  struct stat st;
  return stat((g_card + p).c_str(), &st) == 0;
}
int count_dirs(const std::string& p) {
  std::string cmd = "ls -1 '" + g_card + p + "' 2>/dev/null | wc -l";
  FILE* f = popen(cmd.c_str(), "r");
  int n = 0;
  if (fscanf(f, "%d", &n) != 1) n = -1;
  pclose(f);
  return n;
}
}  // namespace

int main() {
  char tmpl[] = "/tmp/core-bundle-svc-XXXXXX";
  CHECK(mkdtemp(tmpl));
  g_card = tmpl;
  host_set_card(tmpl);
  Fs fs;
  CHECK(fs.begin());
  hooks.to_rytm = capture;
  CHECK(kv::link::attach_generic());
  static uint8_t bulkbuf[1 << 20];
  static uint8_t job[8 << 20];
  CHECK(bulk::begin(bulkbuf, sizeof bulkbuf));
  CHECK(svc::begin(job, sizeof job));

  // ---- no project open: EXPORT refused 7
  send(text_op(svc::kExport, 1, 3, "LIVE SET"));
  pump();
  auto d = take(svc::kDone);
  CHECK(d.size() == 1 && done_of(d[0]).code == svc::kNoProject);

  // ---- a project with two STORE records
  hello(0x82);
  write_record(1, 1, "kit record one");
  write_record(2, 3, std::string(90, 'p'));
  CHECK(count_dirs("/.rytm/store/00000082") == 2);
  std::string box(5000, '\0');
  for (size_t i = 0; i < box.size(); ++i) box[i] = (char)(i * 11 + (i >> 4));

  // ---- EXPORT: PROGRESS 1, the box project over BULK, then DONE 0 with the bundle's name
  send(text_op(svc::kExport, 2, 3, "LIVE SET"));
  pump();
  auto p = take(svc::kProgress);
  CHECK(p.size() == 1 && p[0][9] == svc::kWaitBox && p[0][7] == 2);
  upload(3, box);
  pump();
  auto all = g_out;
  CHECK(!take(bulk::kDone).empty());
  g_out = all;
  d = take(svc::kDone);
  CHECK(d.size() == 1);
  Done r = done_of(d[0]);
  CHECK(r.code == 0 && r.seq == 2 && r.project == 0x82 && r.text == "LIVE SET.sidecar.zip");
  std::string z = slurp("/Bundles/LIVE SET.sidecar.zip");
  CHECK(z.size() == r.size && z.size() > 5000);
  {   // read it back: the manifest, three entries, every hash
    using namespace core::bundle;
    uint64_t moff;
    uint32_t msz;
    CHECK(sniff_zip((const uint8_t*)z.data(), (uint32_t)z.size(), &moff, &msz));
    Manifest m{};
    m.alloc(64, 16, 4);
    char err[160];
    CHECK(read_manifest(z.data() + moff, msz, &m, err, sizeof err));
    CHECK(m.ne == 3 && !strcmp(m.project_id, "00000082") && !strcmp(m.project_name, "LIVE SET") && !strcmp(m.box_type, "rytm"));
    CHECK(!strcmp(m.box_uid, "00000000") && !strcmp(m.box_name, device::short_name(device::rytm())));   // no UID read yet
    CHECK(m.e[0].kind == kKindBox && m.e[0].size == 5000 && m.count(kKindStore) == 2);
    uint8_t h[32];
    lib::sha256(box.data(), box.size(), h);
    CHECK(!memcmp(h, m.e[0].sha, 32));
  }
  if (system("python3 -c 1 >/dev/null 2>&1") == 0)
    CHECK(system(("python3 -I -c \"import zipfile,sys\nz=zipfile.ZipFile(sys.argv[1])\nassert z.testzip() is None\n"
                  "assert len(z.namelist())==4\" '" + g_card + "/Bundles/LIVE SET.sidecar.zip'").c_str()) == 0);
  // a second export of the same name: " 2"; the box's UID and name.txt label now known: both in its manifest
  CHECK(device::held(0));
  device::g_links[0].uid = 0x3FA2C001;
  snprintf(device::g_links[0].label, sizeof device::g_links[0].label, "~T STUDIO");
  send(text_op(svc::kExport, 3, 3, "LIVE SET"));
  pump();
  take(svc::kProgress);
  upload(3, box);
  pump();
  d = take(svc::kDone);
  CHECK(d.size() == 1 && done_of(d[0]).code == 0 && done_of(d[0]).text == "LIVE SET 2.sidecar.zip");
  {
    using namespace core::bundle;
    std::string z2 = slurp("/Bundles/LIVE SET 2.sidecar.zip");
    uint64_t moff;
    uint32_t msz;
    CHECK(sniff_zip((const uint8_t*)z2.data(), (uint32_t)z2.size(), &moff, &msz));
    Manifest m{};
    m.alloc(64, 16, 4);
    char err[160];
    CHECK(read_manifest(z2.data() + moff, msz, &m, err, sizeof err));
    CHECK(!strcmp(m.box_type, "rytm") && !strcmp(m.box_uid, "3fa2c001") && !strcmp(m.box_name, "~T STUDIO"));
  }
  device::g_links[0].uid = 0, device::g_links[0].label[0] = 0;   // (the rest as before: the folders are the type's)

  // ---- busy, CANCEL, HELLO
  send(text_op(svc::kExport, 4, 3, "X"));
  pump();
  take(svc::kProgress);
  send(text_op(svc::kImport, 5, 3, "LIVE SET.sidecar.zip"));
  pump();
  d = take(svc::kDone);
  CHECK(d.size() == 1 && done_of(d[0]).code == svc::kBusy && done_of(d[0]).seq == 5);
  send(msg(svc::kCancel, {6, 3}));
  pump();
  d = take(svc::kDone);
  CHECK(d.size() == 1 && done_of(d[0]).code == svc::kCancelled && !svc::stats().busy);
  send(text_op(svc::kExport, 7, 3, "X"));
  pump();
  hello(0x82);   // the link's HELLO ends the job
  d = take(svc::kDone);
  CHECK(d.size() == 1 && done_of(d[0]).code == svc::kCancelled && !svc::stats().busy);

  // ---- IMPORT: checked, restored under a new ID (00000082 holds records), the box stream back
  const int dirs_before = count_dirs("/.rytm/store");
  send(text_op(svc::kImport, 8, 3, "LIVE SET.sidecar.zip"));
  pump();
  all = g_out;
  auto prog = take(svc::kProgress);
  CHECK(prog.size() >= 2 && prog[0][9] == svc::kChecking && prog.back()[9] == svc::kRestoring);
  g_out = all;
  d = take(svc::kDone);
  CHECK(d.size() == 1);
  r = done_of(d[0]);
  CHECK(r.code == 0 && r.project != 0x82 && r.project != 0 && r.size == 5000 && r.text == "LIVE SET");
  char nd[64];
  snprintf(nd, sizeof nd, "/.rytm/store/%08x", r.project);
  CHECK(count_dirs(nd) == 2 && count_dirs("/.rytm/store") == dirs_before + 1);
  CHECK(slurp(std::string(nd) + "/1-0001.bin") == slurp("/.rytm/store/00000082/1-0001.bin"));
  CHECK(download(3, 5000) == box);

  // ---- refusals: no such bundle, a bad name, one damaged byte (nothing written)
  send(text_op(svc::kImport, 10, 3, "NONE.sidecar.zip"));
  pump();
  CHECK(done_of(take(svc::kDone).at(0)).code == svc::kNotFound);
  send(text_op(svc::kImport, 11, 3, "../x.zip"));
  pump();
  CHECK(done_of(take(svc::kDone).at(0)).code == svc::kBad);
  {
    std::string bad = z;
    bad[bad.size() / 2] ^= 0x10;   // inside an entry's data
    FILE* f = fopen((g_card + "/Bundles/BAD.sidecar.zip").c_str(), "wb");
    fwrite(bad.data(), 1, bad.size(), f);
    fclose(f);
    const int before = count_dirs("/.rytm/store");
    send(text_op(svc::kImport, 12, 3, "BAD.sidecar.zip"));
    pump();
    CHECK(done_of(take(svc::kDone).at(0)).code == svc::kDamaged && count_dirs("/.rytm/store") == before);
  }
  // malformed ops dropped at the control core
  CHECK(svc::from_host(text_op(svc::kExport, 1, 1, std::string(17, 'A')).data(), 8 + 3 + 17) == -1);
  auto ctl = text_op(svc::kImport, 1, 1, "a\x01");
  CHECK(svc::from_host(ctl.data(), (int)ctl.size()) == -1);
  (void)prog;

  system(("rm -rf '" + g_card + "'").c_str());
  printf("test_bundle_service: PASS\n");
  return 0;
}
