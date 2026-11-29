// core/screen/screen.cpp - see screen.h. The frame transport (tiles, text slots, commit), the splash, the popup and the
// pairing modal follow core/ui/remote.cpp's, which they were taken from.
#include "screen/screen.h"

#include <string.h>

#include "device/device.h"
#include "hooks.h"
#include "kv/link.h"
#include "platform.h"
#include "version.h"

namespace core {
namespace screen {
using namespace ui;

namespace {
enum : uint8_t {
  kMode = 0x30, kKey = 0x31, kEnc = 0x32, kMask = 0x37, kRect = 0x38, kCommit = 0x39, kOpen = 0x3A, kAlive = 0x3C,
  kText = 0x3D, kTextClear = 0x3E, kHello = 0x35, kSplash = 0x36,
};
constexpr uint8_t kCatchKeys[] = {0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x84,   // LEFT RIGHT UP DOWN YES NO PAGE
                                  0x30, 0x31, 0x32, 0x33, 0x34, 0x35,         // TRIG SRC SMPL FLTR AMP LFO
                                  0x10, 0xB0, 0xB4, 0xB5, 0xB1, 0x81, 0x82,   // FX GLOBAL SAMPLER PLAYMODE QPER SONG CHAIN
                                  0x86};                                      // TRK
constexpr uint8_t kKeyPushA = 0x70;
constexpr uint32_t kTickMs = 25, kAliveMs = 250;
constexpr uint32_t kSplashMs = 3000, kSplashStepMs = 100;
constexpr int kSplashMinUp = 60;   // 3 s of the Rytm's 50 ms ticks
constexpr uint32_t kHelloOpenMs = 600;
constexpr uint8_t kSplashTicks = 64;
constexpr uint32_t kPopupMs = 800, kSplashTicksMax = 127, kPopupWindowMs = 6000, kPopupAliveMs = 500;
constexpr int kModalX = 24, kModalY = 16, kModalW = 80, kModalH = 32;
constexpr int kSlotModal = kTextSlots - 2, kSlotFree = 32;
constexpr RFont kRBold = {7, 10, 0, 7};

struct S {
  const Client* client;
  const Client* reg[kMaxClients];   // the registered clients (the stack's), by id
  uint8_t top = kNone;               // the stack's top client (kNone: a box-drawn page or nothing)
  uint16_t opened_mask;              // clients given opened(true) and not yet opened(false)
  bool stack;                        // the box's hello said caps bit 4
  uint8_t keys_table, keys_ver;      // 1B
  bool open, sent_valid, mask_valid, dirty, clock_set;
  uint32_t open_ms, now_ms, last_draw, last_tx;
  int caps;
  bool caps36, greeted;
  bool splash, splash_clock;
  uint32_t splash_t0;
  bool popup, popup_over, popup_clock, modal_shown;
  int modal_key = -1;
  uint32_t popup_t0, popup_ms, popup_36, popup_last, popups, status_popups;
  char popup_l1[kTextLen + 1], popup_l2[kTextLen + 1];
  char ip[20];
  uint8_t seq;
  uint8_t mask[kMaskBytes];
  Stats st;
  StackStats sst;
  Canvas work, sent;   // the frame being drawn; what the box's shadow holds
};
// One instance a slot (S8h, design section 6): each box its own screen, stack, registered clients, hello, splash and popups.
// Everything below reads the slot in hand's (device::cur(): the box whose message it is, g_base outside any Scope).
S g_screen[device::kLinks];
S& me() {
  const int k = device::cur().index;
  return g_screen[k < device::kLinks ? k : 0];
}
// f once for each slot, in that slot's Scope (its messages to its own box, its clients' callbacks run as that box's)
template <class F> void each_slot(F f) {
  for (int k = 0; k < device::kLinks; ++k) {
    device::Scope sc(device::g_links[k]);
    f();
  }
}

// the client drawing now: with the stack the top one, else set_client's
const Client* cur() {
  const S& s = me();
  return s.stack ? (s.top < kMaxClients ? s.reg[s.top] : nullptr) : s.client;
}

void send(const uint8_t* m, int n) {
  S& s = me();
  to_rytm(m, n);
  s.st.bytes += (uint32_t)n;
}
int head(uint8_t* m, uint8_t cmd) {
  m[0] = 0xF0, m[1] = 0x7D, m[2] = 0x52, m[3] = 0x54, m[4] = cmd, m[5] = 1;
  return 6;
}
void send_short(uint8_t cmd, const uint8_t* b, int nb) {
  uint8_t m[8 + kMaskBytes];
  int n = head(m, cmd);
  for (int i = 0; i < nb; ++i) m[n++] = b[i] & 0x7F;
  m[n++] = 0xF7;
  send(m, n);
}
// 38: tile columns c0..c0+nc-1 of framebuffer page p, column-major, 7 -> 8 packed
void send_rect(int c0, int p, int nc) {
  S& s = me();
  uint8_t raw[8 * kTileCols], m[16 + 8 * kTileCols + kTileCols * 8 / 7 + 2];
  int nr = 0;
  for (int x = c0 * 8; x < (c0 + nc) * 8; ++x) raw[nr++] = s.work.fb[p + 8 * x];
  int n = head(m, kRect);
  m[n++] = s.seq, m[n++] = (uint8_t)c0, m[n++] = (uint8_t)p, m[n++] = (uint8_t)nc, m[n++] = 1;
  for (int i = 0; i < nr; i += 7) {
    int g = nr - i < 7 ? nr - i : 7;
    uint8_t hi = 0;
    for (int j = 0; j < g; ++j) hi |= (uint8_t)((raw[i + j] >> 7) << j);
    m[n++] = hi;
    for (int j = 0; j < g; ++j) m[n++] = raw[i + j] & 0x7F;
  }
  m[n++] = 0xF7;
  send(m, n);
}
void send_text(int i) {
  S& s = me();
  const TextItem& t = s.work.txt[i];
  uint8_t m[16 + kTextLen];
  int n = head(m, kText);
  m[n++] = s.seq, m[n++] = (uint8_t)i, m[n++] = t.x & 0x7F, m[n++] = t.y & 0x3F, m[n++] = t.font & 0x7F;
  m[n++] = t.flags & 0x7F;
  for (const char* c = t.s; *c; ++c) m[n++] = (uint8_t)*c & 0x7F;
  m[n++] = 0xF7;
  send(m, n);
}
void send_part(const uint32_t tiles[4], uint64_t texts, bool clear_first) {
  S& s = me();
  s.seq = (uint8_t)((s.seq + 1) & 0x7F);
  if (clear_first) {
    uint8_t b = s.seq;
    send_short(kTextClear, &b, 1);
  }
  for (int pg = 0; pg < kTilePages; ++pg)
    for (int c = 0; c < kTileCols;) {
      int t = pg * kTileCols + c;
      if (!(tiles[t >> 5] >> (t & 31) & 1)) { ++c; continue; }
      int c0 = c;
      while (c < kTileCols && (tiles[(pg * kTileCols + c) >> 5] >> ((pg * kTileCols + c) & 31) & 1)) ++c;
      send_rect(c0, pg, c - c0);
    }
  for (int i = 0; i < kTextSlots; ++i)
    if (texts >> i & 1) send_text(i);
  uint8_t b = s.seq;
  send_short(kCommit, &b, 1);
  s.st.frames++;
}
// s.work -> the Rytm: the changed tiles and text slots (all of them when the Rytm's shadow is unknown), one commit
void flush(uint32_t ms) {
  S& s = me();
  uint32_t mask[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
  uint64_t texts = 0;
  int tiles = s.sent_valid ? s.work.diff_tiles(s.sent, mask) : kTiles;
  int ntext = s.sent_valid ? s.work.diff_text(s.sent, &texts) : 0;
  if (!s.sent_valid)
    for (int i = 0; i < kTextSlots; ++i)
      if (s.work.txt[i].s[0]) texts |= 1ull << i, ++ntext;
  if (tiles || ntext) {
    send_part(mask, texts, !s.sent_valid);
    s.last_tx = ms;
    s.st.tiles += (uint32_t)tiles;
  }
  s.sent = s.work;
  s.sent_valid = true;
}
void send_mask() {
  S& s = me();
  uint8_t b[kMaskBytes] = {};
  if (cur() && cur()->mask) {
    memcpy(b, cur()->mask, sizeof b);
  } else {
    for (uint8_t k : kCatchKeys) b[3 + k / 7] |= (uint8_t)(1u << (k % 7));
    for (int e = 0; e < 9; ++e) {   // A..H and LEVEL, with their pushes
      int k = kKeyPushA + e;
      b[e / 7] |= (uint8_t)(1u << (e % 7));
      b[3 + k / 7] |= (uint8_t)(1u << (k % 7));
    }
  }
  if (s.mask_valid && !memcmp(b, s.mask, sizeof b)) return;
  int n = sizeof b;
  while (n > 3 && !b[n - 1]) --n;
  send_short(kMask, b, n);
  memcpy(s.mask, b, sizeof b);
  s.mask_valid = true;
}

void title(Canvas& c) {
  c.put_text(0, kRSmall, 2, 1, "SIDECAR");
  c.hline(0, kW - 1, 8);
}
void splash_draw(Canvas& c, uint32_t t) {
  S& s = me();
  c.clear();
  title(c);
  c.put_text(kSlotFree, kRBold, 64, 19, "CONNECTED", kAlignCentre);
  char b[kTextLen + 1];
  sniprintf(b, sizeof b, "%s", s.ip[0] ? s.ip : "USB AUDIO+MIDI");
  c.put_text(kSlotFree + 1, kRSmall, 64, 36, b, kAlignCentre);
  sniprintf(b, sizeof b, "ENGINE %s", SIDECAR_VERSION);
  c.put_text(kSlotFree + 2, kRSmall, 64, 44, b, kAlignCentre);
  int w = t >= kSplashMs ? 0 : (int)((kSplashMs - t) * 124 / kSplashMs);
  if (w > 0) c.hline(2, 2 + w - 1, 56);
}
void splash_tick(uint32_t ms) {
  S& s = me();
  bool first = !s.splash_clock;
  if (first) s.splash_clock = true, s.splash_t0 = ms, s.last_draw = ms - kSplashStepMs;
  uint32_t t = ms - s.splash_t0;
  if (t >= kSplashMs) {
    uint8_t b = 0;
    send_short(kSplash, &b, 1);
    s.splash = false;
    s.sent_valid = false;
    return;
  }
  if (!first && ms - s.last_draw < kSplashStepMs) return;
  s.last_draw = ms;
  splash_draw(s.work, t);
  flush(ms);
  if (first) {
    uint8_t b = kSplashTicks;
    send_short(kSplash, &b, 1);
    s.st.splashes++;
  }
}
void popup_draw(Canvas& c) {
  S& s = me();
  c.clear();
  title(c);
  c.rect(Rect{4, 16, 120, 32}, kOn);
  c.rect(Rect{6, 18, 116, 28}, kOn);
  c.put_text(kSlotFree, kRSmall, 64, s.popup_l2[0] ? 23 : 29, s.popup_l1, kAlignCentre);
  if (s.popup_l2[0]) c.put_text(kSlotFree + 1, kRSmall, 64, 34, s.popup_l2, kAlignCentre);
}
void modal_draw(Canvas& c) {
  S& s = me();
  for (int i = 0; i < kTextSlots; ++i) {   // the client's text under the box: blanked while it is up
    if (!c.txt[i].s[0] || i == kSlotModal || i == kSlotModal + 1) continue;
    int y = c.txt[i].y;
    if (y + 6 <= kModalY || y >= kModalY + kModalH) continue;
    int w = (int)strlen(c.txt[i].s) * 5, x = text_left(c.txt[i], w);
    if (x + w <= kModalX || x >= kModalX + kModalW) continue;
    c.put_text(i, kRSmall, 0, 0, nullptr);
  }
  c.fill(Rect{kModalX + 1, kModalY + 1, kModalW - 2, kModalH - 2}, kOff);
  c.rect(Rect{kModalX, kModalY, kModalW, kModalH}, kOn);
  c.rect(Rect{kModalX + 2, kModalY + 2, kModalW - 4, kModalH - 4}, kOn);
  c.put_text(kSlotModal, kRSmall, 64, s.popup_l2[0] ? 23 : 29, s.popup_l1, kAlignCentre);
  c.put_text(kSlotModal + 1, kRSmall, 64, 34, s.popup_l2[0] ? s.popup_l2 : nullptr, kAlignCentre);
}
bool modal_tick(uint32_t ms) {
  S& s = me();
  if (!s.popup || !s.popup_over) return false;
  if (!s.popup_clock) s.popup_clock = true, s.popup_t0 = ms, ++s.popups;
  if (ms - s.popup_t0 < (s.popup_ms ? s.popup_ms : kPopupMs)) return true;
  s.popup = false, s.popup_clock = false;
  return false;
}
void popup_hold(uint32_t ms, uint32_t left) {
  S& s = me();
  uint32_t ticks = left / 50 + 4;
  uint8_t b = (uint8_t)(ticks < kSplashTicksMax ? ticks : kSplashTicksMax);
  send_short(kSplash, &b, 1);
  s.popup_36 = ms, s.last_tx = ms;
}
void popup_key_closed() {
  S& s = me();
  if (s.open || !s.popup || !s.popup_over || !s.popup_clock) return;
  s.popup = false, s.popup_clock = false;
  s.sent_valid = false;
}
void popup_tick(uint32_t ms) {
  S& s = me();
  const uint32_t hold = s.popup_ms ? s.popup_ms : kPopupMs;
  if (!s.popup_clock) {
    s.popup_clock = true, s.popup_t0 = ms;
    popup_draw(s.work);
    s.sent_valid = false;
    flush(ms);
    popup_hold(ms, hold);
    ++s.popups;
    if (!s.popup_over) ++s.status_popups;
    return;
  }
  if (ms - s.popup_t0 < hold) {
    if (ms - s.popup_36 >= kPopupWindowMs) popup_hold(ms, hold - (ms - s.popup_t0));
    else if (ms - s.last_tx >= kPopupAliveMs) send_short(kAlive, nullptr, 0), s.last_tx = ms;
    return;
  }
  uint8_t b = 0;
  send_short(kSplash, &b, 1);
  s.popup = false;
  s.sent_valid = false;
}
void frame(uint32_t ms) {
  S& s = me();
  s.work.clear();
  s.work.clear_text();
  if (cur() && cur()->draw) cur()->draw(s.work, ms);
  bool on = modal_tick(ms);
  if (on) modal_draw(s.work);
  s.modal_shown = on;
  send_mask();
  flush(ms);
}
void close_page() {
  S& s = me();
  if (s.open) s.st.closes++;
  s.open = false;
  if (s.client && s.client->opened) s.client->opened(false, 0);
}
// 51 <op> <body>: the stack's own messages to the box
void send_store(uint8_t op, const uint8_t* b, int nb) {
  uint8_t m[8 + 2 + kMaxClients * (1 + kNameLen)];
  int n = 0;
  m[n++] = 0xF0, m[n++] = 0x7D, m[n++] = 0x52, m[n++] = 0x54, m[n++] = 0x51, m[n++] = 1, m[n++] = op;
  for (int i = 0; i < nb; ++i) m[n++] = b[i] & 0x7F;
  m[n++] = 0xF7;
  send(m, n);
}
// 58 SCRCLIENTS <seq | 7F> <n> {<id> <name 8>}
void send_list(uint8_t seq) {
  S& s = me();
  uint8_t b[2 + kMaxClients * (1 + kNameLen)];
  int n = 2, k = 0;
  for (int id = 0; id < kMaxClients; ++id) {
    if (!s.reg[id]) continue;
    b[n++] = (uint8_t)id;
    const char* nm = s.reg[id]->name ? s.reg[id]->name : "";
    for (int i = 0; i < kNameLen; ++i) {
      char c = *nm ? *nm++ : ' ';
      if (c >= 'a' && c <= 'z') c = (char)(c - 32);
      b[n++] = (uint8_t)(c >= 0x20 && c < 0x7F ? c : '?');
    }
    ++k;
  }
  b[0] = seq, b[1] = (uint8_t)k;
  send_store(0x58, b, n);
  s.sst.lists++;
}
void list_changed() {
  S& s = me();
  if (s.stack && s.greeted) send_list(kNone);
}
void close_client(int id) {   // its entry left the box's stack (or the box's session ended)
  S& s = me();
  uint16_t bit = (uint16_t)(1u << id);
  if (id == s.top) s.top = kNone, s.open = false, s.st.closes++;
  if (!(s.opened_mask & bit)) return;
  s.opened_mask &= (uint16_t)~bit;
  if (s.reg[id] && s.reg[id]->opened) s.reg[id]->opened(false, 0);
}
void set_top(uint8_t id) {
  S& s = me();
  const Client* c = id < kMaxClients ? s.reg[id] : nullptr;
  if (!c) id = kNone;
  if (id != s.top && s.top < kMaxClients && s.reg[s.top] && s.reg[s.top]->shown) s.reg[s.top]->shown(false);
  bool was = s.open;
  s.top = id;
  s.sst.tops++;
  if (!c) {   // a box-drawn page or nothing on top: the Pi draws nothing
    if (was) s.st.closes++;
    s.open = false;
    return;
  }
  // a new top (or the same one again, after a resync): its whole frame and its mask
  if (!was) s.st.opens++;
  s.open = true, s.open_ms = s.now_ms;
  s.sent_valid = false, s.mask_valid = false, s.clock_set = false, s.dirty = true;
  s.splash = false, s.popup = s.popup && s.popup_over, s.popup_clock = false;
  uint16_t bit = (uint16_t)(1u << id);
  if (!(s.opened_mask & bit)) {
    s.opened_mask |= bit;
    if (c->opened) c->opened(true, 0);
  }
  if (c->shown) c->shown(true);
}
// a hello: the box's session starts again; with the stack every client is closed (the box sends its stack again)
void stack_hello(bool stack) {
  S& s = me();
  for (int id = 0; id < kMaxClients; ++id) close_client(id);
  s.top = kNone;
  s.stack = stack;
}
}  // namespace

void set_client(const Client* c) {
  S& s = me();
  if (s.client && s.client != c) unregister_client(s.client);
  s.client = c;
  if (c) register_client(c);
  s.dirty = true, s.mask_valid = false;
}
int register_client(const Client* c) {
  S& s = me();
  if (!c) return -1;
  int fr = -1;
  for (int id = 0; id < kMaxClients; ++id) {
    if (s.reg[id] == c) return id;
    if (!s.reg[id] && fr < 0) fr = id;
  }
  if (fr < 0) return -1;
  s.reg[fr] = c;
  list_changed();
  return fr;
}
int register_client_at(int slot, const Client* c) {
  if (slot < 0 || slot >= device::kLinks) return -1;
  device::Scope sc(device::g_links[slot]);
  return register_client(c);
}
void unregister_client(const Client* c) {
  S& s = me();
  for (int id = 0; id < kMaxClients; ++id) {
    if (!c || s.reg[id] != c) continue;
    close_client(id);
    s.reg[id] = nullptr;
    list_changed();
  }
}
bool stack() { return me().stack; }
int top() { return me().top; }
uint8_t box_keys() { return me().keys_table; }
bool want(const Client* c, bool on) {
  S& s = me();
  if (!s.stack) return false;
  for (int id = 0; id < kMaxClients; ++id) {
    if (!c || s.reg[id] != c) continue;
    uint8_t b[2] = {(uint8_t)id, (uint8_t)(on ? 1 : 0)};
    send_store(0x5A, b, 2);
    s.sst.wants++;
    return true;
  }
  return false;
}
bool attach() { return kv::link::on_ops(0x18, 0x1B, store_op); }
namespace {
PiDisplayFn g_pi_display = nullptr;
// 19 / 1A for the Pi display: the box's own stack left alone
void on_pi_display(uint8_t id, bool open) {
  S& s = me();
  s.sst.pi_display++;
  if (g_pi_display && id < kMaxClients && s.reg[id]) g_pi_display(s.reg[id], open);
}
}  // namespace
void set_pi_display(PiDisplayFn f) { g_pi_display = f; }
bool is_stack_op(uint8_t op) { return op >= 0x18 && op <= 0x1B; }
bool store_op(const uint8_t* m, int n) {
  S& s = me();
  if (n < 8 || m[4] != 0x51 || m[5] != 1 || m[n - 1] != 0xF7 || !is_stack_op(m[6])) return false;
  const uint8_t* b = m + 7;
  int nb = n - 8;
  switch (m[6]) {
    case 0x18:   // SCRLIST <seq>
      if (nb != 1) break;
      send_list(b[0]);
      return true;
    case 0x19:   // SCRTOP <id | 7F> [<flags>]
      if (nb < 1 || nb > 2 || (b[0] >= kMaxClients && b[0] != kNone)) break;
      if (nb == 2 && (b[1] & kOnPiDisplay)) { if (b[0] != kNone) on_pi_display(b[0], true); else s.sst.pi_display++; return true; }
      set_top(b[0]);
      return true;
    case 0x1A:   // SCRCLOSED <id> [<flags>]
      if (nb < 1 || nb > 2 || b[0] >= kMaxClients) break;
      if (nb == 2 && (b[1] & kOnPiDisplay)) { on_pi_display(b[0], false); return true; }
      close_client(b[0]);
      s.sst.closed++;
      return true;
    case 0x1B:   // SCRKEYS <box type> <table version>
      if (nb != 2) break;
      s.keys_table = b[0], s.keys_ver = b[1];
      return true;
  }
  s.sst.bad++;
  return false;
}
const Client* client() { return cur(); }
void request(bool on) {
  S& s = me();
  if (s.stack) {   // the stack's box: the Pi never sends 3A, set_client's client asks through 5A
    if (s.client) want(s.client, on);
    return;
  }
  uint8_t b[2] = {0, (uint8_t)(on ? 1 : 0)};
  send_short(kOpen, b, 2);
}
void redraw() { me().dirty = true; }
bool open() { return me().open; }
int caps() { return me().caps; }
uint32_t hellos() { return me().st.hellos; }
bool greeted() { return me().greeted; }
void set_address(const char* ip) {   // the Pi's: every box's splash
  for (S& s : g_screen) sniprintf(s.ip, sizeof s.ip, "%s", ip ? ip : "");
}

namespace {
bool popup_one(const char* l1, const char* l2, uint32_t hold_ms, bool over) {
  S& s = me();
  if (!s.caps36) return false;
  if (!over && (s.open || s.splash)) return false;
  if (!over && s.popup && s.popup_over) return false;
  uint32_t ms = now_ms();
  if (s.popup && s.popups && !strcmp(s.popup_l1, l1 ? l1 : "") && ms - s.popup_last < 2000) return true;
  sniprintf(s.popup_l1, sizeof s.popup_l1, "%s", l1 ? l1 : "");
  sniprintf(s.popup_l2, sizeof s.popup_l2, "%s", l2 ? l2 : "");
  s.popup_ms = hold_ms > kPopupMaxMs ? kPopupMaxMs : hold_ms;
  s.popup = true, s.popup_over = over, s.popup_clock = false, s.popup_last = ms;
  return true;
}
void popup_end_one() {
  S& s = me();
  if (!s.popup) return;
  if (!s.popup_clock) { s.popup = false; return; }
  s.popup_ms = 1;
  s.popup_t0 = now_ms() - 2;
}
}  // namespace
// A Pi-wide popup (over: the pairing code) goes to every box's screen, design section 3; a box's own to its screen only
bool popup(const char* l1, const char* l2, uint32_t hold_ms, bool over) {
  if (!over) return popup_one(l1, l2, hold_ms, false);
  bool any = false;
  each_slot([&] { any = popup_one(l1, l2, hold_ms, true) || any; });
  return any;
}
void popup_end() { each_slot(popup_end_one); }
uint32_t popups() { return me().popups; }
uint32_t status_popups() { return me().status_popups; }

bool sysex(const uint8_t* d, int len) {
  S& s = me();
  if (len < 6 || d[0] != 0xF0 || d[1] != 0x7D || d[2] != 0x52 || d[3] != 0x54 || d[4] < 0x30 || d[4] > 0x3F) return false;
  if (len < 7 || d[5] != 1 || d[len - 1] != 0xF7) { s.st.bad++; return true; }
  const uint8_t* b = d + 6;
  int n = len - 7;
  switch (d[4]) {
    case kMode:
      if (n < 3) break;
      if (s.stack) {   // the stack's box: the top client comes from 19, its 30s are counted only
        s.sst.mode_ignored++;
        return true;
      }
      if (b[1]) {
        if (!s.client) {   // no client: nothing to show, the Rytm's stock screen back
          request(false);
          return true;
        }
        if (!s.open) s.st.opens++;
        s.open = true, s.open_ms = s.now_ms;
        s.sent_valid = false, s.mask_valid = false, s.clock_set = false, s.dirty = true;
        s.splash = false, s.popup = s.popup && s.popup_over, s.popup_clock = false;
        if (s.client->opened) s.client->opened(true, b[0]);
      } else {
        close_page();
      }
      return true;
    case kKey:
      if (n < 3) break;
      s.st.keys++;
      if (b[2]) popup_key_closed();
      if (b[2] && s.open && s.popup && s.popup_over && s.modal_shown) {   // the modal over a page: a key takes it off
        s.modal_key = b[0] << 7 | b[1];
        popup_end();
        s.dirty = true;
        return true;
      }
      if (!b[2] && s.modal_key == (b[0] << 7 | b[1])) {
        s.modal_key = -1;
        return true;
      }
      if (s.open && cur() && cur()->key) cur()->key(b[0] << 7 | b[1], b[2] != 0), s.dirty = true;
      return true;
    case kEnc:
      if (n < 3) break;
      s.st.encs++;
      popup_key_closed();
      if (s.open && cur() && cur()->enc) cur()->enc(b[0], (int)b[1] - 64, b[2] != 0), s.dirty = true;
      return true;
    case kHello: {
      if (n < 3) break;
      s.st.hellos++;
      s.greeted = true;
      int up = b[0] << 7 | b[1];
      s.caps36 = (b[2] & 1) != 0, s.caps = b[2];
      if ((b[2] & kCapsStack) || s.stack) {   // the stack's box (or one before it on this link): every client closed
        stack_hello((b[2] & kCapsStack) != 0);
        if (s.stack) send_list(kNone);   // the answer to bit 4: the box knows this Pi runs the stack (and syncs)
        s.sent_valid = false, s.mask_valid = false, s.splash = false, s.clock_set = false;
        if (!(s.popup && s.popup_over && s.caps36)) s.popup = false;
        s.popup_clock = false;
        bool splash = (b[2] & 1) && up >= kSplashMinUp;
        log("rui: hello, box up %d.%d s, caps %d (stack): %s", up / 20, (up % 20) / 2, b[2], splash ? "splash" : "alive");
        if (splash) s.splash = true, s.splash_clock = false;
        else send_short(kAlive, nullptr, 0);
        return true;
      }
      if (s.open && s.now_ms - s.open_ms <= kHelloOpenMs) {   // the user opened the page just before this hello: kept
        s.sent_valid = false, s.mask_valid = false, s.clock_set = false;
        log("rui: hello, Rytm up %d.%d s, caps %d, page opened %d ms ago: kept", up / 20, (up % 20) / 2, b[2],
            (int)(s.now_ms - s.open_ms));
        return true;
      }
      if (s.open) close_page();
      s.sent_valid = false, s.mask_valid = false, s.splash = false, s.clock_set = false;
      if (!(s.popup && s.popup_over && s.caps36)) s.popup = false;   // the pairing code's modal is owed on this link too
      s.popup_clock = false;
      bool splash = (b[2] & 1) && up >= kSplashMinUp;
      log("rui: hello, Rytm up %d.%d s, caps %d: %s", up / 20, (up % 20) / 2, b[2], splash ? "splash" : "alive");
      if (splash) s.splash = true, s.splash_clock = false;
      else send_short(kAlive, nullptr, 0);
      return true;
    }
    default:
      return true;   // 33, 34, 36..3F: the host's own or not ours to act on
  }
  s.st.bad++;
  return true;
}

namespace {
void tick_one(uint32_t ms) {
  S& s = me();
  s.now_ms = ms;
  if (s.popup && s.popup_over && !s.open) { popup_tick(ms); return; }
  if (s.splash && !s.open) { splash_tick(ms); return; }
  if (s.popup && !s.open) { popup_tick(ms); return; }
  if (!s.open) return;
  if (!s.clock_set) s.clock_set = true, s.last_draw = ms - kTickMs, s.last_tx = ms, s.dirty = true;
  bool modal = s.popup && s.popup_over;
  if ((s.dirty || modal || s.modal_shown) && ms - s.last_draw >= kTickMs) {
    s.last_draw = ms;
    s.dirty = false;
    frame(ms);
  }
  if (ms - s.last_tx >= kAliveMs) {
    send_short(kAlive, nullptr, 0);
    s.last_tx = ms;
    s.st.keepalives++;
  }
}

}  // namespace
void tick(uint32_t ms) {   // every box's screen, each as its slot's (its frames to its own box)
  each_slot([ms] { tick_one(ms); });
}

void resync() {
  S& s = me();
  s.sent_valid = false, s.mask_valid = false, s.clock_set = false, s.splash_clock = false, s.dirty = true;
  if (s.popup_over) s.popup_clock = false;
}
namespace {
void fresh(S& s, bool keep_ip) {   // a fresh boot's screen, its registered clients kept
  const Client* c = s.client;
  const Client* reg[kMaxClients];
  memcpy(reg, s.reg, sizeof reg);
  char ip[sizeof s.ip];
  memcpy(ip, s.ip, sizeof ip);
  s = S{};
  s.client = c;
  memcpy(s.reg, reg, sizeof reg);
  if (keep_ip) memcpy(s.ip, ip, sizeof ip);
  s.modal_key = -1;
}
}  // namespace
void slot_left() {
  S& s = me();
  for (int id = 0; id < kMaxClients; ++id) close_client(id);   // its clients' opened(false), as that box's
  if (s.open && !s.stack) close_page();
  fresh(s, true);   // (the Pi's address stays: it is the Pi's)
}
void reset() {
  for (S& s : g_screen) fresh(s, false);
}
Stats stats() { return me().st; }
StackStats stack_stats() { return me().sst; }
View view(int slot) {
  View v = {};
  if (slot < 0 || slot >= device::kLinks) return v;
  const S& s = g_screen[slot];
  const Client* c = s.stack ? (s.top < kMaxClients ? s.reg[s.top] : nullptr) : s.client;
  v.open = s.open, v.greeted = s.greeted, v.stack = s.stack;
  v.caps = s.caps, v.top = s.top, v.keys_table = s.keys_table;
  for (const Client* r : s.reg) v.registered += r != nullptr;
  v.client = c ? c->name : nullptr;
  v.hellos = s.st.hellos, v.opens = s.st.opens, v.frames = s.st.frames, v.popups = s.popups, v.bad = s.st.bad;
  return v;
}
}  // namespace screen
}  // namespace core
