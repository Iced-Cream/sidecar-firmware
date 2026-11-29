// core/device/device.cpp - see device.h. Per message, never per sample: cold.
#include "device/device.h"
#include "device/a4.h"
#include "device/digitakt.h"

#include <string.h>

#include "fmt/fmt.h"
#include "device/audio.h"
#include "hooks.h"
#include "machines.h"
namespace core { void link_reset(const char* why); void slot_gone(int slot); }
#include "msamp/cardq.h"
#include "device/sidecar_dir.h"
#include "platform.h"

namespace core {
namespace device {

// The Rytm's table: what the rest of the engine and rytm-mods 0021 / 0026 assume. Its reports are the engine's own, so
// map / fixed / out_allow are never read for it.
static constexpr Profile kRytm = {
    kIdRytm, "Analog Rytm MKII", 0x1935, 0x0b48,
    12, 8, 16,
    {0x7D, 0x52, 0x54},
    0x04, 0x03, 0x11,
    kRemoteUi | kProject | kKits | kPatterns | kSendFx | kUserSlots | kSrcView | kFxIn | kPools,
    0, 0, {}, {}, {}, nullptr, nullptr, {},
    kBracketFull, &out::kRytmMk2, nullptr, false, false, 0, false, nullptr, "Rytm"};
static_assert(kRytm.voices == kVoices, "the Rytm's voices are the engine's");
static_assert(kRytm.params == kMaxParams, "the Rytm's reports carry P1..P16");

static constexpr int kMax = 8;
static const Profile* s_list[kMax] = {&kRytm, &kDigitakt, &kA4};
static int s_n = 3;
Link g_links[kLinks] = {{}, {}};   // (slot 0 presumed the Rytm's: s_link_index below)
Link* g_cur = &g_links[0];
Link* g_base = &g_links[0];
int g_depth = 0;
volatile int8_t g_web_link = 0;
static volatile int8_t s_card_link = -1;   // the card core's request in hand: its link (CardScope)
static int s_raw = 0;                       // RawPaths open on the control core
static volatile bool s_card_raw = false;    // one open on another core (the card core's move into a UID folder)
static struct LinkIndex {
  LinkIndex() {
    for (int k = 0; k < kLinks; ++k) g_links[k].index = (uint8_t)k;
    g_links[0].held = g_links[0].was = &kRytm, g_links[0].presumed = true;   // boot: slot 0 the Rytm's until a box says otherwise
  }
} s_link_index;

static inline bool on_control() { return !hooks.control_core || hooks.control_core(); }

int path_link() {
  if (on_control()) return s_raw ? -1 : g_cur->index;
  if (__atomic_load_n(&s_card_raw, __ATOMIC_RELAXED)) return -1;
  int c = __atomic_load_n(&s_card_link, __ATOMIC_RELAXED);
  return c >= 0 && c < kLinks ? c : g_web_link >= 0 && g_web_link < kLinks ? g_web_link : 0;
}

CardScope::CardScope(int link) : was(s_card_link), was_cur(g_cur) {
  if (link < 0 || link >= kLinks) link = 0;
  if (on_control()) ++g_depth, g_cur = &g_links[link];
  else __atomic_store_n(&s_card_link, (int8_t)link, __ATOMIC_RELAXED);
}
CardScope::~CardScope() {
  if (on_control()) g_cur = --g_depth ? was_cur : g_base;
  else __atomic_store_n(&s_card_link, was, __ATOMIC_RELAXED);
}
RawPath::RawPath() {
  if (on_control()) ++s_raw;
  else __atomic_store_n(&s_card_raw, true, __ATOMIC_RELAXED);
}
RawPath::~RawPath() {
  if (on_control()) --s_raw;
  else __atomic_store_n(&s_card_raw, false, __ATOMIC_RELAXED);
}
uint32_t g_hold_ms = 0;
void (*g_slot_left)(int s) = nullptr;
static void select(Link& l, const Profile* h, uint32_t uid = 0);
static void resolve(Link& l, const Profile* h, uint32_t uid);
static void finish_moves();
static void usb_take();

const Profile& rytm() { return kRytm; }
const Profile& active() { return cur().box ? *cur().box : kRytm; }
uint32_t dropped() { return cur().dropped; }
bool rytm_at(int s) { return s >= 0 && s < kLinks && g_links[s].held == &kRytm; }
int rytm_slot() { return slot_held_by(&kRytm); }
CORE_COLD const char* type_word(const Profile* h) {
  if (!h || h == &kRytm || !h->state_dir) return "rytm";
  return h->state_dir[0] == '/' && h->state_dir[1] == '.' ? h->state_dir + 2 : h->state_dir;
}
CORE_COLD int box_prefix(const char* p, const char** rest) {
  *rest = p;
  if (strncmp(p, "box=", 4)) return -1;
  const char* a = p + 4;
  const char* c = strchr(a, ':');
  if (!c || c == a || !c[1]) return *rest = "box=S:<command>, S 0..1 or rytm / a4 / dt", -2;
  const int n = (int)(c - a);
  int s = -2;
  if (n == 1 && a[0] >= '0' && a[0] < '0' + kLinks) {
    s = a[0] - '0';
    if (!held(s)) return *rest = "no box in that slot", -2;
  } else {
    // its type's word ("rytm": the first of its type, "rytm2" the second), or its UID (8 hex digits, or the last 4 as its name shows)
    int seen = 0;
    for (int k = 0; k < kLinks && s < 0; ++k) {
      const Profile* h = __atomic_load_n(&g_links[k].held, __ATOMIC_RELAXED);
      const char* w = h ? type_word(h) : nullptr;
      if (!w) continue;
      const int wn = (int)strlen(w);
      if (wn <= n && !strncmp(w, a, wn)) {
        ++seen;
        if (wn == n ? seen == 1 : n == wn + 1 && a[wn] == '0' + seen) s = k;
      }
      char u[9];
      uid_text(g_links[k].uid, u);
      if (g_links[k].uid && ((n == 8 && !strncmp(a, u, 8)) || (n == 4 && !strncmp(a, u + 4, 4)))) s = k;
    }
    if (s < 0) return *rest = "no such box attached (rytm / a4 / dt, rytm2 the second of a type, or its UID)", -2;
  }
  *rest = c + 1;
  return s;
}
CORE_COLD int slot_held_by(const Profile* p) {
  if (!p) p = &kRytm;
  for (int k = 0; k < kLinks; ++k)
    if (g_links[k].held == p) return k;
  return -1;
}

static inline bool kept(const Link& l) { return l.parting || l.holding; }   // (its last holder's still: leaving, or held for it)
CORE_COLD int boxes_of(const Profile* p) {
  if (!p) p = &kRytm;
  int n = 0;
  for (const Link& l : g_links)
    if (l.held == p || (!l.held && kept(l) && l.was == p)) ++n;
  return n;
}
// Box (p, uid) against a holder (h, hu): the same type, and the same UID. A known UID for a holder that had none (the presumed
// Rytm, a box by its hello) is that holder while it is the one box of its type; two unknowns, the same. A box whose UID is not
// known is not a holder whose UID is: that holder's own messages and USB come with its route and its UID, so this is another box
// of its type, and it waits (decided 2026-11-26 point 4)
static CORE_COLD bool same_box(const Profile* h, uint32_t hu, const Profile* p, uint32_t uid) {
  if (!h || h != p) return false;
  if (hu && uid) return hu == uid;
  if (hu && !uid) return false;
  return boxes_of(p) <= 1;
}
CORE_COLD int slot_of_box(const Profile* p, uint32_t uid) {
  if (!p) p = &kRytm;
  for (int k = 0; k < kLinks; ++k)
    if (same_box(g_links[k].held, g_links[k].uid, p, uid)) return k;
  return -1;
}

CORE_COLD void uid_text(uint32_t uid, char* b) {
  static const char kHex[] = "0123456789abcdef";
  for (int k = 0; k < 8; ++k) b[k] = kHex[uid >> (28 - 4 * k) & 15];
  b[8] = 0;
}
CORE_COLD bool uid_parse(const char* s, uint32_t* uid) {
  if (strlen(s) != (size_t)fmt::kUidChars || !fmt::uid_name(s, fmt::kUidChars)) return false;
  uint32_t u = 0;
  for (int k = 0; k < 8; ++k) {
    const char c = s[k];
    u = u << 4 | (uint32_t)(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
  }
  *uid = u;
  return true;
}

// g_base: slot 0 while it is held, else the first slot that is (device.h). The control core's; the web follows it. The
// single-instance services serve the base slot's box alone until they are per box (core/generic/generic.h): another box takes
// them over, so their state is reset as for a change of box. True: it moved.
static CORE_COLD bool rebase() {
  Link* b = &g_links[0];
  for (Link& l : g_links)
    if (l.held) { b = &l; break; }
  if (b == g_base) return false;
  g_base = b, g_web_link = (int8_t)b->index;
  if (!g_depth) g_cur = b;
  link_reset("base");
  return true;
}

CORE_COLD const Profile* by_id(uint16_t id) {
  for (int k = 0; k < s_n; ++k)
    if (s_list[k]->id == id) return s_list[k];
  return nullptr;
}

// A box's stream is claimed when it enumerates, its hello or not: each slot has its own stream (pi/engine/ob_usb.h), so a
// stock A4 beside a Rytm no longer stands in the Rytm's way, and its hello always comes after enumeration now that no restart
// brings it back already chosen (audio_by_hello used to wait for that restart). Its MIDI still waits for the hello (hello_gate.h).
CORE_COLD const Profile* by_usb(uint16_t vid, uint16_t pid, bool) {
  for (int k = 0; k < s_n; ++k)
    if (s_list[k]->usb_vid == vid && s_list[k]->usb_pid == pid && s_list[k]->audio) return s_list[k];
  return nullptr;
}


static inline bool is_sidecar(const uint8_t* d, int len) { return len >= 6 && d[1] == 0x7D && d[2] == 0x52 && d[3] == 0x54; }

// The engine's output while a box is in use or a second link is up: to the link in hand (Scope), the box whose message this
// answers, else link 0. A box gets only what its out_allow lists; a Rytm everything.
static CORE_COLD void filtered_out(const uint8_t* m, int n) {
  int c = n > 4 ? m[4] & 0x7f : 0;
  Link& l = cur();
  if (!l.box) {
    if (l.out) l.out(m, n);
    else ++l.dropped;
  } else if (l.box->out_allow[c >> 5] >> (c & 31) & 1) {
    if (l.out) l.out(m, n);
  } else {
    ++l.dropped;
  }
}

// hooks.to_rytm from the links: the Rytm's own sender while she is the one slot held and nothing else is linked (the Rytm's
// path as it always was: no test, no filter), else filtered_out. Transport 0's sender is the platform's to_rytm, taken the
// first time it is not already ours, and given to the slot transport 0 goes to.
static int8_t s_route[kLinks] = {0, -1};
static void (*s_tx[kLinks])(const uint8_t*, int);   // each transport's sender: 0 the platform's to_rytm, 1 set_out(1)
static CORE_COLD void rewire() {
  if (!s_tx[0] && hooks.to_rytm && hooks.to_rytm != filtered_out) s_tx[0] = hooks.to_rytm;
  if (s_route[0] >= 0 && !g_links[s_route[0]].out) g_links[s_route[0]].out = s_tx[0];
  const Link* only = nullptr;
  int n = 0;
  for (const Link& l : g_links)
    if (l.held || l.out) ++n, only = &l;
  hooks.to_rytm = n == 0 ? s_tx[0] : n == 1 && !only->box && only->out ? only->out : filtered_out;
}


CORE_COLD const char* state_path_box(const char* state, const char* path, char* buf, int cap) {
  // only /.rytm's paths are a box's: the Pi's own files are in /.sidecar (core/device/sidecar_dir.h)
  if (strncmp(path, "/.rytm", 6) || (path[6] && path[6] != '/')) return path;
  sniprintf(buf, cap, "%s%s", state, path + 6);
  return buf;
}


// ---- UID folders (design decided 2026-11-26, PR #49; port step S6): every box's state in <type folder>/<uid>/, /.rytm/<uid>/
// the Rytm's. The type folder keeps `last` (core/fmt "boxlast": the UID attached last; a box whose UID is not known, alone of
// its type, uses that folder) and, on a card from before this build, the old layout's files (core/fmt "boxlayout" v1): the
// first box of the type to attach with a known UID inherits them (move_old, the v1 -> v2 step done on the card). Paths here
// are the card's own (RawPath): /.rytm is not any box's folder while they run.
static const char* type_dir(const Profile* h) { return h && h != &kRytm && h->state_dir ? h->state_dir : "/.rytm"; }
static CORE_COLD void uid_dir(const char* t, uint32_t uid, char* b, int cap) {
  char u[9];
  uid_text(uid, u);
  sniprintf(b, cap, "%s/%s", t, u);
}
static CORE_COLD int read_small(const char* path, char* b, int cap) {   // a small file whole, "" none; its length
  File f;
  b[0] = 0;
  if (!f.open(path, kRead)) return 0;
  int n = (int)f.read(b, (size_t)(cap - 1));
  f.close();
  n = n < 0 ? 0 : n;
  b[n] = 0;
  return n;
}
// a one-line setting read through its registered format (core/fmt: boxlast, boxname): its line in b, "" none or not readable
static CORE_COLD int read_line(const char* path, const char* format, char* b, int cap) {
  char raw[64];
  const int n = read_small(path, raw, (int)sizeof raw);
  b[0] = 0;
  if (n <= 0) return 0;
  const fmt::Format* f = fmt::find(format);
  fmt::Info info{};
  const fmt::Bytes in = {(const uint8_t*)raw, (uint32_t)n};
  if (!f || fmt::load(*f, in, nullptr, &info) > fmt::kForeignNewer) {
    log(CORE_STR("device: %s: not a %s file this Sidecar reads (%s), left as it is"), path, format, f ? info.why : "no format");
    return 0;
  }
  int k = 0;
  for (int i = 0; i < n && raw[i] != '\n' && raw[i] != '\r' && k < cap - 1; ++i) b[k++] = raw[i];
  while (k > 0 && b[k - 1] == ' ') --k;
  b[k] = 0;
  return k;
}
static CORE_COLD bool write_small(const char* path, const char* text) {
  File f;
  if (!f.open(path, kWrite)) return false;
  const size_t n = strlen(text);
  const bool ok = f.write(text, n) == n;
  f.close();
  return ok;
}
static CORE_COLD uint32_t read_last(const char* t) {
  char p[32], b[16];
  sniprintf(p, sizeof p, "%s/last", t);
  uint32_t u = 0;
  return read_line(p, "boxlast", b, sizeof b) == fmt::kUidChars && uid_parse(b, &u) ? u : 0;
}
// An entry of a type folder that is the old layout's (moved into a UID folder): core/fmt's old_layout_entry (not a UID
// folder, not `last`), and none of the Pi-wide names sidecar_dir::migrate keeps in /.rytm when /.sidecar already has one
// (they stay for the user to sort out)
static CORE_COLD bool old_entry(const char* name, bool dir) {
  return fmt::old_layout_entry(name, (int)strlen(name), dir) && !sidecar_dir::pi_wide(name);
}
static constexpr int kOldMax = 64;
static CORE_COLD int old_entries(const char* t, char (*names)[64], int max) {   // collected first: FatFs skips entries renamed mid-walk
  File d;
  if (!d.open(t, kRead) || !d.isDir()) return 0;
  int n = 0;
  char name[256];
  bool dir;
#if CORE_MSAMP
  uint64_t size;
  uint16_t fd, ft;
  while (n < max && d.nextEntry(name, sizeof name, &dir, &size, &fd, &ft))
    if (strlen(name) < 64 && old_entry(name, dir)) strcpy(names[n++], name);
#else
  File e;
  while (n < max && e.openNext(&d, kRead)) {
    dir = e.isDir();
    e.getName(name, sizeof name);
    e.close();
    if (strlen(name) < 64 && old_entry(name, dir)) strcpy(names[n++], name);
  }
#endif
  d.close();
  return n;
}
// Type folder t's old-layout entries renamed into its UID folder (FAT: a rename, nothing copied). Its marker .moving is written
// before the first rename and removed after the last, so a power cut leaves it there and boot (finish_moves) completes the
// move. An entry whose name the UID folder already has stays where it is (logged): nothing is overwritten, nothing deleted.
static CORE_COLD int move_old(const char* t, uint32_t uid) {
  RawPath raw;
  Fs fs;
  char dir[24], mark[40];
  uid_dir(t, uid, dir, sizeof dir);
  sniprintf(mark, sizeof mark, "%s/.moving", dir);
  static char names[kOldMax][64];
  const int n = old_entries(t, names, kOldMax);
  if (!n) {
    if (fs.exists(mark)) fs.remove(mark);
    return 0;
  }
  fs.mkdir(dir);
  if (!write_small(mark, "moving the old layout's files here\n")) {
    log(CORE_STR("device: %s: marker not written, nothing moved"), dir);
    return 0;
  }
  int moved = 0;
  for (int i = 0; i < n; ++i) {
    char from[96], to[96];
    sniprintf(from, sizeof from, "%s/%s", t, names[i]);
    sniprintf(to, sizeof to, "%s/%s", dir, names[i]);
    if (fs.exists(to)) {
      log(CORE_STR("device: %s kept where it is: %s is already there"), from, to);
      continue;
    }
    if (fs.rename(from, to)) ++moved;
    else log(CORE_STR("device: %s could not be moved to %s"), from, to);
  }
  fs.remove(mark);   // (what stayed was logged: kept, or a card error; the next attach with a UID tries again)
  log(CORE_STR("device: %d of %d entries of %s moved into %s"), moved, n, t, dir);
  return moved;
}
// Boot: a move cut short by a power cut (a UID folder with .moving in it) finished, in every known type's folder
static CORE_COLD void finish_moves() {
  RawPath raw;
  Fs fs;
  for (int k = 0; k < s_n; ++k) {
    const char* t = type_dir(s_list[k]);
    bool seen = false;   // (the Rytm's folder is every profile without a state_dir's: once)
    for (int j = 0; j < k; ++j) seen = seen || !strcmp(type_dir(s_list[j]), t);
    if (seen) continue;
    File d;
    if (!d.open(t, kRead) || !d.isDir()) continue;
    static char found[4][9];
    int nf = 0;
    char name[256];
    File e;
    while (nf < 4 && e.openNext(&d, kRead)) {
      const bool dir = e.isDir();
      e.getName(name, sizeof name);
      e.close();
      uint32_t u;
      if (!dir || !uid_parse(name, &u)) continue;
      char mark[40];
      sniprintf(mark, sizeof mark, "%s/%s/.moving", t, name);
      if (fs.exists(mark)) strcpy(found[nf++], name);
    }
    d.close();
    for (int i = 0; i < nf; ++i) {
      uint32_t u;
      uid_parse(found[i], &u);
      log(CORE_STR("device: %s/%s: a move cut short, finished now"), t, found[i]);
      move_old(t, u);
    }
  }
}
// The move on the card core (a kFnReq: after the card requests queued before it, before the attach's reads of the folder;
// the control core, which also carries the audio return, never holds the card for the renames). No card worker (the host
// tests, cardq=0): in place
static struct Move { cardq::Req rq; const char* t; uint32_t uid; } s_move[kLinks];
static void move_fn(cardq::Req* r) {
  for (Move& m : s_move)
    if (&m.rq == r) move_old(m.t, m.uid);
}
// Slot l's folder for holder h with UID uid (select). A known UID: its UID folder (the type's old layout moved in first, the
// type's `last` written); none: `last`'s folder, else the type folder itself (a card no UID was ever read for: as before).
static CORE_COLD void resolve(Link& l, const Profile* h, uint32_t uid) {
  const char* t = type_dir(h);
  RawPath raw;
  Fs fs;
  if (uid) {
    static char names[1][64];
    if (old_entries(t, names, 1)) {
      Move& m = s_move[l.index];
      if (cardq::worker() && cardq::idle(&m.rq)) {
        memset(&m.rq, 0, sizeof m.rq);
        m.t = t, m.uid = uid, m.rq.kind = cardq::kFnReq, m.rq.fn = move_fn, m.rq.link = (int8_t)l.index;
        if (!cardq::post(&m.rq)) move_old(t, uid);
      } else {
        move_old(t, uid);
      }
    }
    char u[9];
    uid_text(uid, u);
    if (read_last(t) != uid) {
      char p[32];
      sniprintf(p, sizeof p, "%s/last", t);
      fs.mkdir(t);
      write_small(p, u);
    }
  } else {
    uid = read_last(t);
    char d[24];
    if (uid) uid_dir(t, uid, d, sizeof d);
    if (uid && !fs.exists(d)) uid = 0;
  }
  if (!uid) {
    l.dir[0] = 0, l.label[0] = 0;
    l.state = h == &kRytm ? nullptr : h->state_dir;
    return;
  }
  uid_dir(t, uid, l.dir, sizeof l.dir);
  fs.mkdir(t), fs.mkdir(l.dir);
  char p[48];
  sniprintf(p, sizeof p, "%s/name.txt", l.dir);
  if (!read_line(p, "boxname", l.label, sizeof l.label)) {   // its default name: the type and the UID's last 4 hex digits ("Rytm 3fa2")
    char u[9];
    uid_text(uid, u);
    sniprintf(l.label, sizeof l.label, "%s %s", short_name(*h), u + 4);
    if (!fs.exists(p)) write_small(p, l.label);   // (one there this build cannot read: kept, the default used)
  }
  l.state = l.dir;
}

CORE_COLD bool set_label(int s, const char* text) {
  if (s < 0 || s >= kLinks || !g_links[s].held || !g_links[s].dir[0]) return false;
  Link& l = g_links[s];
  char b[sizeof l.label];
  int n = 0;
  for (const char* c = text; *c && n < (int)sizeof b - 1; ++c)
    if ((uint8_t)*c >= 0x20 && *c != 0x7f) b[n++] = *c;   // (one line: no control characters)
  while (n > 0 && b[n - 1] == ' ') --n;
  b[n] = 0;
  if (!n) return false;
  RawPath raw;
  char p[48];
  sniprintf(p, sizeof p, "%s/name.txt", l.dir);
  if (!write_small(p, b)) return false;
  memcpy(l.label, b, sizeof b);
  log(CORE_STR("device: slot %d is named %s"), s, l.label);
  return true;
}

// Boot: a move into a UID folder cut short finished; slot 0 presumed the Rytm's, in /.rytm/last's folder (the Rytm attached
// last), else /.rytm; boxes take slots by attach order (docs/device-profiles.md "Several devices"). An older card's
// /.rytm/device (the last box, read here before two slots) is left as it is and never read.
CORE_COLD void boot() {
  finish_moves();
  Link& l = g_links[0];
  if (l.held == &kRytm && l.presumed) {
    resolve(l, &kRytm, 0);
    l.was_uid = l.uid = 0;
    if (l.dir[0]) log(CORE_STR("device: slot 0 presumed the Rytm's, %s%s%s"), l.dir, l.label[0] ? ", " : "", l.label);
  }
}

CORE_COLD bool leaving() {   // a box left and its slot's services are not reset yet
  for (const Link& l : g_links)
    if (l.parting) return true;
  return false;
}
// Each holder's folder made once it is sure (a box's at its hello / USB, the Rytm's once she is no longer only presumed): a
// stock Rytm writes nothing, and since /.sidecar holds the Pi's own files nothing else would make /.rytm (S4)
static bool s_dir_made[kLinks];
static void ask_step();
static void midi_follow();
CORE_COLD bool step(bool settled) {   // (each idle pass: the USB devices that came or went; a slot whose box left freed in time)
  usb_take();   // (core 0's)
  midi_follow();   // a box's USB MIDI the Pi named after its slot was taken: routed now (a stock Rytm in slot 1)
  ask_step();   // the MIDI RPC's DeviceUID asked where no USB gave it (S6)
  for (Link& l : g_links)
    if (l.held && !l.presumed && !s_dir_made[l.index]) {
      RawPath raw;   // (the card's own paths: its type folder, then its UID folder when it has one)
      Fs fs;
      fs.mkdir(type_dir(l.held));
      if (l.state) fs.mkdir(l.state);
      s_dir_made[l.index] = true;
    }
  if (settled)
    for (Link& l : g_links)
      if (l.parting) {
        l.parting = false, l.holding = g_hold_ms > 0;
        if (l.holding) log(CORE_STR("device: slot %d kept %u ms for its box"), l.index, (unsigned)g_hold_ms);
        else log(CORE_STR("device: slot %d free"), l.index);
      }
  for (Link& l : g_links)
    if (l.holding && !l.parting && now_ms() - l.left_ms >= g_hold_ms) l.holding = false, log(CORE_STR("device: slot %d free"), l.index);
  rebase();
  return false;
}

// Slot l's holder now (h: a profile, rytm() the Rytm; null: free). Its box is h unless h is the Rytm. A holder takes its folder
// (its type's; the Rytm's /.rytm). A slot freed keeps its folder until its next holder: a write queued for the box that left (a
// card job carries its slot, not the folder) still lands in that box's own folder.
static CORE_COLD void select(Link& l, const Profile* h, uint32_t uid) {
  const Profile* p = h == &kRytm ? nullptr : h;
  if (h == l.held && p == l.box && (!h || uid == l.uid)) return;
  if (!l.box) rewire();   // (link 0's sender taken while it is still the platform's)
  __atomic_store_n(&l.held, h, __ATOMIC_RELAXED);
  __atomic_store_n(&l.box, p, __ATOMIC_RELAXED);
  l.presumed = false;
  s_dir_made[l.index] = false;   // (step makes the new holder's folder)
  if (h) {
    const char* was = l.state;
    l.uid = l.was_uid = uid;
    resolve(l, h, uid);   // its folder: its UID's (design 2026-11-26), else its type's last, else the type folder
    l.was = h, l.parting = l.holding = false;
    if (l.state && !l.dir[0] && l.state != was) Fs().mkdir(l.state);
  } else {
    l.uid = 0;
  }
  rewire();
  bool moved = rebase();
  log(CORE_STR("device: slot %d: %s%s%s, state in %s"), l.index, h ? h->name : "free", l.label[0] && h ? " " : "",
      l.label[0] && h ? l.label : "", l.state ? l.state : "/.rytm");
  // the box before it: its notes and transport unknown. The single-instance services reset only for the base slot, whose
  // box they serve: a box taking the other slot leaves the base box's clock and locks alone (the slot's own services were
  // reset when its last box left: release)
  if (!moved && &l == g_base) link_reset("device");
}

// Which slot each transport's messages are (in), -1 none: transport 0 is the platform's host link (the USB-C box's MIDI, or the
// emulator's TCP link), transport 1 the other box's (pi/engine/link1.h, the Teensy relay). Transport 0 goes to the presumed
// Rytm's slot 0 from boot; a hello on either claims its box's slot (attach order), a Rytm's first message the Rytm's.
static CORE_COLD void route(int t, int slot) {
  for (int k = 0; k < kLinks; ++k)
    if (k != t && s_route[k] == slot) s_route[k] = -1;   // (a box speaks on one transport: the other one's old route goes)
  s_route[t] = (int8_t)slot;
  for (Link& l : g_links) l.out = nullptr;
  for (int k = 0; k < kLinks; ++k)
    if (s_route[k] >= 0) g_links[s_route[k]].out = s_tx[k];
  rewire();
}

// usb_attach's reservations (core 0 writes them, the control core takes them in step / claim) and usb_detach's
static const Profile* volatile s_usb_want[kLinks];
static volatile uint32_t s_usb_uid[kLinks];   // with s_usb_want: the box's UID (written before it)
static volatile bool s_usb_gone[kLinks];
static volatile int8_t s_midi_slot[kLinks] = {-1, -1};   // set_midi_slot's
static inline bool own_kept(const Link& l, const Profile* p, uint32_t uid) {   // kept for box (p, uid): its own slot
  return kept(l) && l.was == p && (!uid || !l.was_uid || l.was_uid == uid);
}
static CORE_COLD bool open_for(const Link& l, const Profile* p, uint32_t uid) {   // a slot (p, uid) may take now (no other's reservation)
  const Profile* w = __atomic_load_n(&s_usb_want[l.index], __ATOMIC_ACQUIRE);
  const Profile* h = __atomic_load_n(&l.held, __ATOMIC_RELAXED);
  const bool mine = w == p && (!uid || !s_usb_uid[l.index] || s_usb_uid[l.index] == uid);
  return (!w || mine) && (!h || (l.presumed && p != &kRytm)) && (!kept(l) || own_kept(l, p, uid));
}
void set_midi_slot(int t, int s) {
  if (t >= 0 && t < kLinks) __atomic_store_n(&s_midi_slot[t], (int8_t)(s >= 0 && s < kLinks ? s : -1), __ATOMIC_RELAXED);
}
// A known UID for the box holding slot l (it had none: the presumed Rytm, a box by its hello or past its USB's timeout): its
// folder stays when it is the same (the folder `last` named), else the slot reads its own UID's (select)
static CORE_COLD void learn_uid(Link& l, uint32_t uid) {
  if (!uid || l.uid == uid || !l.held) return;
  char d[24];
  uid_dir(type_dir(l.held), uid, d, sizeof d);
  if (!strcmp(d, l.dir)) {
    l.uid = l.was_uid = uid;
    resolve(l, l.held, uid);   // (the same folder: its `last` kept, an old layout still there moved in)
    log(CORE_STR("device: slot %d: its UID %s"), l.index, d);
    return;
  }
  // another box than the folder said (`last` named another unit of its type): what its services hold came from that other
  // box's folder, so they are reset as for a box leaving (its Scope, core/generic slot_left) before the slot reads its own
  const Profile* h = l.held;
  const bool presumed = l.presumed;
  if (!presumed && g_slot_left) {
    Scope sc(l);
    g_slot_left(l.index);
  }
  select(l, h, uid);
  l.presumed = presumed;
}

CORE_COLD int usb_attach(const Profile* p, uint32_t uid) {
  if (!p) p = &kRytm;
  // a slot already reserved: this box's when the reservation is (p, uid), another box's (skipped) when not
  bool other[kLinks] = {};
  for (const Link& l : g_links) {
    const Profile* w = __atomic_load_n(&s_usb_want[l.index], __ATOMIC_ACQUIRE);
    if (!w) continue;
    if (w == p && (!uid || !s_usb_uid[l.index] || s_usb_uid[l.index] == uid)) return l.index;
    other[l.index] = true;
  }
  for (const Link& l : g_links) {
    if (other[l.index]) continue;
    const Profile* h = __atomic_load_n(&l.held, __ATOMIC_RELAXED);
    if (!(l.presumed && h == p) && !same_box(h, l.uid, p, uid)) continue;
    // its slot already (the Rytm's presumed at boot): reserved for it all the same, so usb_take confirms it (a stock Rytm
    // says no 35: her USB is her hello) and routes her MIDI
    s_usb_uid[l.index] = uid;
    const Profile* none = nullptr;
    __atomic_compare_exchange_n(&s_usb_want[l.index], &none, p, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    return l.index;
  }
  // a box of a type already here, its UID not known: it waits (decided 2026-11-26 point 4); the driver claims no stream for it
  if (!uid && slot_held_by(p) >= 0) return -1;
  // its own slot first while that is still kept for it (a box that dropped off the bus a moment and came back: it stays where
  // it was, the RA1 re-enumeration), then the lowest free one
  for (int own = 1; own >= 0; --own)
    for (const Link& l : g_links) {
      if (own && !own_kept(l, p, uid)) continue;
      if (!open_for(l, p, uid)) continue;
      s_usb_uid[l.index] = uid;
      const Profile* none = nullptr;
      if (__atomic_compare_exchange_n(&s_usb_want[l.index], &none, p, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return l.index;
    }
  return -1;
}
void usb_detach(int s) {
  if (s >= 0 && s < kLinks) __atomic_store_n(&s_usb_gone[s], true, __ATOMIC_RELEASE);
}
static CORE_COLD void usb_take() {   // (the control core: step, claim)
  for (Link& l : g_links) {
    if (__atomic_exchange_n(&s_usb_gone[l.index], false, __ATOMIC_ACQ_REL)) {
      __atomic_store_n(&s_usb_want[l.index], (const Profile*)nullptr, __ATOMIC_RELEASE);
      release(l.index);
    }
    const Profile* w = __atomic_load_n(&s_usb_want[l.index], __ATOMIC_ACQUIRE);
    if (!w) continue;
    const uint32_t uid = s_usb_uid[l.index];
    if (l.held != w) {
      if (l.held && l.presumed) release(l.index);   // (the presumed Rytm never spoke: the box's USB came first)
      if (!l.held) select(l, w, uid), log(CORE_STR("device: %s attached (USB): slot %d"), w->name, l.index);
    } else {
      learn_uid(l, uid);   // (the presumed Rytm, or a box that said hello first: its UID now)
    }
    // its MIDI: the transport the Pi's USB says is part of it (set_midi_slot); none said, a Rytm's is the host link's as ever
    // (a stock Rytm says no 35)
    if (l.held == w) {
      int t = -1;
      for (int k = 0; k < kLinks; ++k)
        if (s_midi_slot[k] == l.index && s_route[k] < 0) t = k;
      if (t < 0 && w == &kRytm && s_route[0] < 0 && s_midi_slot[0] < 0) t = 0;
      if (t >= 0) route(t, l.index);
      // no UID from its USB: asked by MIDI on its transport (design attach step 2's fallback; the presumed Rytm's too)
      for (int k = 0; k < kLinks && !l.uid; ++k)
        if (s_route[k] == l.index) ask_uid(k, w);
    }
    l.presumed = false;
    __atomic_store_n(&s_usb_want[l.index], (const Profile*)nullptr, __ATOMIC_RELEASE);
  }
}

// A transport that goes nowhere whose USB MIDI the Pi says is part of a held slot's USB device (set_midi_slot) is that box's
// MIDI: routed there, as usb_take does when the Pi said so before the slot was taken. The Pi names a box's USB MIDI only once
// its MIDI scan has made it a transport (kernel.cpp UpdateMIDI, every 250 ms beside a host link), which can come after the
// control core took the box's USB reservation; a box that says hello or a 35 claims its slot that way anyway, but a stock
// Rytm says neither, so a Rytm in slot 1 (an A4 first, or its replug) had its MIDI go nowhere: no 51 ROUTE, no 60 ROUTED.
// A slot another transport already carries keeps that route (a box speaks on one transport). The same fix as the voice line's
// #53 (unit run CK2, T521: a stock A4 on link1 had its clock dropped), which port step S7 brings: this one stands for both.
static CORE_COLD void midi_follow() {
  for (int t = 0; t < kLinks; ++t) {
    const int s = __atomic_load_n(&s_midi_slot[t], __ATOMIC_RELAXED);
    if (s < 0 || s_route[t] >= 0 || __atomic_load_n(&s_usb_want[s], __ATOMIC_ACQUIRE)) continue;   // (a reservation: usb_take's)
    const Link& l = g_links[s];
    if (!l.held || l.presumed || l.parting) continue;
    bool carried = false;
    for (int k = 0; k < kLinks; ++k) carried |= s_route[k] == s;
    if (carried) continue;
    route(t, s);
    log(CORE_STR("device: transport %d: the MIDI of slot %d's USB device (%s)"), t, s, l.held->name);
    if (!l.uid) ask_uid(t, l.held);   // (no UID from its USB: asked on its transport, as usb_take does)
  }
}

CORE_COLD int claim(const Profile* p, uint32_t uid, int hint) {
  if (!p) p = &kRytm;
  usb_take();
  if (hint >= 0 && hint < kLinks && g_links[hint].held == p) {   // the slot its transport's USB device is (two of a type: theirs)
    learn_uid(g_links[hint], uid);
    return g_links[hint].presumed = false, hint;
  }
  const int had = slot_of_box(p, uid);
  if (had >= 0) return learn_uid(g_links[had], uid), g_links[had].presumed = false, had;
  // a box of a type already here, its UID not known: it waits (decided 2026-11-26 point 4)
  if (!uid && slot_held_by(p) >= 0) {
    log(CORE_STR("device: %s: another of its type is here and its UID is not known: it waits"), p->name);
    return -1;
  }
  // the presumed Rytm never spoke: the first box to say hello is the first attached, slot 0 is its
  for (Link& l : g_links)
    if (l.presumed && p != &kRytm) release(l.index);
  // the lowest free slot; one whose box left and is still kept only for that same box; none another box's USB has just reserved
  for (int own = 1; own >= 0; --own)   // (its own slot first while that is still kept: usb_attach's)
    for (Link& l : g_links)
      if (!l.held && (!own || own_kept(l, p, uid)) && open_for(l, p, uid)) {
        select(l, p, uid);
        log(CORE_STR("device: %s attached: slot %d"), p->name, l.index);
        return l.index;
      }
  log(CORE_STR("device: %s: no slot free"), p->name);
  return -1;
}

CORE_COLD void release(int s) {
  if (s < 0 || s >= kLinks || !g_links[s].held) return;
  Link& l = g_links[s];
  const Profile* h = l.held;
  const bool quiet = l.presumed;   // (a Rytm presumed at boot never spoke: nothing of hers to reset)
  if (!quiet && g_slot_left) {   // its slot's services: clock, note routes, processor slots, screen clients (core/generic)
    Scope sc(l);
    g_slot_left(s);
  }
  select(l, nullptr);   // its folder kept for writes still queued for it
  l.parting = !quiet, l.holding = false, l.left_ms = now_ms();
  for (int t = 0; t < kLinks; ++t)
    if (s_route[t] == s) s_route[t] = -1;
  route(0, s_route[0]);   // (the senders again)
  log(CORE_STR("device: %s left slot %d"), h->name, s);
}

void rytm_on_usb(bool on) {
  if (on) {
    const int s = claim(&kRytm);
    if (s >= 0 && s_route[0] < 0) route(0, s);   // her MIDI on the host link (a stock Rytm says no 35), unless a box has it
  } else {
    release(slot_held_by(&kRytm));
  }
}

CORE_COLD void set_out(int link, void (*out)(const uint8_t*, int)) {
  if (link <= 0 || link >= kLinks) return;   // (transport 0's is the platform's to_rytm)
  rewire();   // transport 0's sender taken first, while hooks.to_rytm is still the platform's
  s_tx[link] = out;
  if (s_route[link] >= 0) g_links[s_route[link]].out = out;
  if (!out && s_route[link] >= 0) release(s_route[link]);   // its box went: its slot free again (the other box stays)
  rewire();
}

int route_of(int t) { return t >= 0 && t < kLinks ? s_route[t] : -1; }
int rytm_route(int t) {
  const int s = route_of(t);
  if (s < 0) return t == 0 ? rytm_home() : -1;
  return rytm_at(s) ? s : -1;
}

// A hello's profile when the box may have a slot (known, this protocol); null: its answer is kUnknown / kBadProto
static CORE_COLD const Profile* hello_profile(const uint8_t* d, int len) {
  if (len < 10 || d[5] != 1 || d[8] != kProto) return nullptr;
  return by_id((uint16_t)(d[6] << 7 | d[7]));
}

CORE_COLD int slot_of(int t, const uint8_t* d, int len) {
  if (t < 0 || t >= kLinks) t = 0;
  const int r = s_route[t];
  if (!d || len < 6) return r;
  if (r >= 0 && d[4] != kCmdHello && d[4] != 0x35) {   // (every other message of a slot's box: two compares, and the presumed test)
    if (g_links[r].presumed && is_sidecar(d, len)) g_links[r].presumed = false;   // the presumed Rytm spoke: slot 0 is hers
    return r;
  }
  if (!s_tx[0] && hooks.to_rytm && hooks.to_rytm != filtered_out) s_tx[0] = hooks.to_rytm;
  if (!is_sidecar(d, len)) return r;
  if (d[4] == kCmdHello) {
    const Profile* p = hello_profile(d, len);
    if (!p) return -1;   // (core::gen::sysex_link answers kUnknown / kBadProto)
    if (r >= 0 && g_links[r].held == p) return r;   // (its hello again)
    if (r >= 0 && g_links[r].held && !g_links[r].presumed) release(r);   // another box on this transport now: the one before left
    const int s = claim(p, 0, s_midi_slot[t]);
    if (s >= 0) route(t, s);
    else if (slot_held_by(p) >= 0) ask_uid(t, p);   // (one of its type here: its UID says whether it is another, or it waits)
    return s;
  }
  if (d[4] != 0x35) return r;   // (a transport that goes nowhere: only a hello or a Rytm's 35 gives it a slot)
  // a Rytm's 35, her hello (a remote-UI box's slot keeps its own: translate drops a 35 from it)
  if (r >= 0 && (g_links[r].held == &kRytm || (g_links[r].box && (g_links[r].box->features & kRemoteUi)))) {
    if (g_links[r].presumed) g_links[r].presumed = false;
    return r;
  }
  if (r >= 0) release(r);   // a Rytm on this transport now: the box before it left
  const int s = claim(&kRytm, 0, s_midi_slot[t]);
  if (s >= 0) route(t, s);
  else if (slot_held_by(&kRytm) >= 0) ask_uid(t, &kRytm);
  return s;
}

CORE_COLD void transport_gone(int t) {   // (the host link's USB MIDI removed: its box left, the transport goes nowhere)
  if (t < 0 || t >= kLinks || s_route[t] < 0) return;
  release(s_route[t]);
}

// ---- the MIDI RPC DeviceUID (device.h): the fallback when a box's USB did not give its UID
bool (*g_frozen)(int slot) = nullptr;
static struct Ask { const Profile* p; uint32_t since, last; bool on; } s_ask[kLinks];
static uint16_t s_seq = 0x0100;
static const uint8_t kRpcHead[6] = {0xF0, 0x00, 0x20, 0x3C, 0x10, 0x00};
CORE_COLD int uid_request(uint16_t seq, uint8_t* m) {
  const uint8_t msg[5] = {(uint8_t)(seq >> 8), (uint8_t)seq, 0, 0, 0x03};
  int n = 0;
  for (uint8_t b : kRpcHead) m[n++] = b;
  uint8_t top = 0;
  for (int k = 0; k < 5; ++k) top |= (uint8_t)((msg[k] >> 7) << (6 - k));
  m[n++] = top;
  for (int k = 0; k < 5; ++k) m[n++] = msg[k] & 0x7f;
  m[n++] = 0xF7;
  return n;
}
CORE_COLD bool uid_answer(const uint8_t* d, int len, uint32_t* uid) {
  // only the RPC's own framing (F0 00 20 3C 10 00, as uid_request sends): a box's dumps (07 the Rytm's, others' ids) and
  // analoghealth's 7D never decode to an 0x83 here
  if (len < 8 || d[0] != 0xF0 || d[1] != 0x00 || d[2] != 0x20 || d[3] != 0x3C || d[4] != 0x10 || d[5] != 0x00 || d[len - 1] != 0xF7)
    return false;
  uint8_t m[16];
  int n = 0;
  for (int i = 6; i < len - 1 && n < (int)sizeof m; i += 8)   // 8-to-7: a group's top bits first, then up to 7 bytes
    for (int k = 0; k < 7 && i + 1 + k < len - 1 && n < (int)sizeof m; ++k)
      m[n++] = (uint8_t)(d[i + 1 + k] | (d[i] & (0x40 >> k) ? 0x80 : 0));
  if (n < 9 || m[4] != 0x83) return false;
  *uid = (uint32_t)m[5] << 24 | (uint32_t)m[6] << 16 | (uint32_t)m[7] << 8 | m[8];
  return *uid != 0;
}
CORE_COLD void ask_uid(int t, const Profile* p) {
  if (t < 0 || t >= kLinks || s_ask[t].on) return;
  s_ask[t] = Ask{p ? p : &kRytm, now_ms(), 0, true};
  s_ask[t].last = s_ask[t].since - kAskMs;   // (the first ask at the next pass)
  log(CORE_STR("device: transport %d: %s's UID asked by MIDI (its USB gave none)"), t, s_ask[t].p->name);
}
bool asking(int t) { return t >= 0 && t < kLinks && s_ask[t].on; }
static CORE_COLD void ask_step() {
  for (int t = 0; t < kLinks; ++t) {
    Ask& a = s_ask[t];
    if (!a.on) continue;
    const uint32_t now = now_ms();
    const int s = s_route[t] >= 0 ? s_route[t] : s_midi_slot[t];
    if (now - a.since >= kAskForMs) {
      a.on = false;
      log(CORE_STR("device: transport %d: no UID answer in %u ms: %s"), t, (unsigned)kAskForMs,
          s >= 0 && g_links[s].held ? "its type's last folder" : "it waits");
      continue;
    }
    if (now - a.last < kAskMs) continue;
    a.last = now;
    if (g_frozen && g_frozen(s)) continue;   // never MIDI to a frozen box (nor while the Pi says hold off: usbmidi=os)
    void (*out)(const uint8_t*, int) = tx(t);
    if (!out) continue;
    uint8_t m[16];
    out(m, uid_request(s_seq++ & 0x3fff, m));
  }
}
// An answer on transport t: the slot it goes to learns its UID, or (a box that waited) one is claimed for it now
CORE_COLD bool take_answer(int t, const uint8_t* d, int len) {
  if (t < 0 || t >= kLinks) t = 0;
  uint32_t uid;
  if (!uid_answer(d, len, &uid)) return false;
  Ask& a = s_ask[t];
  const Profile* p = a.on ? a.p : nullptr;
  a.on = false;
  const int r = s_route[t];
  if (r >= 0 && g_links[r].held) {
    log(CORE_STR("device: transport %d: its box's UID by MIDI"), t);
    learn_uid(g_links[r], uid);
  } else if (p) {
    const int s = claim(p, uid, s_midi_slot[t]);
    if (s >= 0) route(t, s);
  }
  return true;
}

CORE_COLD void reset() {
  rewire();   // (the platform's sender taken, if it is not yet)
  void (*plat)(const uint8_t*, int) = s_tx[0];
  g_cur = g_base = &g_links[0], g_depth = 0, s_card_link = -1, g_web_link = 0;
  s_route[0] = 0, s_route[1] = -1;
  void (*left)(int) = g_slot_left;
  g_slot_left = nullptr;   // (a test's reset: nothing to tell the services)
  for (Link& l : g_links)
    select(l, nullptr), l.state = nullptr, l.was = nullptr, l.parting = l.holding = false, l.out = nullptr, l.uid = l.was_uid = 0,
                        l.dir[0] = l.label[0] = 0;
  select(g_links[0], &kRytm), g_links[0].presumed = true;   // (as at boot)
  g_slot_left = left;
  for (Link& l : g_links) l.out = nullptr;
  s_tx[0] = s_tx[1] = nullptr;
  for (int k = 0; k < kLinks; ++k) s_usb_want[k] = nullptr, s_usb_uid[k] = 0, s_usb_gone[k] = false, s_midi_slot[k] = -1, s_ask[k].on = false;
  hooks.to_rytm = plat;          // back to the platform's sender (taken again: a test may set another)
}

CORE_COLD bool add(const Profile* p) {
  if (!p || p->voices < 1 || p->voices > kVoices || p->params > kMaxParams || s_n >= kMax) return false;
  for (int k = 0; k < kMaxParams; ++k)
    if (p->map[k] >= p->params) return false;
  for (int k = 0; k < s_n; ++k)
    if (s_list[k]->id == p->id) return false;
  s_list[s_n++] = p;
  return true;
}

void (*tx(int t))(const uint8_t*, int) { return t >= 0 && t < kLinks ? (t == 0 && !s_tx[0] ? hooks.to_rytm : s_tx[t]) : nullptr; }

// A hello's answer: kOk when slot_of claimed this slot for it (else core::gen::sysex_link answered it, with hello_status)
uint8_t hello_status(const uint8_t* d, int len) {
  if (len < 10 || d[5] != 1) return kUnknown;
  const Profile* p = by_id((uint16_t)(d[6] << 7 | d[7]));
  return !p ? kUnknown : d[8] != kProto ? kBadProto : kWait;
}

CORE_COLD void hello(Link& l, const uint8_t* d, int len) {
  if (len < 10 || d[5] != 1) return;
  int id = d[6] << 7 | d[7];
  const Profile* p = by_id((uint16_t)id);
  uint8_t st = p && d[8] == kProto && l.held == p ? kOk : hello_status(d, len);
  if (st != kOk) log(CORE_STR("device: hello from id %d proto %d on slot %d: %d"), id, d[8], l.index, st);
  const uint8_t a[10] = {0xF0, 0x7D, 0x52, 0x54, kCmdHello, 1, d[6], d[7], st, 0xF7};
  void (*out)(const uint8_t*, int) = l.out ? l.out : l.index == 0 ? hooks.to_rytm : nullptr;   // the answer is never filtered
  if (out) out(a, (int)sizeof a);
}

// The table's translation: the box's message into the engine's 0x04 / 0x03 (P1..P16, the sound tag) or 0x11.
static CORE_COLD int table(const Profile& p, const uint8_t* d, int len, uint8_t* m) {
  if (len < 7 || d[1] != p.head[0] || d[2] != p.head[1] || d[3] != p.head[2]) return 0;
  int cmd = d[4], track = d[5];
  if (track >= p.voices) return 0;
  if (cmd == p.cmd_note_off) {
    if (len != 7) return 0;
    const uint8_t off[7] = {0xF0, 0x7D, 0x52, 0x54, 0x11, (uint8_t)track, 0xF7};
    memcpy(m, off, 7);
    return 7;
  }
  bool trig = cmd == p.cmd_trig;
  if (!trig && cmd != p.cmd_params) return 0;
  int from = trig ? 8 : 6;
  if (len != from + 2 * p.params + 1) return 0;
  int n = 0;
  m[n++] = 0xF0, m[n++] = 0x7D, m[n++] = 0x52, m[n++] = 0x54;
  m[n++] = trig ? 0x04 : 0x03;
  m[n++] = (uint8_t)(p.machine | track);
  if (trig) m[n++] = d[6], m[n++] = d[7];
  for (int k = 0; k < kMaxParams; ++k) {
    int s = p.map[k];
    m[n++] = s >= 0 ? d[from + 2 * s] : p.fixed[k];
    m[n++] = s >= 0 ? d[from + 2 * s + 1] : 0;
  }
  m[n++] = (p.sound_tag >> 7) & 0x7f;
  m[n++] = p.sound_tag & 0x7f;
  m[n++] = 0xF7;
  return n;
}

CORE_COLD bool translate(Link& l, const uint8_t*& d, int& len, uint8_t* m) {
  if (len < 5 || d[len - 1] != 0xF7) return ++l.dropped, false;
  if (is_sidecar(d, len) && d[4] == kCmdHello) return hello(l, d, len), false;
  if (is_sidecar(d, len) && d[4] == 0x36 && (l.box->features & kRemoteUi) && len <= kMaxMessage) {   // a box's screen says hello: 35 is the Rytm's, and asks for /.rytm
    memcpy(m, d, (size_t)len);
    m[4] = 0x35;
    d = m;
    return true;
  }
  if (is_sidecar(d, len) && d[4] == 0x35) return ++l.dropped, false;   // (a Rytm's: slot_of gave its transport slot 0 first)
  if (is_sidecar(d, len) && (l.box->in_allow[(d[4] & 0x7f) >> 5] >> (d[4] & 31) & 1)) {
    bool voiced = d[4] == 0x03 || d[4] == 0x04 || d[4] == 0x11;
    if (voiced && (d[5] & 7) >= l.box->voices) return ++l.dropped, false;
    return true;
  }
  int n = l.box->translate ? l.box->translate(*l.box, d, len, m) : table(*l.box, d, len, m);
  if (n <= 0) return ++l.dropped, false;
  d = m, len = n;
  return true;
}

}  // namespace device

}  // namespace core
