// core/bundle/service.cpp - see service.h.
#include "service.h"

#include <string.h>

#include "../bulk/bulk.h"
#include "../code/code.h"
#include "../device/device.h"
#include "../fmt/fmt.h"
#include "../kv/kv.h"
#include "../kv/kv_card.h"
#include "../kv/link.h"
#include "../lib/sha256.h"
#include "../platform.h"
#include "pack.h"

namespace core {
namespace bundle {
namespace service {

namespace {
constexpr uint8_t kVer = 1;
constexpr int kEntries = kv::kMaxRecords + 64;   // the box stream, a project's records, samples
constexpr int kAnsMax = 160;
constexpr int kProjName = 16;   // a project name in EXPORT (core/kv link 04 NAME: 16)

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
  const T* front() {
    uint32_t r = __atomic_load_n(&rd, __ATOMIC_RELAXED), w = __atomic_load_n(&wr, __ATOMIC_ACQUIRE);
    return r == w ? nullptr : &buf[r % N];
  }
  void pop() { __atomic_store_n(&rd, __atomic_load_n(&rd, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE); }
  void clear() { __atomic_store_n(&rd, __atomic_load_n(&wr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE); }
  uint32_t used() { return __atomic_load_n(&wr, __ATOMIC_RELAXED) - __atomic_load_n(&rd, __ATOMIC_ACQUIRE); }
};
struct Answer { uint8_t n; uint8_t d[kAnsMax]; };
Ring<Answer, 16> s_ans;

enum JobKind : uint8_t { kNone = 0, kJobExport, kJobImport };
struct Job {
  uint8_t kind, seq, owner, phase;
  char name[kProjName + 1];   // export: the project's name
  char dest[kCardPath];          // export: the bundle being written
  uint32_t project;
  const uint8_t* out;
  uint32_t total, pos, told;
};
Job s_job;
// an import's box stream, served to BULK down "PROJECT" until the next job
const uint8_t* s_stream;
uint32_t s_stream_n;
int s_stream_owner = -1;

uint8_t* s_buf;
uint32_t s_cap;
Describe s_describe;
Manifest s_m;
ZEntry* s_z;
uint32_t* s_at;   // export: each manifest entry's bytes in s_buf
fmt::AtomicWriter s_w;
kv::CardBackend s_card;
Stats s_st;

void put32(uint8_t* b, uint32_t v) {
  b[0] = (uint8_t)(v >> 28 & 0x0F), b[1] = (uint8_t)(v >> 21 & 0x7F), b[2] = (uint8_t)(v >> 14 & 0x7F);
  b[3] = (uint8_t)(v >> 7 & 0x7F), b[4] = (uint8_t)(v & 0x7F);
}
void answer(const uint8_t* body, int n) {
  Answer a{};
  static const uint8_t hdr[] = {0xF0, 0x7D, 0x52, 0x54, 0x51, kVer};
  memcpy(a.d, hdr, 6);
  memcpy(a.d + 6, body, (size_t)n);
  a.d[6 + n] = 0xF7;
  a.n = (uint8_t)(7 + n);
  s_ans.push(a);
}
void progress(uint32_t done, uint32_t total) {
  if (s_ans.used() > 12) return;   // a PROGRESS is advice: the ring keeps room for DONE
  uint8_t b[14] = {kProgress, s_job.seq, s_job.owner, s_job.phase};
  put32(b + 4, done);
  put32(b + 9, total);
  answer(b, 14);
}
void done_msg(int seq, int owner, int code, uint32_t project, uint32_t size, const char* text) {
  uint8_t b[16 + 104] = {kDone, (uint8_t)seq, (uint8_t)owner, (uint8_t)code};
  put32(b + 4, project);
  put32(b + 9, size);
  int k = 0;
  for (; text && text[k] && k < 104; ++k) b[15 + k] = (uint8_t)(text[k] & 0x7F);
  b[14] = (uint8_t)k;
  answer(b, 15 + k);
}
void finish(int code, uint32_t project = 0, uint32_t size = 0, const char* text = nullptr) {
  done_msg(s_job.seq, s_job.owner, code, project, size, text);
  ++s_st.done;
  if (code == kCancelled) ++s_st.cancelled;
  else if (code) ++s_st.failed;
  s_st.last_code = code;
  s_job = Job{};
}
void say(const char* what, const char* detail) { log("bundle: %s%s%s", what, detail ? ": " : "", detail ? detail : ""); }

// a record file's name: "<scope>-<handle, 4 hex>.bin", scope 0..kScopes-1
bool record_name(const char* n) {
  if (!(n[0] >= '0' && n[0] < '0' + kv::kScopes) || n[1] != '-') return false;
  for (int i = 2; i < 6; ++i)
    if (!((n[i] >= '0' && n[i] <= '9') || (n[i] >= 'a' && n[i] <= 'f'))) return false;
  return !strcmp(n + 6, ".bin");
}
void store_dir(uint32_t project, char* out, int cap) { sniprintf(out, cap, "/.rytm/store/%08lx", (unsigned long)project); }
struct Names { char (*n)[16]; int count, cap; };
void add_name(const char* name, void* ctx) {
  Names* l = (Names*)ctx;
  if (record_name(name) && l->count < l->cap) sniprintf(l->n[l->count++], 16, "%s", name);
}
char s_names[kv::kMaxRecords][16];
int list_records(uint32_t project) {
  char dir[48];
  store_dir(project, dir, sizeof dir);
  Names l{s_names, 0, kv::kMaxRecords};
  if (!s_card.list(dir, add_name, &l)) return 0;
  return l.count;
}

void describe_default(Manifest* m) {
  const device::Profile& p = device::active();
  const char* t = p.state_dir ? p.state_dir + 2 : "rytm";   // "/.a4" -> "a4"
  sniprintf(m->box_type, sizeof m->box_type, "%s", t);
  sniprintf(m->box_uid, sizeof m->box_uid, "00000000");
  sniprintf(m->box_name, sizeof m->box_name, "%s", device::short_name(p));
  sniprintf(m->clock, sizeof m->clock, "none");
}

// ---- export
bool data_fn(void*, int entry, uint32_t off, uint8_t* buf, uint32_t n) {
  if (entry == 0) return false;   // the manifest: in s_at[-1] (below)
  memcpy(buf, s_buf + s_at[entry - 1] + off, n);
  return true;
}
uint32_t s_mtext_at, s_mtext_n;
bool data_all(void* ctx, int entry, uint32_t off, uint8_t* buf, uint32_t n) {
  if (entry == 0) return memcpy(buf, s_buf + s_mtext_at + off, n), true;
  return data_fn(ctx, entry, off, buf, n);
}
void clean_name(const char* in, char* out, int cap) {   // a project name as a card file name
  int k = 0;
  for (; in[k] && k < cap - 1; ++k) {
    const char c = in[k];
    out[k] = (c < 0x20 || c > 0x7E || strchr("/\\:*?\"<>|", c)) ? '_' : c;
  }
  out[k] = 0;
  while (k && (out[k - 1] == ' ' || out[k - 1] == '.')) out[--k] = 0;
  if (!k) sniprintf(out, cap, "PROJECT");
}

int pack(const uint8_t* d, uint32_t n) {
  const uint32_t project = kv::link::store_stats().project;
  if (!project) return kNoProject;
  if (n > s_cap / 2) return kFull;
  s_m.clear();
  (s_describe ? s_describe : describe_default)(&s_m);
  sniprintf(s_m.project_id, sizeof s_m.project_id, "%08lx", (unsigned long)project);
  sniprintf(s_m.project_name, sizeof s_m.project_name, "%s", s_job.name);
  uint32_t at = 0;
  memmove(s_buf, d, n);   // (d is the bulk buffer: never s_buf)
  int e = s_m.add_entry("box/project.bin", kKindBox);
  s_m.e[e].size = n, s_m.e[e].crc = lib::crc32(0, s_buf, n);
  lib::sha256(s_buf, n, s_m.e[e].sha);
  s_at[e] = 0;
  at = n;
  const int nrec = list_records(project);
  char path[96], ename[kNameMax + 1];
  for (int i = 0; i < nrec; ++i) {
    if (at + kv::kMaxRecord > s_cap) return kFull;
    sniprintf(path, sizeof path, "/.rytm/store/%08lx/%s", (unsigned long)project, s_names[i]);
    const int got = s_card.read(path, s_buf + at, kv::kMaxRecord);
    if (got < 0) { say("a record not read", path); continue; }
    if (!store_entry_name(s_names[i], ename, sizeof ename) || (e = s_m.add_entry(ename, kKindStore)) < 0) return kBad;
    s_m.e[e].size = (uint32_t)got, s_m.e[e].crc = lib::crc32(0, s_buf + at, (size_t)got);
    lib::sha256(s_buf + at, (size_t)got, s_m.e[e].sha);
    sniprintf(s_m.e[e].fmt, sizeof s_m.e[e].fmt, "store");
    s_m.e[e].fmt_ver = 1;
    s_at[e] = at;
    at += (uint32_t)got;
  }
  for (int i = 0; i < code::loaded(); ++i) {   // the blobs this Pi has loaded, by hash (the import asks for any it lacks)
    code::BlobView v;
    if (code::blob(i, &v) && v.name && v.hash) s_m.add_need(kNeedCode, v.name, v.hash);
  }
  JOut o;
  const uint32_t room = s_cap - at < kManifestMax ? s_cap - at : kManifestMax;
  o.begin((char*)s_buf + at, room);
  if (!write_manifest(s_m, o)) return o.over ? kFull : kBad;
  s_mtext_at = at, s_mtext_n = o.n;
  at += o.n;
  Layout L;
  if (!plan(s_m, o.n, lib::crc32(0, s_buf + s_mtext_at, o.n), 0, s_z, kEntries, &L)) return kFull;
  at = (at + 63) & ~63u;
  if (L.total > s_cap - at) return kFull;
  if (!render(s_z, L, 0, s_buf + at, (uint32_t)L.total, data_all, nullptr)) return kBad;
  // the bundle's name: /Bundles/<name>.sidecar.zip, " 2", " 3" ... when taken
  char base[kProjName + 1];
  clean_name(s_job.name, base, sizeof base);
  Fs fs;
  fs.mkdir(kDir);
  for (int k = 1; k < 100; ++k) {
    if (k == 1) sniprintf(s_job.dest, sizeof s_job.dest, "%s/%s.sidecar.zip", kDir, base);
    else sniprintf(s_job.dest, sizeof s_job.dest, "%s/%s %d.sidecar.zip", kDir, base, k);
    if (!fs.exists(s_job.dest)) break;
    if (k == 99) return kFull;
  }
  s_job.project = project;
  s_job.out = s_buf + at, s_job.total = (uint32_t)L.total;
  s_job.phase = kPacking;
  s_w.begin(s_job.dest, s_job.out, s_job.total);
  progress(0, s_job.total);
  return kOk;
}

// bulk kind 0, up: the box project for the export waiting on it
int box_committed(int owner, const char*, const uint8_t* d, uint32_t n) {
  if (s_job.kind != kJobExport || s_job.phase != kWaitBox || owner != s_job.owner) return kBad;
  const int c = pack(d, n);
  if (c != kOk) finish(c);
  return kOk;   // the bulk transfer itself went through; the job's outcome is 7A's
}
// bulk kind 0, down: an import's box stream
bool box_source(int owner, const char* name, const uint8_t** d, uint32_t* n) {
  if (strcmp(name, "PROJECT") || !s_stream || owner != s_stream_owner) return false;
  *d = s_stream, *n = s_stream_n;
  return true;
}

// ---- import
int import(const char* file, uint32_t* project, uint32_t* stream_n, char* pname) {
  if (!name_ok(file) || strchr(file, '/')) return kBad;
  char path[kCardPath + 16];
  sniprintf(path, sizeof path, "%s/%s", kDir, file);
  s_job.phase = kChecking;
  progress(0, 1);
  Fs fs;
  if (!fs.exists(path)) return kNotFound;
  const int got = s_card.read(path, s_buf, s_cap);
  if (got < 0) return kFull;
  const uint8_t* zb = s_buf;
  const uint64_t zn = (uint64_t)got;
  uint64_t moff;
  uint32_t msz;
  char err[160];
  if (!sniff_zip(zb, (uint32_t)(zn < 8192 + kManifestMax ? zn : 8192 + kManifestMax), &moff, &msz) || moff + msz > zn)
    return kDamaged;
  fmt::Info info;
  const fmt::Status st = fmt::load(*fmt::find("bundle"), fmt::Bytes{zb + moff, msz}, nullptr, &info);
  if (st == fmt::kNewer || (st == fmt::kUnreadable && info.version)) return kFormat;
  if (!read_manifest((const char*)zb + moff, msz, &s_m, err, sizeof err)) { say("refused", err); return kDamaged; }
  ZRead r;
  if (zn < kEocdTail || !eocd(zb + zn - kEocdTail, kEocdTail, zn, &r, err, sizeof err)) return kDamaged;
  if (r.n > kEntries || r.cd_off + r.cd_size > zn || !central(zb + r.cd_off, r, s_z, kEntries, err, sizeof err)) return kDamaged;
  for (int i = 0; i < r.n; ++i) {
    const uint64_t next = i + 1 < r.n ? s_z[i + 1].local : r.cd_off;
    const uint64_t avail = zn - s_z[i].local;
    if (!local(zb + s_z[i].local, (uint32_t)(avail < kLocalMax ? avail : kLocalMax), &s_z[i], next, err, sizeof err)) return kDamaged;
  }
  if (s_z[0].data != moff || s_z[0].crc != lib::crc32(0, zb + moff, msz)) return kDamaged;
  if (!check(&s_m, s_z, r.n, err, sizeof err)) { say("refused", err); return kDamaged; }
  int box = -1;
  for (int i = 0; i < s_m.ne; ++i) {
    EntryHash h;
    h.begin();
    h.update(zb + s_z[i + 1].data, s_m.e[i].size);
    if (!h.match(s_m.e[i], err, sizeof err)) { say("refused", err); return kDamaged; }
    if (s_m.e[i].kind == kKindBox) {
      if (box >= 0) return kBad;   // one box stream a bundle
      box = i;
    }
    if (i % 64 == 0) progress((uint32_t)i, (uint32_t)s_m.ne);
  }
  if (box < 0) return kBad;
  // restoring: the STORE folder under its own ID, or a new one when that folder holds records
  s_job.phase = kRestoring;
  progress(0, (uint32_t)s_m.ne);
  uint32_t id = 0;
  for (int k = 0; k < 8; ++k) id = id << 4 | (uint32_t)(s_m.project_id[k] <= '9' ? s_m.project_id[k] - '0' : s_m.project_id[k] - 'a' + 10);
  for (int tries = 0; list_records(id) > 0 || !id; ++tries) {
    if (tries > 64) return kFull;
    id = (id ^ (now_us() * 2654435761u)) * 2246822519u + (uint32_t)tries;
  }
  char dst[kCardPath + 32];
  int samples_kept = 0;
  for (int i = 0; i < s_m.ne; ++i) {
    const MEntry& e = s_m.e[i];
    const uint8_t* d = zb + s_z[i + 1].data;
    if (e.kind == kKindStore) {
      const char* f = e.name + 6;   // after "store/"
      if (!record_name(f)) return kBad;
      sniprintf(dst, sizeof dst, "/.rytm/store/%08lx/%s", (unsigned long)id, f);
      if (!s_card.write_atomic(dst, d, e.size)) return kFull;
    } else if (e.kind == kKindSample) {
      if (e.npaths) sniprintf(dst, sizeof dst, "%s", s_m.p[e.first_path].path);
      else sniprintf(dst, sizeof dst, "/Samples/%s", e.name + 8);   // after "samples/"
      if (fs.exists(dst)) { ++samples_kept; continue; }   // one already there stays (the pool's step decides more)
      if (!s_card.write_atomic(dst, d, e.size)) return kFull;
    }
  }
  if (samples_kept) log("bundle: %d samples already on the card kept", samples_kept);
  for (int i = 0; i < s_m.nneeds; ++i) {
    char h[65];
    hex(s_m.needs[i].sha, 32, h);
    log("bundle: needs %s %s (%.12s)", need_name(s_m.needs[i].kind), s_m.needs[i].name, h);
  }
  s_stream = zb + s_z[box + 1].data, s_stream_n = s_m.e[box].size, s_stream_owner = s_job.owner;
  *project = id, *stream_n = s_stream_n;
  sniprintf(pname, 24, "%s", s_m.project_name);
  return kOk;
}
}  // namespace

bool begin(uint8_t* job, uint32_t bytes, Describe d) {
  s_buf = job, s_cap = job ? bytes : 0, s_describe = d;
  if (!s_z) s_z = new ZEntry[kEntries];
  if (!s_at) s_at = new uint32_t[kEntries];
  s_m.alloc(kEntries, 256, 16);
  bulk::set_kind(0, bulk::Kind{kBoxMax, box_committed, box_source});
  return job && bytes;
}

bool is_bundle_op(uint8_t op) { return op == kExport || op == kImport || op == kCancel; }

int from_host(const uint8_t* m, int n) {
  if (n < 8 || m[0] != 0xF0 || m[4] != 0x51 || m[n - 1] != 0xF7 || !is_bundle_op(m[6])) { ++s_st.ops_bad; return -1; }
  const uint8_t* b = m + 7;
  const int bn = n - 8;
  for (int i = 0; i < bn; ++i)
    if (b[i] & 0x80) { ++s_st.ops_bad; return -1; }
  if (m[5] != kVer) { ++s_st.ops_bad; return 0; }
  bool ok = false;
  if (m[6] == kCancel) ok = bn == 2;
  else if (bn >= 4) {
    const int len = b[2], max = m[6] == kExport ? kProjName : 100;
    ok = len >= 1 && len <= max && bn == 3 + len;
    for (int i = 0; ok && i < len; ++i) ok = b[3 + i] >= 0x20 && b[3 + i] <= 0x7E;
  }
  if (!ok) { ++s_st.ops_bad; return -1; }
  return 1;
}

int take_answer(uint8_t* out, int cap) {
  const Answer* a = s_ans.front();
  if (!a || a->n > cap) return 0;
  const int n = a->n;
  memcpy(out, a->d, (size_t)n);
  s_ans.pop();
  return n;
}

void card_op(const uint8_t* m, int n) {
  const uint8_t* b = m + 7;
  const int seq = b[0], owner = b[1];
  if (m[6] == kCancel) {
    if (s_job.kind == kNone || owner != s_job.owner) return;
    if (s_job.phase == kPacking) {
      s_w.cancel();
      Fs fs;
      fs.remove(s_job.dest);
    }
    s_job.seq = (uint8_t)seq;
    finish(kCancelled);
    return;
  }
  if (!s_buf) return done_msg(seq, owner, kFull, 0, 0, nullptr);
  if (s_job.kind != kNone) return done_msg(seq, owner, kBusy, 0, 0, nullptr);
  char text[104];
  const int len = b[2];
  memcpy(text, b + 3, (size_t)len);
  text[len] = 0;
  s_stream = nullptr, s_stream_n = 0, s_stream_owner = -1;   // a new job: the last import's stream goes
  s_job = Job{};
  s_job.seq = (uint8_t)seq, s_job.owner = (uint8_t)owner;
  if (m[6] == kExport) {
    ++s_st.exports;
    const uint32_t project = kv::link::store_stats().project;
    s_job.kind = kJobExport;
    if (!project) return finish(kNoProject);
    sniprintf(s_job.name, sizeof s_job.name, "%s", text);
    s_job.phase = kWaitBox;
    progress(0, 0);
    return;
  }
  ++s_st.imports;
  s_job.kind = kJobImport;
  uint32_t project = 0, sn = 0;
  char pname[24] = "";
  const int c = import(text, &project, &sn, pname);
  if (c == kOk) sniprintf(s_st.last, sizeof s_st.last, "%s", text);
  else s_stream = nullptr, s_stream_n = 0, s_stream_owner = -1;
  finish(c, project, sn, c == kOk ? pname : nullptr);
}

void card_poll() {
  if (s_job.kind != kJobExport || s_job.phase != kPacking) return;
  if (s_w.step()) {   // a piece of at most kPiece bytes written (or read back): told every 256 KB
    s_job.pos = s_job.pos + fmt::AtomicWriter::kPiece < s_job.total ? s_job.pos + fmt::AtomicWriter::kPiece : s_job.total;
    if (s_job.pos - s_job.told >= (256u << 10)) s_job.told = s_job.pos, progress(s_job.pos, s_job.total);
    return;
  }
  if (!s_w.ok()) { say("not written", s_job.dest); return finish(kFull); }
  const char* f = strrchr(s_job.dest, '/');
  sniprintf(s_st.last, sizeof s_st.last, "%s", f ? f + 1 : s_job.dest);
  finish(kOk, s_job.project, s_job.total, s_st.last);
}

void card_hello() {
  if (s_job.kind == kNone) return;
  if (s_job.phase == kPacking) {
    s_w.cancel();
    Fs fs;
    fs.remove(s_job.dest);
  }
  finish(kCancelled);
  s_stream = nullptr, s_stream_n = 0, s_stream_owner = -1;
}

Stats stats() {
  Stats s = s_st;
  s.busy = s_job.kind != kNone, s.phase = s_job.phase;
  return s;
}
void reset_for_tests() {
  s_job = Job{};
  s_stream = nullptr, s_stream_n = 0, s_stream_owner = -1;
  s_ans.clear();
  s_st = Stats{};
}

}  // namespace service
}  // namespace bundle
}  // namespace core
