// core/bundle/service.cpp - see service.h.
#include "service.h"

#include <string.h>
#include <strings.h>

#include "../bulk/bulk.h"
#include "../code/code.h"
#include "../device/device.h"
#include "../fmt/fmt.h"
#include "../kv/kv.h"
#include "../kv/kv_card.h"
#include "../kv/link.h"
#include "../lib/sha256.h"
#include "../platform.h"
#include "../samples/samples.h"
#include "pack.h"

namespace core {
namespace bundle {
namespace service {

namespace {
constexpr uint8_t kVer = 1;
constexpr int kPool = samples::kEntries;                    // a pool's rows (128)
constexpr int kEntries = kv::kMaxRecords + kPool + 64;      // the box stream, the records, the pool list, samples
constexpr int kPaths = kPool * 2;
constexpr int kAnsMax = 160;
constexpr int kProjName = 16;   // a project name in EXPORT (core/kv link 04 NAME: 16)
constexpr uint32_t kPiece = 65536;   // a card_poll's read or write of a sample / the bundle
constexpr uint32_t kScratch = kPiece > 30 + kNameMax + kAlign + 16 ? kPiece : 30 + kNameMax + kAlign + 16;
constexpr uint32_t kListMax = kPool * (samples::kPathMax + 6);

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
struct Answer { uint8_t n, box; uint8_t d[kAnsMax]; };
Ring<Answer, 16> s_ans;

enum JobKind : uint8_t { kNone = 0, kJobExport, kJobImport };
// the steps inside a phase (card_poll runs one piece of the step in hand)
enum Step : uint8_t { kIdle = 0, kHash, kWrite, kVerify, kPlan, kCopy };
struct Job {
  uint8_t kind, seq, owner, phase, step, box;
  char name[kProjName + 1];   // export: the project's name
  char dest[kCardPath];       // export: the bundle being written; import: the bundle read
  uint32_t project;
  uint64_t total, pos, told;  // the phase's bytes (progress)
  int cur;                    // the row / entry / chosen file in hand
  uint32_t off;               // its bytes done
  int cand;                   // import plan: the candidate path in hand
  bool open;                  // f is open for cur
};
Job s_job;
File s_f;    // the sample (export) or the existing card file being compared (import)
File s_zf;   // the bundle: written (export) or read (import)
File s_of;   // import: the sample being restored
EntryHash s_h;
// an import's box stream, served to BULK down "PROJECT" until the next job
const uint8_t* s_stream;
uint32_t s_stream_n;
int s_stream_owner = -1;

uint8_t* s_buf;
uint32_t s_cap;
uint32_t s_ram;    // s_buf bytes the job's in-RAM entries use; the scratch piece follows (64-aligned)
Describe s_describe;
Manifest s_m;
ZEntry* s_z;
uint32_t* s_at;    // each manifest entry's bytes in s_buf (box, store, pool); kNoRam for a sample (a card file)
constexpr uint32_t kNoRam = 0xFFFFFFFFu;
Layout s_L;
kv::CardBackend s_card;
Stats s_st;

// export: the pool's rows and the files they name
struct PRow {
  uint8_t index;
  char path[samples::kPathMax + 1];
  bool there;             // the file was read whole
  uint32_t size, crc;
  uint8_t sha[32];
  int entry;              // its manifest entry (rows with the same content share one)
};
PRow* s_rows;
int s_nrows;
int* s_src;               // export: each sample entry's row to read from; import: unused
uint32_t s_list_at, s_list_n;   // the pool list's bytes in s_buf (export: the card's file; import: the bundle's)

// import: where each manifest path goes
struct Chosen {
  char dest[kCardPath];
  int entry;
  bool write;   // false: the same content already there (reused)
  bool made;    // written by this job (removed again on a cancel)
};
Chosen* s_ch;     // one per manifest path (s_m.p)
uint32_t s_newid;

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
  a.box = (uint8_t)kv::owner_box(a.d[8]);   // every answer: <op> <seq> <owner key>; the wire gets the box's own byte (S8)
  a.d[8] &= 0x7F;
  s_ans.push(a);
}
uint32_t clamp32(uint64_t v) { return v > 0x7FFFFFFFull ? 0x7FFFFFFFu : (uint32_t)v; }
void progress(uint64_t done, uint64_t total) {
  if (s_ans.used() > 12) return;   // a PROGRESS is advice: the ring keeps room for DONE
  uint8_t b[14] = {kProgress, s_job.seq, s_job.owner, s_job.phase};
  put32(b + 4, clamp32(done));
  put32(b + 9, clamp32(total));
  answer(b, 14);
}
void tell(uint64_t step_bytes) {   // the phase's bytes moved on: told every 256 KB
  s_job.pos += step_bytes;
  if (s_job.pos - s_job.told >= (256u << 10)) s_job.told = s_job.pos, progress(s_job.pos, s_job.total);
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
bool path_ok(const char* p) { return p[0] == '/' && strlen(p) < (size_t)kCardPath && name_ok(p + 1); }   // manifest.cpp's
void say(const char* what, const char* detail) { log("bundle: %s%s%s", what, detail ? ": " : "", detail ? detail : ""); }

// a half-done job's card files go: the export's .tmp, the import's restored samples and the one being written
void undo() {
  Fs fs;
  char p[kCardPath + 8];
  if (s_job.kind == kJobExport) {
    if (s_zf.isOpen()) s_zf.close();
    if (s_job.dest[0]) {
      sniprintf(p, sizeof p, "%s.tmp", s_job.dest);
      if (fs.exists(p)) fs.remove(p);
    }
  } else if (s_job.kind == kJobImport && s_ch && s_job.phase == kRestoring) {   // (s_ch is the plan's from kPlan on)
    if (s_of.isOpen()) {
      s_of.close();
      if (s_job.step == kCopy && s_job.cur >= 0 && s_job.cur < s_m.np) {
        sniprintf(p, sizeof p, "%s.tmp", s_ch[s_job.cur].dest);
        fs.remove(p);
      }
    }
    for (int i = 0; i < s_m.np; ++i)
      if (s_ch[i].made) fs.remove(s_ch[i].dest), s_ch[i].made = false;
  }
  if (s_f.isOpen()) s_f.close();
  if (s_zf.isOpen()) s_zf.close();
}
void finish(int code, uint32_t project = 0, uint32_t size = 0, const char* text = nullptr) {
  if (code != kOk) undo();
  if (s_f.isOpen()) s_f.close();
  if (s_zf.isOpen()) s_zf.close();
  if (s_of.isOpen()) s_of.close();
  done_msg(s_job.seq, s_job.owner, code, project, size, text);
  ++s_st.done;
  if (code == kCancelled) ++s_st.cancelled;
  else if (code) ++s_st.failed;
  s_st.last_code = code;
  s_job = Job{};
}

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
// the box's pool list file for project (its folder's: CardScope)
bool list_exists(int box, uint32_t project) {
  char p[96];
  if (!samples::list_file(box, project, p, sizeof p)) return false;
  device::CardScope cs(box);
  Fs fs;
  return fs.exists(p);
}

// The box the job is for: the holder of its link slot (s_job.box), its DeviceUID and its name (the folder's name.txt,
// Link::label; else the type's short name). A slot nobody holds (the box left during the job): core/device's active
// profile, UID 00000000 (unknown) as before. Read on the card core: the link's fields are the control core's, each
// loaded once (a label renamed in the same moment may come out cut, never past its NUL).
void describe_default(Manifest* m) {
  const int s = s_job.box < device::kLinks ? s_job.box : 0;
  const device::Link& l = device::g_links[s];
  const device::Profile* held = __atomic_load_n(&l.held, __ATOMIC_ACQUIRE);
  const device::Profile& p = held ? *held : device::active();
  const char* t = device::type_word(&p);   // "/.a4" -> "a4", "/.dt" -> "dt"
  sniprintf(m->box_type, sizeof m->box_type, "%s", t);
  const uint32_t uid = held ? __atomic_load_n(&l.uid, __ATOMIC_RELAXED) : 0;
  device::uid_text(uid, m->box_uid);
  char label[sizeof l.label];
  memcpy(label, l.label, sizeof label);
  label[sizeof label - 1] = 0;
  sniprintf(m->box_name, sizeof m->box_name, "%s", held && label[0] ? label : device::short_name(p));
  sniprintf(m->clock, sizeof m->clock, "none");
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
uint8_t* scratch() { return s_buf + s_ram; }
// the card folders above path, made where missing
bool parents(const char* path) {
  char d[kCardPath + 8];
  sniprintf(d, sizeof d, "%s", path);
  Fs fs;
  for (char* c = d + 1; *c; ++c)
    if (*c == '/') {
      *c = 0;
      const bool ok = fs.exists(d) || fs.mkdir(d);
      *c = '/';
      if (!ok) return false;
    }
  return true;
}

// ---- export
// entry 0 is manifest.json (in s_buf); a RAM entry from s_buf; a sample read from its card file, its hashes checked
// again as it goes (a file changed since it was hashed fails the export)
int s_rd_entry = -1;
bool s_changed;
bool data_out(void*, int entry, uint32_t off, uint8_t* buf, uint32_t n) {
  if (entry == 0) return memcpy(buf, s_buf + s_list_at + s_list_n + off, n), true;   // (the manifest text: see build)
  const int e = entry - 1;
  if (s_at[e] != kNoRam) return memcpy(buf, s_buf + s_at[e] + off, n), true;
  if (s_rd_entry != e) {
    if (s_f.isOpen()) s_f.close();
    s_rd_entry = -1;
    if (!s_f.open(s_rows[s_src[e]].path, kRead)) return false;
    s_rd_entry = e;
    s_h.begin();
  }
  if (off != s_h.n || !s_f.seekSet(off) || s_f.read(buf, n) != (int)n) return false;
  s_h.update(buf, n);
  if (s_h.n == s_m.e[e].size) {
    char err[96];
    if (!s_h.match(s_m.e[e], err, sizeof err)) { s_changed = true; say("changed during export", s_rows[s_src[e]].path); return false; }
    s_f.close(), s_rd_entry = -1;
  }
  return true;
}

// the box project, the records and the pool list into s_buf; the pool's files listed for hashing
int collect(const uint8_t* d, uint32_t n) {
  const uint32_t project = kv::link::store_stats(s_job.box).project;   // the box's own store (S8a)
  if (!project) return kNoProject;
  if (n > kBoxMax || n + kScratch > s_cap) return kFull;
  s_m.clear();
  (s_describe ? s_describe : describe_default)(&s_m);
  sniprintf(s_m.project_id, sizeof s_m.project_id, "%08lx", (unsigned long)project);
  sniprintf(s_m.project_name, sizeof s_m.project_name, "%s", s_job.name);
  s_job.project = project;
  memmove(s_buf, d, n);   // (d is the bulk buffer: never s_buf)
  int e = s_m.add_entry("box/project.bin", kKindBox);
  s_m.e[e].size = n, s_m.e[e].crc = lib::crc32(0, s_buf, n);
  lib::sha256(s_buf, n, s_m.e[e].sha);
  s_at[e] = 0;
  uint32_t at = n;
  const int nrec = list_records(project);
  char path[96], ename[kNameMax + 1];
  for (int i = 0; i < nrec; ++i) {
    if (at + kv::kMaxRecord + kScratch > s_cap) return kFull;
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
  // the pool list as the card keeps it (written on every add and drop, on this core): carried as it is
  s_nrows = 0, s_list_at = at, s_list_n = 0;
  char lp[96];
  if (samples::list_file(s_job.box, project, lp, sizeof lp)) {
    if (at + kListMax + kScratch > s_cap) return kFull;
    device::CardScope cs(s_job.box);
    File f;
    if (f.open(lp, kRead) && !f.isDir()) {
      const uint64_t sz = f.fileSize();
      const int got = sz <= kListMax ? f.read(s_buf + at, (size_t)sz) : -1;
      f.close();
      if (got < 0 || (uint64_t)got != sz) { say("the pool list not read", lp); return kBad; }
      s_list_n = (uint32_t)got;
      static samples::Row r[kPool];
      const int nr = samples::parse_list((const char*)s_buf + at, s_list_n, r, kPool);
      for (int i = 0; i < nr; ++i) {
        if (!path_ok(r[i].path)) { say("a pool path a bundle cannot carry, left out", r[i].path); continue; }
        PRow& w = s_rows[s_nrows++];
        w = PRow{};
        w.index = r[i].index;
        sniprintf(w.path, sizeof w.path, "%s", r[i].path);
        w.entry = -1;
      }
    }
  }
  at += s_list_n;
  s_ram = (at + kManifestMax + 63) & ~63u;   // the manifest's text goes at s_list_at + s_list_n (build)
  if (s_ram + kScratch > s_cap) return kFull;
  s_job.total = 0;
  {   // the rows' sizes, for progress; a file not there is listed as missing
    for (int i = 0; i < s_nrows; ++i) {
      File f;
      if (f.open(s_rows[i].path, kRead) && !f.isDir()) s_job.total += f.fileSize(), s_rows[i].there = true;
      f.close();
    }
  }
  return kOk;
}

// the manifest, the layout and the bundle's name, once every pool file is hashed
int build() {
  char ename[kNameMax + 1], h[17];
  for (int i = 0; i < s_nrows; ++i) {
    PRow& w = s_rows[i];
    if (!w.there) { s_m.add_missing(w.path); continue; }
    if (w.entry >= 0) continue;   // already in with an earlier row of the same content
    bool named = sample_entry_name(w.path, ename, sizeof ename);
    int e = named ? s_m.add_entry(ename, kKindSample) : -1;
    if (e < 0) {   // outside /Samples, or the name taken: by its content
      hex(w.sha, 8, h);
      const char* b = strrchr(w.path, '/');
      sniprintf(ename, sizeof ename, "samples/_/%s-%s", h, b ? b + 1 : w.path);
      if ((e = s_m.add_entry(ename, kKindSample)) < 0) return kBad;
    }
    s_m.e[e].size = w.size, s_m.e[e].crc = w.crc;
    memcpy(s_m.e[e].sha, w.sha, 32);
    s_at[e] = kNoRam, s_src[e] = i;
    for (int j = i; j < s_nrows; ++j) {   // every row with this content: one entry, its paths together
      PRow& x = s_rows[j];
      if (!x.there || x.entry >= 0 || x.size != w.size || memcmp(x.sha, w.sha, 32)) continue;
      if (!s_m.add_path(e, x.path)) return kBad;
      x.entry = e;
    }
  }
  if (s_list_n) {
    const int e = s_m.add_entry("pool/samples.lst", kKindPool);
    if (e < 0) return kBad;
    s_m.e[e].size = s_list_n, s_m.e[e].crc = lib::crc32(0, s_buf + s_list_at, s_list_n);
    lib::sha256(s_buf + s_list_at, s_list_n, s_m.e[e].sha);
    sniprintf(s_m.e[e].fmt, sizeof s_m.e[e].fmt, "samplepool");
    s_m.e[e].fmt_ver = 1;
    s_at[e] = s_list_at;
  }
  for (int i = 0; i < code::loaded(); ++i) {   // the blobs this Pi has loaded, by hash (the import asks for any it lacks)
    code::BlobView v;
    if (code::blob(i, &v) && v.name && v.hash) s_m.add_need(kNeedCode, v.name, v.hash);
  }
  JOut o;
  const uint32_t mat = s_list_at + s_list_n;
  o.begin((char*)s_buf + mat, kManifestMax);
  if (!write_manifest(s_m, o)) return o.over ? kFull : kBad;
  if (!plan(s_m, o.n, lib::crc32(0, s_buf + mat, o.n), 0, s_z, kEntries, &s_L)) return kFull;
  char base[kProjName + 1];
  clean_name(s_job.name, base, sizeof base);
  Fs fs;
  fs.mkdir(kDir);
  char part[kCardPath + 8];
  for (int k = 1;; ++k) {
    if (k == 100) return kFull;
    if (k == 1) sniprintf(s_job.dest, sizeof s_job.dest, "%s/%s.sidecar.zip", kDir, base);
    else sniprintf(s_job.dest, sizeof s_job.dest, "%s/%s %d.sidecar.zip", kDir, base, k);
    sniprintf(part, sizeof part, "%s.tmp", s_job.dest);
    if (!fs.exists(s_job.dest) && !fs.exists(part)) break;
  }
  if (!s_zf.open(part, kWrite)) return kFull;
  s_job.step = kWrite, s_job.total = s_L.total, s_job.pos = s_job.told = 0;
  s_rd_entry = -1, s_changed = false;
  progress(0, s_job.total);
  return kOk;
}

// one piece of the export: a pool file hashed, or a piece of the bundle written
void export_poll() {
  if (s_job.step == kHash) {
    while (s_job.cur < s_nrows && !s_rows[s_job.cur].there) ++s_job.cur;
    if (s_job.cur >= s_nrows) {
      const int c = build();
      if (c != kOk) finish(c);
      return;
    }
    PRow& w = s_rows[s_job.cur];
    if (!s_job.open) {
      if (!s_f.open(w.path, kRead)) { w.there = false, ++s_job.cur; return; }
      s_h.begin(), s_job.open = true;
    }
    const int got = s_f.read(scratch(), kPiece);
    if (got < 0) { say("not read", w.path); return finish(kBad); }
    s_h.update(scratch(), (uint32_t)got);
    if (s_h.n > 0xFFFFFFFFu - kPiece) return finish(kFull);
    tell((uint32_t)got);
    if (got == (int)kPiece) return;
    s_f.close(), s_job.open = false;
    w.size = s_h.n, w.crc = s_h.crc;
    s_h.s.final(w.sha);
    ++s_job.cur;
    return;
  }
  // kWrite
  const uint64_t left = s_L.total - s_job.pos;
  const uint32_t k = left < kPiece ? (uint32_t)left : kPiece;
  if (k) {
    if (!render(s_z, s_L, s_job.pos, scratch(), k, data_out, nullptr)) return finish(kBad);
    if (s_zf.write(scratch(), k) != k) { say("not written", s_job.dest); return finish(kFull); }
    tell(k);
    if (s_job.pos < s_L.total) return;
  }
  char part[kCardPath + 8];
  sniprintf(part, sizeof part, "%s.tmp", s_job.dest);
  const bool closed = s_zf.close();
  File f;
  const bool sized = closed && f.open(part, kRead) && f.fileSize() == s_L.total;
  f.close();
  Fs fs;
  if (!sized || !fs.rename(part, s_job.dest)) { say("not written", s_job.dest); return finish(kFull); }
  const char* fn = strrchr(s_job.dest, '/');
  sniprintf(s_st.last, sizeof s_st.last, "%s", fn ? fn + 1 : s_job.dest);
  finish(kOk, s_job.project, (uint32_t)s_L.total, s_st.last);
}

// bulk kind 0, up: the box project for the export waiting on it
int box_committed(int owner, const char*, const uint8_t* d, uint32_t n) {
  if (s_job.kind != kJobExport || s_job.phase != kWaitBox || owner != s_job.owner) return kBad;
  const int c = collect(d, n);
  if (c != kOk) {
    finish(c);
  } else {
    s_job.phase = kPacking, s_job.step = kHash, s_job.cur = 0, s_job.open = false;
    s_job.pos = s_job.told = 0;
    progress(0, s_job.total);
  }
  return kOk;   // the bulk transfer itself went through; the job's outcome is 7A's
}
// bulk kind 0, down: an import's box stream
bool box_source(int owner, const char* name, const uint8_t** d, uint32_t* n) {
  if (strcmp(name, "PROJECT") || !s_stream || owner != s_stream_owner) return false;
  *d = s_stream, *n = s_stream_n;
  return true;
}

// ---- import
bool read_at(File& f, uint64_t off, uint8_t* buf, uint32_t n) { return f.seekSet(off) && f.read(buf, n) == (int)n; }

// the bundle's structure (end record, central directory, local headers, the manifest), nothing written. Then each
// RAM entry gets its room in s_buf; their bytes (and every sample's) are read and hashed by import_poll.
int open_import(const char* file) {
  if (!name_ok(file) || strchr(file, '/')) return kBad;
  sniprintf(s_job.dest, sizeof s_job.dest, "%s/%s", kDir, file);
  s_job.phase = kChecking;
  progress(0, 1);
  Fs fs;
  if (!fs.exists(s_job.dest) || !s_zf.open(s_job.dest, kRead) || s_zf.isDir()) return kNotFound;
  const uint64_t zn = s_zf.fileSize();
  char err[160];
  ZRead r;
  uint8_t tail[kEocdTail];
  if (zn < kEocdTail || !read_at(s_zf, zn - kEocdTail, tail, kEocdTail) || !eocd(tail, kEocdTail, zn, &r, err, sizeof err))
    return kDamaged;
  if (r.n < 1 || r.n > kEntries || r.cd_off + r.cd_size > zn) return r.n > kEntries ? kFull : kDamaged;
  if (r.cd_size + kScratch > s_cap) return kFull;
  // the central directory in s_buf (parsed into s_z, then its room is the RAM entries')
  if (!read_at(s_zf, r.cd_off, s_buf, (uint32_t)r.cd_size) || !central(s_buf, r, s_z, kEntries, err, sizeof err)) return kDamaged;
  for (int i = 0; i < r.n; ++i) {
    const uint64_t next = i + 1 < r.n ? s_z[i + 1].local : r.cd_off;
    uint8_t* h = s_buf + (uint32_t)r.cd_size;   // past the directory (still s_buf's)
    if (s_z[i].local + 30 > zn || !read_at(s_zf, s_z[i].local, h, 30)) return kDamaged;
    const uint32_t hl = 30 + (uint32_t)(h[26] | h[27] << 8) + (uint32_t)(h[28] | h[29] << 8);
    if (hl > kLocalMax || (uint32_t)r.cd_size + hl > s_cap || s_z[i].local + hl > zn || !read_at(s_zf, s_z[i].local, h, hl) ||
        !local(h, hl, &s_z[i], next, err, sizeof err))
      return kDamaged;
  }
  // the manifest (the zip's first entry), its registry verdict, then the zip against it
  if (strcmp(s_z[0].name, "manifest.json") || s_z[0].size > kManifestMax || s_z[0].size + kScratch > s_cap) return kDamaged;
  const uint32_t msz = s_z[0].size;
  if (!read_at(s_zf, s_z[0].data, s_buf, msz) || s_z[0].crc != lib::crc32(0, s_buf, msz)) return kDamaged;
  fmt::Info info;
  const fmt::Status st = fmt::load(*fmt::find("bundle"), fmt::Bytes{s_buf, msz}, nullptr, &info);
  if (st == fmt::kNewer || (st == fmt::kUnreadable && info.version)) return kFormat;
  if (!read_manifest((const char*)s_buf, msz, &s_m, err, sizeof err)) { say("refused", err); return kDamaged; }
  if (!check(&s_m, s_z, r.n, err, sizeof err)) { say("refused", err); return kDamaged; }
  // room: the RAM entries one after another from 0 (the manifest's text is not needed again)
  uint32_t at = 0;
  int box = -1, pool = -1;
  s_job.total = 0;
  for (int i = 0; i < s_m.ne; ++i) {
    const MEntry& e = s_m.e[i];
    s_job.total += e.size;
    if (e.kind == kKindSample) { s_at[i] = kNoRam; continue; }
    if (e.kind == kKindBox && (box >= 0 || e.size > kBoxMax)) return kBad;   // one box stream a bundle
    if (e.kind == kKindPool && (pool >= 0 || e.size > kListMax || strcmp(e.name, "pool/samples.lst"))) return kBad;
    if (e.kind == kKindStore && (e.size > kv::kMaxRecord || !record_name(e.name + 6))) return kBad;
    if (e.kind == kKindBox) box = i;
    if (e.kind == kKindPool) pool = i;
    if ((uint64_t)at + e.size + 64 + kScratch > s_cap) return kFull;
    s_at[i] = at;
    at += e.size;
  }
  if (box < 0) return kBad;
  for (int i = 0; i < s_m.np; ++i)   // every sample entry has the card paths it came from
    if (s_m.e[s_m.p[i].entry].kind != kKindSample) return kBad;
  for (int i = 0; i < s_m.ne; ++i)
    if (s_m.e[i].kind == kKindSample && !s_m.e[i].npaths) return kBad;
  s_ram = (at + 63) & ~63u;
  s_job.step = kVerify, s_job.cur = 0, s_job.off = 0, s_job.pos = s_job.told = 0;
  progress(0, s_job.total);
  return kOk;
}

// a restored sample's candidate card paths, in order: its own path (under /Samples, no '.' folder), then under
// /Samples/Projects/<project>/ (its path below /Samples, or its file name), then "<name> 2" .. "<name> 9" there.
// false: no candidate k (past the last); out "" for one that does not make a pool path (too long): skip it
bool hidden(const char* p) {
  for (const char* c = p; *c; ++c)
    if (*c == '.' && (c == p || c[-1] == '/')) return true;
  return false;
}
bool candidate(const char* p, int k, char* out, int cap) {
  static const char kS[] = "/Samples/";
  const bool under = !strncmp(p, kS, sizeof kS - 1);
  const char* rest = under ? p + sizeof kS - 1 : nullptr;
  if (rest && hidden(rest)) rest = nullptr;
  const char* b = strrchr(p, '/');
  b = b ? b + 1 : p;
  char key[kProjName + 1];
  clean_name(s_m.project_name[0] ? s_m.project_name : s_m.project_id, key, sizeof key);
  out[0] = 0;
  if (k == 0) {
    if (rest) sniprintf(out, cap, "%s", p);
  } else if (k == 1) {
    if (rest) sniprintf(out, cap, "/Samples/Projects/%s/%s", key, rest);
  } else if (k <= 10) {
    const char* dot = strrchr(b, '.');
    const int stem = dot && dot != b ? (int)(dot - b) : (int)strlen(b);
    const char* lead = b[0] == '.' ? "_" : "";
    if (k == 2) sniprintf(out, cap, "/Samples/Projects/%s/%s%s", key, lead, b);
    else sniprintf(out, cap, "/Samples/Projects/%s/%s%.*s %d%s", key, lead, stem, b, k - 1, dot && dot != b ? dot : "");
  } else {
    return false;
  }
  if (out[0] && (strlen(out) > (size_t)samples::kPathMax || !path_ok(out))) out[0] = 0;
  return true;
}

// ID for the restore: the bundle's own, or a new one when the box has records or a pool list under it
uint32_t pick_id() {
  uint32_t id = 0;
  for (int k = 0; k < 8; ++k) id = id << 4 | (uint32_t)(s_m.project_id[k] <= '9' ? s_m.project_id[k] - '0' : s_m.project_id[k] - 'a' + 10);
  for (int tries = 0; !id || list_records(id) > 0 || list_exists(s_job.box, id); ++tries) {
    if (tries > 64) return 0;
    id = (id ^ (now_us() * 2654435761u)) * 2246822519u + (uint32_t)tries;
  }
  return id;
}

// the records and the pool list, last (everything else is in place), then DONE
void commit() {
  char dst[kCardPath + 32];
  int box = -1, pool = -1;
  for (int i = 0; i < s_m.ne; ++i) {
    const MEntry& e = s_m.e[i];
    if (e.kind == kKindBox) box = i;
    if (e.kind == kKindPool) pool = i;
    if (e.kind != kKindStore) continue;
    sniprintf(dst, sizeof dst, "/.rytm/store/%08lx/%s", (unsigned long)s_newid, e.name + 6);
    if (!s_card.write_atomic(dst, s_buf + s_at[i], e.size)) return finish(kFull);
  }
  if (pool >= 0) {   // the list's rows point where their samples went (a row whose file was missing keeps its path)
    static samples::Row r[kPool];
    const int nr = samples::parse_list((const char*)s_buf + s_at[pool], s_m.e[pool].size, r, kPool);
    for (int i = 0; i < nr; ++i) {
      const int p = s_m.find_path(r[i].path);
      if (p >= 0) sniprintf(r[i].path, sizeof r[i].path, "%s", s_ch[p].dest);
    }
    char* text = (char*)scratch();
    const int tn = samples::format_list(r, nr, text, (int)(s_cap - s_ram));
    char lp[96];
    if (tn < 0 || !samples::list_file(s_job.box, s_newid, lp, sizeof lp)) return finish(kBad);
    device::CardScope cs(s_job.box);
    if (!parents(lp) || !fmt::write_atomic(lp, (const uint8_t*)text, (uint32_t)tn)) return finish(kFull);
  }
  int reused = 0, written = 0;
  for (int i = 0; i < s_m.np; ++i) s_ch[i].write ? ++written : ++reused;
  log("bundle: %d samples restored, %d already on the card, %d missing in the bundle", written, reused, s_m.nmissing);
  for (int i = 0; i < s_m.nneeds; ++i) {
    char h[65];
    hex(s_m.needs[i].sha, 32, h);
    log("bundle: needs %s %s (%.12s)", need_name(s_m.needs[i].kind), s_m.needs[i].name, h);
  }
  for (int i = 0; i < s_m.np; ++i) s_ch[i].made = false;   // kept from here
  s_stream = s_buf + s_at[box], s_stream_n = s_m.e[box].size, s_stream_owner = s_job.owner;
  const char* f = strrchr(s_job.dest, '/');
  sniprintf(s_st.last, sizeof s_st.last, "%s", f ? f + 1 : s_job.dest);
  char pname[24];
  sniprintf(pname, sizeof pname, "%s", s_m.project_name);
  finish(kOk, s_newid, s_stream_n, pname);
}

void import_poll() {
  char err[96];
  if (s_job.step == kVerify) {   // every entry's bytes hashed (RAM entries kept), nothing written
    if (s_job.cur >= s_m.ne) {
      for (int i = 0; i < s_m.ne; ++i)
        if (s_m.e[i].kind == kKindPool) {
          fmt::Info info;
          const fmt::Status st = fmt::load(*fmt::find("samplepool"), fmt::Bytes{s_buf + s_at[i], s_m.e[i].size}, nullptr, &info);
          if (st == fmt::kNewer) return finish(kFormat);
          if (st != fmt::kOk) { say("refused", "the pool list"); return finish(kDamaged); }
        }
      s_job.step = kPlan, s_job.cur = 0, s_job.cand = 0, s_job.open = false;
      for (int i = 0; i < s_m.np; ++i) s_ch[i] = Chosen{};
      return;
    }
    const MEntry& e = s_m.e[s_job.cur];
    if (s_job.off == 0) s_h.begin();
    const uint32_t k = e.size - s_job.off < kPiece ? e.size - s_job.off : kPiece;
    uint8_t* dst = s_at[s_job.cur] != kNoRam ? s_buf + s_at[s_job.cur] + s_job.off : scratch();
    if (k && !read_at(s_zf, s_z[s_job.cur + 1].data + s_job.off, dst, k)) return finish(kDamaged);
    s_h.update(dst, k);
    s_job.off += k;
    tell(k);
    if (s_job.off < e.size) return;
    if (!s_h.match(e, err, sizeof err)) { say("refused", err); return finish(kDamaged); }
    ++s_job.cur, s_job.off = 0;
    return;
  }
  if (s_job.step == kPlan) {   // each path: its candidates in turn until one is free or holds the same content
    if (s_job.cur >= s_m.np) {
      s_newid = pick_id();
      if (!s_newid) return finish(kFull);
      s_job.phase = kRestoring, s_job.step = kCopy, s_job.cur = 0, s_job.off = 0, s_job.pos = s_job.told = 0;
      s_job.total = 0;
      for (int i = 0; i < s_m.np; ++i)
        if (s_ch[i].write) s_job.total += s_m.e[s_ch[i].entry].size;
      progress(0, s_job.total);
      return;
    }
    const MPath& mp = s_m.p[s_job.cur];
    const MEntry& e = s_m.e[mp.entry];
    Chosen& c = s_ch[s_job.cur];
    if (s_job.open) {   // comparing an existing file with the entry, a piece at a time
      const int got = s_f.read(scratch(), kPiece);
      if (got < 0) { s_f.close(), s_job.open = false, ++s_job.cand; return; }
      s_h.update(scratch(), (uint32_t)got);
      if (got == (int)kPiece && s_h.n <= e.size) return;
      s_f.close(), s_job.open = false;
      if (s_h.match(e, err, sizeof err)) {
        c.entry = mp.entry, c.write = false;
        ++s_job.cur, s_job.cand = 0;
      } else {
        ++s_job.cand;
      }
      return;
    }
    char cand[kCardPath];
    if (!candidate(mp.path, s_job.cand, cand, sizeof cand)) { say("no place for", mp.path); return finish(kFull); }
    if (!cand[0]) { ++s_job.cand; return; }
    for (int i = 0; i < s_job.cur; ++i)   // a place this import already gave out
      if (!strcasecmp(s_ch[i].dest, cand)) {   // (FAT ignores case)
        if (s_ch[i].entry == mp.entry) {
          sniprintf(c.dest, sizeof c.dest, "%s", cand), c.entry = mp.entry, c.write = false;
          ++s_job.cur, s_job.cand = 0;
        } else {
          ++s_job.cand;
        }
        return;
      }
    sniprintf(c.dest, sizeof c.dest, "%s", cand);
    File f;
    Fs fs;
    if (!fs.exists(cand)) {
      c.entry = mp.entry, c.write = true;
      ++s_job.cur, s_job.cand = 0;
      return;
    }
    if (f.open(cand, kRead) && !f.isDir() && f.fileSize() == e.size) {
      f.close();
      if (!s_f.open(cand, kRead)) { ++s_job.cand; return; }
      s_h.begin(), s_job.open = true;
      return;
    }
    f.close();
    ++s_job.cand;
    return;
  }
  // kCopy: each sample to write, from the bundle to <dest>.tmp, then renamed
  while (s_job.cur < s_m.np && !s_ch[s_job.cur].write) ++s_job.cur;
  if (s_job.cur >= s_m.np) return commit();
  Chosen& c = s_ch[s_job.cur];
  const MEntry& e = s_m.e[c.entry];
  char part[kCardPath + 8];
  sniprintf(part, sizeof part, "%s.tmp", c.dest);
  if (!s_of.isOpen()) {
    if (!parents(c.dest) || !s_of.open(part, kWrite)) { say("not written", c.dest); return finish(kFull); }
    s_job.off = 0;
  }
  const uint32_t k = e.size - s_job.off < kPiece ? e.size - s_job.off : kPiece;
  if (k) {
    if (!read_at(s_zf, s_z[c.entry + 1].data + s_job.off, scratch(), k)) return finish(kDamaged);
    if (s_of.write(scratch(), k) != k) { say("not written", c.dest); return finish(kFull); }
    s_job.off += k;
    tell(k);
    if (s_job.off < e.size) return;
  }
  const bool closed = s_of.close();
  Fs fs;
  if (!closed || fs.exists(c.dest) || !fs.rename(part, c.dest)) {
    fs.remove(part);
    say("not written", c.dest);
    return finish(kFull);
  }
  c.made = true;
  ++s_job.cur, s_job.off = 0;
}
}  // namespace

bool begin(uint8_t* job, uint32_t bytes, Describe d) {
  s_buf = job, s_cap = job ? bytes : 0, s_describe = d;
  if (!s_z) s_z = new ZEntry[kEntries];
  if (!s_at) s_at = new uint32_t[kEntries];
  if (!s_src) s_src = new int[kEntries];
  if (!s_rows) s_rows = new PRow[kPool]();
  if (!s_ch) s_ch = new Chosen[kPaths]();
  s_m.alloc(kEntries, kPaths, kPool);
  bulk::set_kind(bulk::kKindBoxProject, bulk::Kind{kBoxMax, box_committed, box_source, false});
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

int take_answer(uint8_t* out, int cap, int* box) {
  const Answer* a = s_ans.front();
  if (!a || a->n > cap) return 0;
  const int n = a->n;
  memcpy(out, a->d, (size_t)n);
  if (box) *box = a->box;
  s_ans.pop();
  return n;
}

void card_op(int box, const uint8_t* m, int n) {
  (void)n;
  const uint8_t* b = m + 7;
  const int seq = b[0], owner = kv::owner_key(box, b[1]);   // the asking box's owner (S8)
  if (m[6] == kCancel) {
    if (s_job.kind == kNone || owner != s_job.owner) return;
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
  s_job.seq = (uint8_t)seq, s_job.owner = (uint8_t)owner, s_job.box = (uint8_t)(box >= 0 && box < samples::kBoxes ? box : 0);
  if (m[6] == kExport) {
    ++s_st.exports;
    const uint32_t project = kv::link::store_stats(s_job.box).project;   // the asking box's store (S8a)
    s_job.kind = kJobExport;
    if (!project) return finish(kNoProject);
    sniprintf(s_job.name, sizeof s_job.name, "%s", text);
    s_job.phase = kWaitBox;
    progress(0, 0);
    return;
  }
  ++s_st.imports;
  s_job.kind = kJobImport;
  const int c = open_import(text);
  if (c != kOk) finish(c);
}

void card_poll() {
  if (s_job.kind == kJobExport && s_job.phase == kPacking) export_poll();
  else if (s_job.kind == kJobImport && s_job.step != kIdle) import_poll();
}

void card_hello(int box) {
  if (s_job.kind == kNone || kv::owner_box(s_job.owner) != (box & 1)) return;
  finish(kCancelled);
  s_stream = nullptr, s_stream_n = 0, s_stream_owner = -1;
}

Stats stats() {
  Stats s = s_st;
  s.busy = s_job.kind != kNone, s.phase = s_job.phase;
  return s;
}
void reset_for_tests() {
  if (s_job.kind != kNone) undo();
  s_job = Job{};
  s_stream = nullptr, s_stream_n = 0, s_stream_owner = -1;
  s_ans.clear();
  s_st = Stats{};
}

}  // namespace service
}  // namespace bundle
}  // namespace core
