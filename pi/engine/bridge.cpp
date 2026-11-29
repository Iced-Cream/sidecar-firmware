// pi/engine/bridge.cpp - see bridge.h: the calls the Circle-side files make, onto core/generic, core/screen,
// core/clock, core/proc, core/kv, core/browse and core/devmidi. Hosted (the core's flags).
#include "bridge.h"

#include <string.h>

#include "browse/browse.h"
#include "bulk/bulk.h"
#include "bundle/service.h"
#include "clock/clock.h"
#include "code/code.h"
#include "lib/sha256.h"
#include "devmidi/devmidi.h"
#include "device/a4.h"
#include "device/audio.h"
#include "device/device.h"
#include "device/digitakt.h"
#include "dsp/dsp.h"
#include "fmt/fmt.h"
#include "generic/generic.h"
#include "hooks.h"
#include "kv/link.h"
#include "locks/locks.h"
#include "msamp/cardq.h"
#include "noteroute/noteroute.h"
#include "pistatus/pistatus.h"
#include "pidisplay/pidisplay.h"
#include "platform.h"
#include "proc/proc.h"
#include "recstream/recstream.h"
#include "recstream/rectest.h"
#include "route/route.h"
#include "samples/samples.h"
#include "screen/panel.h"
#include "screen/screen.h"
#include "spsc.h"
#include "store/store.h"
#include "usbaout/usbaout.h"
#include "webmods/webmods.h"
#include "ws_topics.h"   // the /ws clock@S payload (S8i)

namespace core {
void link_reset(const char* why);   // core/generic/generic.cpp: the clock, the slots and the listeners reset
void slot_gone(int slot);           // core/generic/generic.cpp: a slot's route, DSP slots and processors reset
}

namespace bridge {

static volatile bool s_restart;
static void device_restart() { s_restart = true; }
bool take_restart() { bool r = s_restart; s_restart = false; return r; }
extern "C" int rytm_render_core() __attribute__((weak));   // platform_pi.cpp: the calling core (the host tests: none, one thread)
static bool control_core() { return !rytm_render_core || rytm_render_core() == 3; }   // (core/device/device.h path_link)

static void name_changed(const char* name, uint32_t id, int box);
static void pi_status_items(core::pistatus::Tlv& t);
static int slot_link(int s);
static bool s_card;
constexpr size_t kSampleBytes = 96u << 20;   // a box's sample pool arena (S8f)
static const core::code::Board* s_code_board;
void set_code_board(const core::code::Board* b) { s_code_board = b; }
bool begin(void (*to_host)(const uint8_t*, int)) {
  core::hooks.to_rytm = to_host;
  core::hooks.device_restart = device_restart;
  core::hooks.control_core = control_core;
  s_card = core::gen::begin();
  core::kv::link::attach_generic();   // 51 STORE records (the card core) and the Pi-side locks (core/kv, core/locks)
  core::kv::link::on_name(name_changed);
  // a box's 19 / 1A with the Pi display flag (S8h ops, S8k): its registered client opened / closed there, as that box's
  core::screen::set_pi_display([](const core::screen::Client* c, bool open) {
    int slot = core::device::cur().index;
    if (open) core::pidisplay::push(slot, c);
    else core::pidisplay::close(slot, c);
  });
  core::screen::attach();     // the screen stack's 51 ops 18..1B (S8h)
  core::pistatus::attach();   // the status reply, 51 1C (S8h)
  core::pistatus::set_provider(core::pistatus::kPi, pi_status_items);
  core::pistatus::set_link_kind(slot_link);   // each box's link in its reply's head (core 0's view, once a second)
  // the DSP library's slots (core/dsp): one arena from the heap at boot, a fixed MB per slot, so PLACE never allocates
  const size_t n = core::dsp::kArenaSlots * core::dsp::kSlotBytes;   // every box's slots (S8d)
  uint8_t* a = new uint8_t[n + 64];
  bool dsp_ok = core::dsp::begin((void*)(((uintptr_t)a + 63) & ~(uintptr_t)63), n);
  core::log("dsp: %d blocks in the library, %d boxes x %d slots x %u KB %s", core::dsp::library_size(), core::dsp::kBoxes,
            core::dsp::kSlots, (unsigned)(core::dsp::kSlotBytes >> 10), dsp_ok ? "ready" : "NOT ready");
  // shipped code (core/code): the code arena (64 KB pages, the board makes them executable per blob) and the card
  // core's two blob buffers, from the heap at boot
  const size_t ca = core::code::kArenaBytes, u = core::code::kUnit;
  uint8_t* c = new uint8_t[ca + u];
  uint8_t* ba = new uint8_t[core::code::kMaxBlob];
  uint8_t* bb = new uint8_t[core::code::kMaxBlob];
  bool code_ok = c && ba && bb &&
                 core::code::begin((void*)(((uintptr_t)c + u - 1) & ~(uintptr_t)(u - 1)), ca, ba, bb, s_code_board);
  core::log("code: %u KB arena %s", (unsigned)(ca >> 10), code_ok ? "ready" : "NOT ready (no shipped code)");
  // bundles (core/bundle/service, core/bulk): the bulk buffer (a box project's stream) and the job buffer a bundle is
  // packed and checked in, from the heap at boot
  uint8_t* bk = new uint8_t[core::bundle::service::kBoxMax];
  uint8_t* jb = new uint8_t[core::bundle::service::kJobBytes];
  bool bundle_ok = bk && jb && core::bulk::begin(bk, core::bundle::service::kBoxMax) &&
                   core::bundle::service::begin(jb, core::bundle::service::kJobBytes);
  core::log("bundle: %u MB job buffer %s", (unsigned)(core::bundle::service::kJobBytes >> 20), bundle_ok ? "ready" : "NOT ready");
  // mods' web bundles (core/webmods, S8j): BULK kind 2 into /.sidecar/www-mods, served at /next/mods/<name>/
  const bool web_ok = bundle_ok && core::webmods::begin();
  core::log("webmods: %u KB a bundle, %u MB on the card %s", (unsigned)(core::webmods::kMaxBundle >> 10),
            (unsigned)(core::webmods::kCardCap >> 20), web_ok ? "ready" : "NOT ready");
  // the sample pools (core/samples, S8f): one arena a box from the heap at boot, the voice line's 96 MB each; each box's
  // lists in its own folder (the "/.rytm/samples" literal mapped through device::state_path under the card core's CardScope)
  int pools = 0;
  for (int b = 0; b < core::samples::kBoxes; ++b) {
    uint8_t* sa = new uint8_t[kSampleBytes];
    if (sa && core::samples::begin(b, sa, kSampleBytes)) ++pools;
  }
  core::log("samples: %d boxes x %u MB %s", core::samples::kBoxes, (unsigned)(kSampleBytes >> 20),
            pools == core::samples::kBoxes ? "ready" : "NOT ready (a box without a pool)");
  // USB-A out (S8b's rules, S8f's MIDIOUT): channel messages from both boxes' render sides into devmidi's out queue, which
  // kernel.cpp's USB-A loop sends (DevMidiSend); the realtime bytes go where usba_realtime_out says (cores.cpp)
  core::usbaout::set_channel_out(core::devmidi::out);
  // the card-stream import (core/recstream, S8g): each box's stream rings, from the heap at boot, before any block runs
  int rec_ok = 0;
  for (int b = 0; b < core::recstream::kBoxes; ++b) {
    uint8_t* r = new uint8_t[core::recstream::kPiBytes];
    rec_ok += r && core::recstream::begin(b, r, core::recstream::kPiBytes);
  }
  core::log("rec: %d boxes x %u streams x %u KB %s", rec_ok, (unsigned)core::recstream::kStreams,
            (unsigned)(core::recstream::kPiBytes / core::recstream::kStreams >> 10), rec_ok == core::recstream::kBoxes ? "ready" : "NOT ready");
  return s_card;
}
void sysex(const uint8_t* d, int len) { core::gen::sysex(d, len); }
void sysex_link(int t, const uint8_t* d, int len) { core::gen::sysex_link(t, d, len); }
bool idle_save() {
  core::kv::link::host_step(8);   // the record store's answers to the Rytm (this core sends to it)
  return core::gen::idle_save();
}

// Popups for the Rytm's screen from core 0 (the stats tick's temperature warning): queued here, shown by the control
// core's tick(), which owns the screen. One producer, one consumer; a full queue drops the newest (offered again).
namespace {
constexpr int kLine = 16;
struct PopupMsg { char l1[kLine + 1], l2[kLine + 1]; };
Spsc<PopupMsg, 4> g_popup_q;
}  // namespace
void rui_popup(const char* line1, const char* line2) {
  PopupMsg m;
  sniprintf(m.l1, sizeof m.l1, "%s", line1 ? line1 : "");
  sniprintf(m.l2, sizeof m.l2, "%s", line2 ? line2 : "");
  g_popup_q.push(m);
}
uint32_t rui_popups() { return core::screen::status_popups(); }

// The network's address for the connect splash (core 0's, as it changes): handed over the same way
namespace {
struct AddrMsg { char ip[24]; };
Spsc<AddrMsg, 2> g_addr_q;
}  // namespace
void screen_address(const char* ip) {
  AddrMsg a;
  sniprintf(a.ip, sizeof a.ip, "%s", ip ? ip : "");
  g_addr_q.push(a);
}

// The Pi-wide status items (core 0's, once a second): the newest kept on the control core for core/pistatus
namespace {
Spsc<PiStatus, 2> g_pistatus_q;
PiStatus g_pistatus;
bool g_pistatus_have;
}  // namespace
void status_pi(const PiStatus& s) { g_pistatus_q.push(s); }
// Pi-wide: Wi-Fi, address, uptime, temperature. Paired devices, USB-C mode, power and card free space: not yet handed
// over by the kernel (S8h gap; their tags are in sim/protocol.py)
static void pi_status_items(core::pistatus::Tlv& t) {
  if (g_pistatus_have) {
    t.num(core::pistatus::kWifi, g_pistatus.wifi);
    if (g_pistatus.ip[0]) t.text(core::pistatus::kAddress, g_pistatus.ip);
    if (g_pistatus.temp_c) t.num(core::pistatus::kTemp, g_pistatus.temp_c);
  }
  t.num(core::pistatus::kUptime, core::now_ms() / 1000);
}
static int slot_link(int s) { return g_pistatus_have && s >= 0 && s < 2 ? g_pistatus.link[s] : -1; }
// The Pi-attached display's panel (core 0 at boot -> the control core)
namespace {
struct PanelMsg { int w, h; PanelPut put; void* ctx; TouchTake take; };
Spsc<PanelMsg, 2> g_panel_q;
core::pidisplay::Panel g_panel;
TouchTake g_touch_take = nullptr;
volatile bool g_rytm_present = false;
// each slot's box for the display: its holder by its short name (attach order: the Rytm in either slot), the slot 0 presumed
// the Rytm's at boot only once a Rytm is seen
void pidisplay_slots() {
  for (int k = 0; k < core::device::kLinks && k < core::pidisplay::kSlots; ++k) {
    const core::device::Link& l = core::device::g_links[k];
    const core::device::Profile* p = __atomic_load_n(&l.held, __ATOMIC_RELAXED);
    if (p && l.presumed && !g_rytm_present) p = nullptr;
    const char* nm = p ? core::device::short_name(*p) : nullptr;
    core::pidisplay::set_slot(k, nm);
  }
}
void pidisplay_tick() {
  pidisplay_slots();
  PanelMsg pm;
  if (g_panel_q.pop(&pm)) {
    g_panel = core::pidisplay::Panel{pm.w, pm.h, pm.put, pm.ctx};
    if (core::pidisplay::attach(&g_panel)) g_touch_take = pm.take;
    else core::log("pi display: %dx%d is too small for the canvas and its keys: off", pm.w, pm.h);
  }
  int x, y;
  bool down;
  for (int i = 0; i < 4 && g_touch_take && g_touch_take(&x, &y, &down); ++i) core::pidisplay::touch(x, y, down);
  core::pidisplay::tick(core::now_ms());
}
}  // namespace
void rytm_present(bool on) { g_rytm_present = on; }
void pidisplay_attach(int w, int h, PanelPut put, void* ctx, TouchTake take) { g_panel_q.push(PanelMsg{w, h, put, ctx, take}); }

void tick() {
  PopupMsg m;
  {
    PiStatus ps;
    while (g_pistatus_q.pop(&ps)) g_pistatus = ps, g_pistatus_have = true;
  }
  while (g_popup_q.pop(&m)) core::screen::popup(m.l1, m.l2[0] ? m.l2 : nullptr);
  AddrMsg a;
  bool have = false;
  while (g_addr_q.pop(&a)) have = true;   // the newest counts
  if (have) core::screen::set_address(a.ip), core::pidisplay::set_address(a.ip);
  core::gen::tick(core::now_ms());
  pidisplay_tick();
}

// The pairing code on the Rytm's screen: 30 s, over an open page (a client's) as well; on the Pi display too, over its
// top entry (the return value stays the Rytm's: paircode_pi's retry is about the box)
bool pair_popup(const char* line) {
  core::pidisplay::popup("SIDECAR PAIR CODE", line, core::screen::kPopupMaxMs);
  return core::screen::popup("SIDECAR PAIR CODE", line, core::screen::kPopupMaxMs, true);
}
void pair_popup_end() {
  core::pidisplay::popup_end();
  core::screen::popup_end();
}
uint32_t rytm_hellos() { return core::screen::hellos(); }
bool rytm_greeted() { return core::screen::greeted(); }

void rytm_resync() { core::screen::resync(); }

// scrtest=1 (cmdline.txt; QEMU gates only): one test Pi client a box slot, "SCRTEST", for the S8h screen-stack gate
// (tools/emu/s8h_screen_gate.py): a box lists it (58), puts it on top (19) and gets its frame on its own link; the frame
// is a filled block whose place says the slot (slot 0 the left half, slot 1 the right), so a frame on the wrong link
// shows. Keys and encoders are counted (scrtest_keys). Off by default: no client is registered without it.
namespace {
uint32_t s_scrtest_keys[2];
template <int S> void scrtest_draw(core::ui::Canvas& c, uint32_t) {
  c.clear();
  c.fill(core::ui::Rect{(int16_t)(S * 64), 8, 64, 48});
}
template <int S> void scrtest_key(int, bool down) { if (down) ++s_scrtest_keys[S]; }
template <int S> void scrtest_enc(int, int, bool) { ++s_scrtest_keys[S]; }
const core::screen::Client k_scrtest[2] = {
    {"SCRTEST", scrtest_draw<0>, scrtest_key<0>, scrtest_enc<0>, nullptr, nullptr, nullptr},
    {"SCRTEST", scrtest_draw<1>, scrtest_key<1>, scrtest_enc<1>, nullptr, nullptr, nullptr},
};
}  // namespace
void screen_test() {
  for (int s = 0; s < 2; ++s)
    core::log("scrtest: slot %d client id %d", s, core::screen::register_client_at(s, &k_scrtest[s]));
}
uint32_t scrtest_keys(int slot) { return slot == 0 || slot == 1 ? s_scrtest_keys[slot] : 0; }
void rytm_gone() {
  core::device::transport_gone(0);   // the host link's box (a lone A4, kernel.cpp UpdateMIDI): its slot released (attach order)
  core::link_reset("the Rytm's USB MIDI removed");
}

void card_worker(bool on) { core::cardq::set_worker(on); }
int card_service(int n) {
  int k = 0;
  while (k < n && core::cardq::service()) ++k;
  if (k < n) k += core::kv::link::card_step(n - k);   // 51 STORE ops on the card (core/kv, this core's own)
  if (k < n) k += core::browse::card_step();           // a folder's listing for the Rytm (core/browse)
  // the boxes' streams (core/recstream, S8g): one open, one write of at most 64 KB or one finish a turn, when no card
  // request above ran. Not counted: alone, card_pass stops after it, so a take behind on a slow card writes one piece a
  // loop pass and the loop's other work (the web task, USB) still runs between pieces (the emulator's card, at about
  // 150 KB/s, held /status for 13 s when each pass wrote 8 pieces). A Pi's loop passes come far more often than a take's
  // 9 pieces a second. Before the sample pools: a pool's load (counted) never holds a take's pieces back.
  if (k == 0) core::recstream::card_poll();
  // the sample pools' loads (S8f): card_step above gave them one step; a pool still loading counts as a request, so the
  // card pass gives it its next chunk with the MIDI between (card_pass.h), not one chunk a loop
  if (k < n && core::cardq::worker() && core::samples::card_poll()) ++k;
  return k;
}
bool card_busy() { return core::cardq::busy(); }

// the computer's channel messages on a USB-C port, with the slot of that port's box (S8c part 2 -> S8l): to the box's
// note routes (source kUsbC); status 0: the port went, what its routes hold released
namespace {
struct UsbcStats { uint32_t fed[2], delivered[2], gone[2]; } s_usbc;
}
void usbc_note(int box, uint8_t st, uint8_t d1, uint8_t d2) {
  if (box < 0 || box >= core::noteroute::kBoxes || box >= 2) return;
  if (st == 0) {
    core::noteroute::gone(core::noteroute::kUsbC, box);
    ++s_usbc.gone[box];
    return;
  }
  ++s_usbc.fed[box];
  s_usbc.delivered[box] += (uint32_t)core::noteroute::feed(core::noteroute::kUsbC, box, st, d1, d2);
}
void devmidi_plugged(int src, bool on, const char* name) { core::devmidi::plugged(src, on, name); }
void devmidi(int src, uint8_t st, uint8_t d1, uint8_t d2) { core::devmidi::midi(src, st, d1, d2); }
void devmidi_set_forward(int box, void (*f)(uint8_t, uint8_t, uint8_t)) { core::devmidi::set_forward(box, f); }

// each box's realtime bytes (S8f): its own slot's MIDI clock, and S8b's rule 3 for USB-A (the box's clock goes there only
// while its senders alone are registered). F2 (song position) is the clock's only; usbaout takes F8 FA FB FC.
void usba_realtime_out(void (*f)(uint8_t)) { core::usbaout::set_realtime_out(f); }
void box_realtime(int slot, uint8_t st, uint16_t spp) {
  if (slot < 0 || slot >= core::clock::kSlots) return;
  core::clock::slot(slot).realtime(st, spp, core::now_us());
  if (st != 0xF2) core::usbaout::realtime(slot, st);
}
int voice_json(char* out, int cap) {
  int n = sniprintf(out, cap, "\"samples\":[");
  if (n <= 0 || n >= cap) return 0;
  for (int b = 0; b < core::samples::kBoxes; ++b) {
    const core::samples::Stats q = core::samples::stats(b);
    int m = sniprintf(out + n, cap - n, "%s{\"box\":%d,\"ready\":%s,\"project\":%lu,\"listed\":%d,\"loaded\":%d,"
                      "\"adds\":%lu,\"drops\":%lu,\"loads\":%lu,\"fails\":%lu,\"bytesUsed\":%lu,\"bytesTotal\":%lu}",
                      b ? "," : "", b, core::samples::ready(b) ? "true" : "false", (unsigned long)q.project, q.listed,
                      q.ready, (unsigned long)q.adds, (unsigned long)q.drops, (unsigned long)q.loads,
                      (unsigned long)q.fails, (unsigned long)q.bytes_used, (unsigned long)q.bytes_total);
    if (m <= 0 || m >= cap - n) return 0;
    n += m;
  }
  const core::usbaout::Stats u = core::usbaout::stats();
  const core::devmidi::Stats d = core::devmidi::stats();
  int m = sniprintf(out + n, cap - n, "],\"usbaOut\":{\"senders\":%lu,\"sole\":%d,\"channel\":[%lu,%lu],\"clock\":[%lu,%lu],"
                    "\"refused\":%lu,\"heldBoth\":%lu,\"heldNone\":%lu,\"queued\":%lu,\"dropped\":%lu}",
                    (unsigned long)core::usbaout::senders(), core::usbaout::sole_box(), (unsigned long)u.channel[0],
                    (unsigned long)u.channel[1], (unsigned long)u.clock[0], (unsigned long)u.clock[1],
                    (unsigned long)u.refused, (unsigned long)u.held_both, (unsigned long)u.held_none,
                    (unsigned long)d.out, (unsigned long)d.out_dropped);
  return m > 0 && m < cap - n ? n + m : 0;
}

int store_json(char* out, int cap, unsigned long heap_free) {
  uint32_t fo = 0, fn = core::fmt::unwritten(&fo), co = core::cardq::oldest_ms();
  int cn = core::cardq::pending();
  int n = sniprintf(out, cap,
                    "\"store\":{\"files\":%d,\"bytes\":%lu,\"ready\":%s,\"unwritten\":%lu,\"oldestMs\":%lu,\"held\":%lu,"
                    "\"heapFree\":%lu}",
                    core::store::present(), (unsigned long)core::store::bytes(), core::store::ready() ? "true" : "false",
                    (unsigned long)((cn > 0 ? (uint32_t)cn : 0) + fn), (unsigned long)(fo > co ? fo : co),
                    (unsigned long)core::fmt::post_held(), heap_free);
  return n > 0 && n < cap ? n : 0;
}
// The project's name and ID as the companion sends them (51 STORE's 04 NAME, core/kv), logged as they change
const char* project() { return core::kv::link::project_name(); }
static void name_changed(const char* name, uint32_t id, int box) {
  core::log("project: slot %d: \"%s\" (id %08lx)", box, name, (unsigned long)id);
}
// A name for JSON: quotes, backslashes and control characters as '?'
static void json_name(char* q, int cap, const char* s) {
  int j = 0;
  for (; s && *s && j < cap - 1; ++s) q[j++] = (*s == '"' || *s == '\\' || *s < 32) ? '?' : *s;
  q[j] = 0;
}
// The guard's fault and overrun lines name a voice's machine: none renders in this engine
const char* machine_name(int) { return "-"; }
uint32_t machine_gen(int) { return 0; }
uint32_t to_host_dropped() { return core::to_rytm_dropped(); }

// one box's route (core/route) for /status, opened by head and left open (the caller closes it): counts, then each open
// point as [point, owner, src, dst, gain]. 0: no room.
static int route_json(char* out, int cap, int box, const char* head) {
  const core::route::Stats rs = core::route::stats(box);
  int n = sniprintf(out, cap, "%s\"open\":%d,\"routed\":%lu,\"moved\":%lu,\"closed\":%lu,\"refused\":%lu,"
                    "\"lastRefused\":%d,\"gains\":%lu,\"bad\":%lu,\"timed\":%lu,\"late\":%lu,\"resyncs\":%lu,"
                    "\"lead\":%d,\"spread\":%d,\"points\":[", head, rs.open, (unsigned long)rs.routed,
                    (unsigned long)rs.moved, (unsigned long)rs.closed, (unsigned long)rs.refused,
                    rs.refused ? rs.last_refused : -1, (unsigned long)rs.gains, (unsigned long)rs.ops_bad,
                    (unsigned long)rs.timed, (unsigned long)rs.late, (unsigned long)rs.resyncs, rs.lead, rs.spread);
  if (n <= 0 || n >= cap) return 0;
  // the first kListed open points (two boxes' 64 each would not fit /status's buffer); "more": the open points left out
  constexpr int kListed = 16;
  int listed = 0;
  for (int i = 0; i < core::route::kPoints && listed < kListed; ++i) {
    const core::route::Point p = core::route::point(box, i);
    if (!p.open) continue;
    int m = sniprintf(out + n, cap - n, "%s[%d,%u,%u,%u,%u]", listed ? "," : "", i, (unsigned)p.owner, (unsigned)p.src,
                      (unsigned)p.dst, (unsigned)p.gain);
    if (m <= 0 || m >= cap - n) return 0;
    n += m;
    ++listed;
  }
  int m = sniprintf(out + n, cap - n, "],\"more\":%d", rs.open > listed ? rs.open - listed : 0);
  if (m <= 0 || m >= cap - n) return 0;
  return n + m;
}
// one box's DSP slots (core/dsp) for /status, opened by head and left open: counts, then each used slot as
// [slot, owner, "block", state]. 0: no room.
static int dsp_json(char* out, int cap, int box, const char* head) {
  const core::dsp::Stats ds = core::dsp::stats(box);
  int n = sniprintf(out, cap, "%s\"used\":%d,\"placed\":%lu,\"freed\":%lu,\"refused\":%lu,"
                    "\"lastRefused\":%d,\"infos\":%lu,\"bad\":%lu,\"slots\":[", head, ds.used, (unsigned long)ds.placed,
                    (unsigned long)ds.freed, (unsigned long)ds.refused, ds.refused ? ds.last_refused : -1,
                    (unsigned long)ds.infos, (unsigned long)ds.ops_bad);
  if (n <= 0 || n >= cap) return 0;
  bool first = true;
  for (int i = 0; i < core::dsp::kSlots; ++i) {
    const core::dsp::SlotView v = core::dsp::slot(box, i);
    if (v.state == core::dsp::kEmpty) continue;
    int m = sniprintf(out + n, cap - n, "%s[%d,%u,\"%s\",%d]", first ? "" : ",", i, (unsigned)v.owner, v.block, (int)v.state);
    if (m <= 0 || m >= cap - n) return 0;
    n += m;
    first = false;
  }
  int m = sniprintf(out + n, cap - n, "]");
  if (m <= 0 || m >= cap - n) return 0;
  return n + m;
}

// /status's generic members: the router's counts, the Rytm's clock, the record store (kv) and the locks, the processor
// /status's generic members: the router's counts, the base slot's clock and each slot's, the record store (kv) and the locks, the processor
// slots, the remote screen
int generic_json(char* out, int cap) {
  const core::gen::Stats g = core::gen::stats();
  const core::clock::Stats c = core::clock::stats();
  const core::proc::Stats p = core::proc::stats(0);
  // the base slot's screen by its index (a web task on core 0: device::cur() is the control core's, whichever slot it has
  // in hand); every slot's in "boxes"
  const core::screen::View sv = core::screen::view(core::clock::base_slot());
  const core::browse::Stats bs = core::browse::stats();
  const core::devmidi::Stats ds = core::devmidi::stats();
  const core::kv::link::Stats ls = core::kv::link::stats();
  const core::kv::link::StoreStats ks = core::kv::link::store_stats(0), ks1 = core::kv::link::store_stats(1);
  const core::locks::Stats lk = core::locks::stats(0), lk1 = core::locks::stats(1);
  uint32_t pid = 0, pid1 = 0;
  char pname1[core::kv::link::kNameMax + 1];
  json_name(pname1, sizeof pname1, core::kv::link::project_name(1, &pid1));
  char pname[core::kv::link::kNameMax + 1];
  json_name(pname, sizeof pname, core::kv::link::project_name(&pid));
  char devs[160];
  int dk = 0;
  devs[0] = 0;
  for (int i = 0; i < core::devmidi::kSrcs; ++i) {
    const char* nm = core::devmidi::present(i) ? core::devmidi::name(i) : nullptr;
    char q[core::devmidi::kNameLen + 1];
    json_name(q, sizeof q, nm);
    int w = sniprintf(devs + dk, sizeof devs - dk, "%s%s%s%s", i ? "," : "", nm ? "\"" : "", nm ? q : "null", nm ? "\"" : "");
    if (w < 0 || w >= (int)sizeof devs - dk) break;
    dk += w;
  }
  // each box slot's own step clock (S8a): "clock" above is the base slot's, which the locks follow
  char clocks[320];
  int ck = 0;
  clocks[0] = 0;
  for (int i = 0; i < core::clock::kSlots; ++i) {
    const core::clock::Clock& q = core::clock::slot(i);
    const core::clock::Stats qs = q.stats();
    int w = sniprintf(clocks + ck, sizeof clocks - ck,
                      "%s{\"slot\":%d,\"tracks\":%d,\"transport\":%d,\"pattern\":%d,\"queued\":%d,\"bpm10\":%d,"
                      "\"ticks\":%lu,\"states\":%lu,\"bad\":%lu,\"offTrack\":%lu}", i ? "," : "", i, q.tracks(),
                      (int)q.transport(), q.pattern(), q.queued(), (int)(q.bpm() * 10.0 + 0.5), (unsigned long)qs.ticks,
                      (unsigned long)qs.states, (unsigned long)qs.bad, (unsigned long)qs.off_track);
    if (w < 0 || w >= (int)sizeof clocks - ck) break;
    ck += w;
  }
  // the processor slots, per box: "slots" slot 0's (as before), "slot1" the other box's
  char slots[core::proc::kBoxes][192];
  for (int b = 0; b < core::proc::kBoxes; ++b) {
    int k = 0;
    slots[b][0] = 0;
    for (int i = 0; i < core::proc::kSlots; ++i) {
      const core::proc::Proc* q = core::proc::slot(b, i);
      const char* nm = q ? q->name() : nullptr;
      int w = sniprintf(slots[b] + k, sizeof slots[b] - k, "%s%s%s%s", i ? "," : "", nm ? "\"" : "", nm ? nm : "null", nm ? "\"" : "");
      if (w < 0 || w >= (int)sizeof slots[b] - k) break;
      k += w;
    }
  }
  const core::proc::Stats p1 = core::proc::stats(1);
  int n = sniprintf(out, cap,
                    "\"generic\":{\"project\":\"%s\",\"projectId\":%lu,\"messages\":%lu,\"dropped\":%lu,\"lastDropped\":%u,\"hellos\":%lu,\"foreign\":%lu,\"otherSlot\":%lu,\"unrouted\":%lu},"
                    "\"clock\":{\"slot\":%d,\"transport\":%d,\"pattern\":%d,\"queued\":%d,\"bpm10\":%d,\"ticks\":%lu,\"states\":%lu,\"bad\":%lu},"
                    "\"clocks\":[%s],"
                    "\"proc\":{\"slots\":[%s],\"params\":%lu,\"dropped\":%lu,\"blocks\":%lu,"
                    "\"slot1\":{\"slots\":[%s],\"params\":%lu,\"dropped\":%lu,\"blocks\":%lu}},"
                    "\"screen\":{\"open\":%s,\"client\":%s%s%s,\"caps\":%d,\"hellos\":%lu,\"opens\":%lu,\"frames\":%lu,"
                    "\"popups\":%lu,\"bad\":%lu},"
                    "\"devmidi\":{\"devices\":[%s],\"thru\":%s,\"messages\":%lu,\"forwarded\":%lu,\"toSlots\":%lu},"
                    "\"browse\":{\"asks\":%lu,\"listings\":%lu,\"folders\":%d,\"leftOut\":%lu,\"errors\":%lu}",
                    pname, (unsigned long)pid, (unsigned long)g.messages, (unsigned long)g.dropped, (unsigned)g.last_dropped,
                    (unsigned long)g.hellos, (unsigned long)g.foreign, (unsigned long)g.other_slot, (unsigned long)g.unrouted, core::clock::base_slot(), (int)core::clock::transport(), (int)core::clock::pattern(),
                    (int)core::clock::queued(), (int)(core::clock::bpm() * 10.0 + 0.5), (unsigned long)c.ticks, (unsigned long)c.states,
                    (unsigned long)c.bad, clocks, slots[0], (unsigned long)p.params, (unsigned long)p.dropped,
                    (unsigned long)p.blocks, slots[1], (unsigned long)p1.params, (unsigned long)p1.dropped,
                    (unsigned long)p1.blocks, sv.open ? "true" : "false",
                    sv.client ? "\"" : "", sv.client ? sv.client : "null",
                    sv.client ? "\"" : "", sv.caps, (unsigned long)sv.hellos,
                    (unsigned long)sv.opens, (unsigned long)sv.frames, (unsigned long)sv.popups,
                    (unsigned long)sv.bad, devs, core::devmidi::thru() ? "true" : "false", (unsigned long)ds.messages,
                    (unsigned long)ds.forwarded, (unsigned long)ds.to_slots, (unsigned long)bs.asks,
                    (unsigned long)bs.listings, bs.folders, (unsigned long)bs.left_out, (unsigned long)bs.errors);
  if (n <= 0 || n >= cap) return 0;
  // the record store and the lock sets per box (S8a): slot 0's members as before, the other box's in their "slot1"
  int m = sniprintf(out + n, cap - n,
                    ",\"kv\":{\"project\":%lu,\"records\":%d,\"hellos\":%lu,\"reads\":%lu,\"writes\":%lu,"
                    "\"keeps\":%lu,\"refused\":%lu,\"lastRefused\":%d,\"in\":%lu,\"out\":%lu,\"names\":%lu,"
                    "\"droppedIn\":%lu,\"droppedOut\":%lu,"
                    "\"slot1\":{\"project\":%lu,\"name\":\"%s\",\"records\":%d,\"hellos\":%lu,\"reads\":%lu,\"writes\":%lu,"
                    "\"keeps\":%lu,\"refused\":%lu,\"lastRefused\":%d}},"
                    "\"locks\":{\"sets\":%d,\"ops\":%lu,\"bad\":%lu,\"values\":%lu,"
                    "\"slot1\":{\"sets\":%d,\"ops\":%lu,\"bad\":%lu,\"values\":%lu}}",
                    (unsigned long)ks.project, ks.records, (unsigned long)ks.hellos, (unsigned long)ks.reads,
                    (unsigned long)ks.writes, (unsigned long)ks.keeps, (unsigned long)ks.refused, ks.last_refused,
                    (unsigned long)ls.in, (unsigned long)ls.out, (unsigned long)ls.names, (unsigned long)ls.dropped_in,
                    (unsigned long)ls.dropped_out, (unsigned long)ks1.project, pname1, ks1.records,
                    (unsigned long)ks1.hellos, (unsigned long)ks1.reads, (unsigned long)ks1.writes,
                    (unsigned long)ks1.keeps, (unsigned long)ks1.refused, ks1.last_refused, lk.sets, (unsigned long)lk.ops,
                    (unsigned long)lk.bad, (unsigned long)lk.values, lk1.sets, (unsigned long)lk1.ops, (unsigned long)lk1.bad,
                    (unsigned long)lk1.values);
  if (m <= 0 || m >= cap - n) return 0;
  n += m;
  // the route and the DSP slots, per box: slot 0's members as before, the other box's in their "slot1"
  m = route_json(out + n, cap - n, 0, ",\"route\":{");
  if (m <= 0) return 0;
  n += m;
  m = route_json(out + n, cap - n, 1, ",\"slot1\":{");
  if (m <= 0 || m + 3 >= cap - n) return 0;
  n += m;
  out[n++] = '}', out[n++] = '}', out[n] = 0;   // slot1's, then the member's
  // the note routes per box (core/noteroute, S8l) and the USB-C ports' feed (S8c part 2)
  m = sniprintf(out + n, cap - n, ",\"noteroute\":{\"usbc\":{\"fed\":[%lu,%lu],\"delivered\":[%lu,%lu],\"gone\":[%lu,%lu]},\"boxes\":[",
                (unsigned long)s_usbc.fed[0], (unsigned long)s_usbc.fed[1], (unsigned long)s_usbc.delivered[0],
                (unsigned long)s_usbc.delivered[1], (unsigned long)s_usbc.gone[0], (unsigned long)s_usbc.gone[1]);
  if (m <= 0 || m >= cap - n) return 0;
  n += m;
  for (int b = 0; b < core::noteroute::kBoxes; ++b) {
    const core::noteroute::Stats q = core::noteroute::stats(b);
    m = sniprintf(out + n, cap - n, "%s{\"open\":%d,\"opened\":%lu,\"delivered\":%lu,\"released\":%lu,\"refused\":%lu}",
                  b ? "," : "", q.open, (unsigned long)q.opened, (unsigned long)q.delivered, (unsigned long)q.released,
                  (unsigned long)q.refused);
    if (m <= 0 || m >= cap - n) return 0;
    n += m;
  }
  m = sniprintf(out + n, cap - n, "]}");
  if (m <= 0 || m >= cap - n) return 0;
  n += m;
  m = dsp_json(out + n, cap - n, 0, ",\"dsp\":{");
  if (m <= 0) return 0;
  n += m;
  m = dsp_json(out + n, cap - n, 1, ",\"slot1\":{");
  if (m <= 0 || m + 3 >= cap - n) return 0;
  n += m;
  out[n++] = '}', out[n++] = '}', out[n] = 0;   // slot1's, then the member's
  // shipped code (core/code): counts, the card cache, then each loaded blob as ["NAME", "sha prefix", owner, users, bytes]
  const core::code::Stats cs = core::code::stats();
  m = sniprintf(out + n, cap - n, ",\"code\":{\"offers\":%lu,\"fast\":%lu,\"loaded\":%lu,\"unloaded\":%lu,"
                "\"refused\":%lu,\"lastRefused\":%d,\"cardBlobs\":%lu,\"cardBytes\":%lu,\"blobs\":[",
                (unsigned long)cs.offers, (unsigned long)cs.fast, (unsigned long)cs.loaded, (unsigned long)cs.unloaded,
                (unsigned long)cs.refused, cs.refused ? cs.last_refused : -1, (unsigned long)cs.card_blobs,
                (unsigned long)cs.card_bytes);
  if (m <= 0 || m >= cap - n) return 0;
  n += m;
  core::code::BlobView bv;
  for (int i = 0; core::code::blob(i, &bv); ++i) {
    char hx[17];
    core::lib::hex(bv.hash, 8, hx);
    m = sniprintf(out + n, cap - n, "%s[\"%s\",\"%s\",%d,%d,%lu,%d]", i ? "," : "", bv.name, hx, bv.owner, bv.users,
                  (unsigned long)bv.bytes, bv.owner1);   // owner: box 0's key; the last: box 1's (-1 none)
    if (m <= 0 || m >= cap - n) return 0;
    n += m;
  }
  m = sniprintf(out + n, cap - n, "]}");
  if (m <= 0 || m >= cap - n) return 0;
  n += m;
  // mods' web bundles (core/webmods, S8j): each box's list and the card
  m = sniprintf(out + n, cap - n, ",\"webmods\":");
  if (m <= 0 || m >= cap - n) return 0;
  n += m;
  m = (int)core::webmods::json(out + n, (size_t)(cap - n));
  return m > 0 && m < cap - n ? n + m : 0;
}

// /status "slots" (attach order, core/device/device.h): each slot's holder (box, name: null when free), whether it said hello,
// its folder (the holder's; null free), its stream, the base, and the attach state: presumed (the Rytm presumed at boot, not
// heard yet), leaving (its box left, services not reset yet), kept (held for its box a while, slothold=), the transport
// carrying it (0 the host link, 1 link1 / the relay; -1 none)
int slots_json(char* out, int cap, const char* const stream[2], bool rytm) {
  int n = sniprintf(out, cap, "\"slots\":[");
  for (int k = 0; k < core::device::kLinks && n > 0 && n < cap; ++k) {
    const core::device::Link& l = core::device::g_links[k];
    const core::device::Profile* p = __atomic_load_n(&l.held, __ATOMIC_RELAXED);
    const bool presumed = p && l.presumed;
    if (presumed && !rytm) p = nullptr;   // (slot 0 presumed the Rytm's at boot: shown once a Rytm is seen)
    const char* st = p ? __atomic_load_n(&l.state, __ATOMIC_RELAXED) : nullptr;
    const char* name = p ? p->name : nullptr;
    const char* word = p ? core::device::short_name(*p) : nullptr;
    int tr = -1;
    for (int t = 0; t < core::device::kLinks; ++t)
      if (core::device::route_of(t) == k) tr = t;
    char q[48], b[24];
    json_name(q, sizeof q, name);
    json_name(b, sizeof b, word);
    int w = sniprintf(out + n, cap - n, "%s{\"slot\":%d,\"box\":%s%s%s,\"name\":%s%s%s,\"hello\":%s,\"folder\":%s%s%s,"
                      "\"stream\":%s%s%s,\"base\":%s,\"presumed\":%s,\"leaving\":%s,\"kept\":%s,\"transport\":%d,\"dropped\":%lu}",
                      k ? "," : "", k, word ? "\"" : "", word ? b : "null", word ? "\"" : "", name ? "\"" : "", name ? q : "null",
                      name ? "\"" : "", __atomic_load_n(&l.box, __ATOMIC_RELAXED) ? "true" : "false", p ? "\"" : "",
                      p ? (st ? st : "/.rytm") : "null", p ? "\"" : "", stream[k] ? "\"" : "", stream[k] ? stream[k] : "null",
                      stream[k] ? "\"" : "", core::device::g_base == &l ? "true" : "false", presumed ? "true" : "false",
                      l.parting ? "true" : "false", l.holding ? "true" : "false", tr, (unsigned long)l.dropped);
    if (w <= 0 || w >= cap - n) return 0;
    n += w - 1;   // (its closing brace written again after the box's identity)
    // its DeviceUID and name (two boxes of one type, S6): "uid" 8 hex digits or null (not known), "label" its UID folder's
    // name.txt or null
    char u[9], lb[32];
    if (p && l.uid) core::device::uid_text(l.uid, u);
    json_name(lb, sizeof lb, p && l.label[0] ? l.label : nullptr);
    w = sniprintf(out + n, cap - n, ",\"uid\":%s%s%s,\"label\":%s%s%s}", p && l.uid ? "\"" : "", p && l.uid ? u : "null",
                  p && l.uid ? "\"" : "", lb[0] ? "\"" : "", lb[0] ? lb : "null", lb[0] ? "\"" : "");
    if (w <= 0 || w >= cap - n) return 0;
    n += w;
  }
  int w = sniprintf(out + n, cap - n, "]");
  return w > 0 && w < cap - n ? n + w : 0;
}

int transport_slot(int t) { return core::device::route_of(t); }

// /status "boxes" (S8): one entry a slot, every service's state for that box in the same shape whichever slot it is (the
// older members keep slot 0's or the base box's at the top and the other's under "slot1"). Plain reads (core 0, a web task).
// One slot's /status "boxes" entry (S8), also the /ws topic box@k (S8i): the same function, so the two never differ
int box_json(int k, char* out, int cap, const char* stream, bool rytm, int bridge_slot) {
  if (k < 0 || k >= core::device::kLinks || cap <= 0) return 0;
  const core::device::Link& l = core::device::g_links[k];
  const core::device::Profile* p = __atomic_load_n(&l.held, __ATOMIC_RELAXED);
  const bool presumed = p && l.presumed;
  if (presumed && !rytm) p = nullptr;   // (slot 0 presumed the Rytm's at boot: shown once a Rytm is seen)
  const char* st = p ? __atomic_load_n(&l.state, __ATOMIC_RELAXED) : nullptr;
  const char* word = p ? core::device::short_name(*p) : nullptr;
  int tr = -1;
  for (int t = 0; t < core::device::kLinks; ++t)
    if (core::device::route_of(t) == k) tr = t;
  char b[24], q[48], u[9], lb[32], pn[core::kv::link::kNameMax + 1], cl[core::screen::kNameLen * 2 + 2];
  json_name(b, sizeof b, word);
  json_name(q, sizeof q, p ? p->name : nullptr);
  if (p && l.uid) core::device::uid_text(l.uid, u);
  json_name(lb, sizeof lb, p && l.label[0] ? l.label : nullptr);
  uint32_t pid = 0;
  json_name(pn, sizeof pn, core::kv::link::project_name(k, &pid));
  const core::clock::Clock& c = core::clock::slot(k);
  const core::screen::View sv = core::screen::view(k);
  json_name(cl, sizeof cl, sv.client);
  const core::kv::link::StoreStats ks = core::kv::link::store_stats(k);
  const core::locks::Stats lk = core::locks::stats(k);
  const core::route::Stats rs = core::route::stats(k);
  const core::dsp::Stats ds = core::dsp::stats(k);
  int procs = 0;
  for (int i = 0; i < core::proc::kSlots; ++i) procs += core::proc::slot(k, i) != nullptr;
  const auto qs = [](const char* v) { return v && v[0] ? "\"" : ""; };
  const auto vs = [](const char* v) { return v && v[0] ? v : "null"; };
  const int w = sniprintf(out, cap,
                    "{\"slot\":%d,\"box\":%s%s%s,\"name\":%s%s%s,\"uid\":%s%s%s,\"label\":%s%s%s,\"folder\":%s%s%s,"
                    "\"stream\":%s%s%s,\"base\":%s,\"presumed\":%s,\"transport\":%d,\"midibridge\":%s,"
                    "\"clock\":{\"tracks\":%d,\"transport\":%d,\"pattern\":%d,\"bpm10\":%d,\"ticks\":%lu},"
                    "\"screen\":{\"open\":%s,\"client\":%s%s%s,\"stack\":%s,\"top\":%d,\"registered\":%d,\"caps\":%d,"
                    "\"keys\":%u,\"panel\":\"%s\",\"encoders\":%d,\"hellos\":%lu,\"frames\":%lu,\"popups\":%lu,\"testKeys\":%lu},"
                    "\"kv\":{\"project\":%lu,\"name\":%s%s%s,\"records\":%d,\"hellos\":%lu},\"locks\":{\"sets\":%d},"
                    "\"route\":{\"open\":%d},\"dsp\":{\"used\":%d},\"proc\":{\"used\":%d}}",
                    k, qs(word), vs(word ? b : nullptr), qs(word), qs(p ? q : nullptr), vs(p ? q : nullptr),
                    qs(p ? q : nullptr), qs(p && l.uid ? u : nullptr), vs(p && l.uid ? u : nullptr), qs(p && l.uid ? u : nullptr),
                    qs(lb), vs(lb), qs(lb), p ? "\"" : "", p ? (st ? st : "/.rytm") : "null", p ? "\"" : "",
                    qs(stream), vs(stream), qs(stream), core::device::g_base == &l ? "true" : "false",
                    presumed ? "true" : "false", tr, bridge_slot == k ? "true" : "false", c.tracks(), (int)c.transport(),
                    c.pattern(), (int)(c.bpm() * 10.0 + 0.5), (unsigned long)c.stats().ticks, sv.open ? "true" : "false",
                    qs(cl), vs(cl), qs(cl), sv.stack ? "true" : "false", sv.top == core::screen::kNone ? -1 : (int)sv.top,
                    sv.registered, sv.caps, (unsigned)sv.keys_table, core::screen::panel_of(k).name,
                    (int)core::screen::panel_of(k).encoders, (unsigned long)sv.hellos, (unsigned long)sv.frames,
                    (unsigned long)sv.popups, (unsigned long)scrtest_keys(k), (unsigned long)ks.project, qs(pn), vs(pn), qs(pn), ks.records,
                    (unsigned long)ks.hellos, lk.sets, rs.open, ds.used, procs);
  return w > 0 && w < cap ? w : 0;
}
int boxes_json(char* out, int cap, const char* const stream[2], bool rytm, int bridge_slot) {
  int n = sniprintf(out, cap, "\"boxes\":[");
  if (n <= 0 || n >= cap) return 0;
  for (int k = 0; k < core::device::kLinks; ++k) {
    if (k) { if (n + 1 >= cap) return 0; out[n++] = ','; out[n] = 0; }
    const int w = box_json(k, out + n, cap - n, stream[k], rytm, bridge_slot);
    if (w <= 0) return 0;
    n += w;
  }
  int w = sniprintf(out + n, cap - n, "]");
  return w > 0 && w < cap - n ? n + w : 0;
}
// /ws "boxes" (S8i): which box holds each slot, {"slots":[{"slot","box","name","uid","label","folder"} or null, ...]}; a
// small topic a client watches to learn which box@S / clock@S are worth showing. Plain reads (core 0, a web task)
int box_list_json(char* out, int cap, bool rytm) {
  int n = sniprintf(out, cap, "{\"slots\":[");
  if (n <= 0 || n >= cap) return 0;
  for (int k = 0; k < core::device::kLinks; ++k) {
    const core::device::Link& l = core::device::g_links[k];
    const core::device::Profile* p = __atomic_load_n(&l.held, __ATOMIC_RELAXED);
    if (p && l.presumed && !rytm) p = nullptr;   // as boxes_json: slot 0 presumed the Rytm's, shown once a Rytm is seen
    int w;
    if (!p) {
      w = sniprintf(out + n, cap - n, "%snull", k ? "," : "");
    } else {
      const char* st = __atomic_load_n(&l.state, __ATOMIC_RELAXED);
      char b[24], q[48], u[9] = "", lb[32];
      json_name(b, sizeof b, core::device::short_name(*p));
      json_name(q, sizeof q, p->name);
      if (l.uid) core::device::uid_text(l.uid, u);
      json_name(lb, sizeof lb, l.label[0] ? l.label : nullptr);
      w = sniprintf(out + n, cap - n, "%s{\"slot\":%d,\"box\":\"%s\",\"name\":\"%s\",\"uid\":%s%s%s,\"label\":%s%s%s,\"folder\":\"%s\"}",
                    k ? "," : "", k, b, q, u[0] ? "\"" : "", u[0] ? u : "null", u[0] ? "\"" : "", lb[0] ? "\"" : "",
                    lb[0] ? lb : "null", lb[0] ? "\"" : "", st ? st : "/.rytm");
    }
    if (w <= 0 || w >= cap - n) return 0;
    n += w;
  }
  int w = sniprintf(out + n, cap - n, "]}");
  return w > 0 && w < cap - n ? n + w : 0;
}
// /ws clock@k (S8i): slot k's own clock (core/clock), as its /status "boxes" entry's "clock"
int clock_json(int k, char* out, int cap) {
  if (k < 0 || k >= core::device::kLinks) return 0;
  const core::clock::Clock& c = core::clock::slot(k);
  return (int)wstopics::clock(c.tracks(), (int)c.transport(), c.pattern(), (int)(c.bpm() * 10.0 + 0.5),
                              (unsigned long)c.stats().ticks, out, (size_t)cap);
}
// /status "rec" (core/recstream, S8g): per box its counts, its transport and each stream not free as
// ["path", state, slot, channels, bits, frames, lost]; a stream still opening has no path yet ("")
int rec_json(char* out, int cap) {
  int n = sniprintf(out, cap, "\"rec\":[");
  for (int b = 0; b < core::recstream::kBoxes && n > 0 && n < cap; ++b) {
    const core::recstream::Stats s = core::recstream::stats(b);
    const unsigned t = core::recstream::transport(b);
    int m = sniprintf(out + n, cap - n, "%s{\"ready\":%s,\"transport\":%u,\"starts\":%u,\"opened\":%lu,\"refused\":%lu,"
                      "\"done\":%lu,\"failed\":%lu,\"endedGone\":%lu,\"endedFull\":%lu,\"writes\":%lu,\"bytes\":%lu,"
                      "\"lost\":%lu,\"streams\":[", b ? "," : "", core::recstream::ready(b) ? "true" : "false", t & 0xFF, t >> 8,
                      (unsigned long)s.opened, (unsigned long)s.refused, (unsigned long)s.done, (unsigned long)s.failed,
                      (unsigned long)s.ended_gone, (unsigned long)s.ended_full, (unsigned long)s.writes,
                      (unsigned long)s.bytes, (unsigned long)s.lost);
    if (m <= 0 || m >= cap - n) return 0;
    n += m;
    int k = 0;
    for (int i = 0; i < core::recstream::kStreams; ++i) {
      core::recstream::View v;
      if (!core::recstream::stream(b, i, &v) || v.state == core::recstream::kFree) continue;
      char path[sizeof v.path];
      json_name(path, sizeof path, v.path);
      m = sniprintf(out + n, cap - n, "%s[\"%s\",%u,%u,%u,%u,%lu,%lu]", k++ ? "," : "", path, (unsigned)v.state,
                    (unsigned)v.slot, (unsigned)v.channels, (unsigned)v.bits, (unsigned long)v.frames, (unsigned long)v.lost);
      if (m <= 0 || m >= cap - n) return 0;
      n += m;
    }
    m = sniprintf(out + n, cap - n, "]}");
    if (m <= 0 || m >= cap - n) return 0;
    n += m;
  }
  int m = sniprintf(out + n, cap - n, "]");
  return n > 0 && m > 0 && m < cap - n ? n + m : 0;
}

// The gate's recorder (core/recstream/rectest.h): rectest=<box> places it in the box's last processor slot, rectest=<box>:off
// takes it out. Gate only (docs/recorder.md "Pi wiring"); a slot core/dsp holds is refused.
namespace {
core::recstream::TransportRec g_rectest[core::recstream::kBoxes];
}
static bool rec_command(const char* p, char* out, int cap) {
  static const char* const kState[] = {"free", "opening", "recording", "closing", "done", "failed"};
  if (!strcmp(p, "rec")) {
    int n = 0;
    for (int b = 0; b < core::recstream::kBoxes && n >= 0 && n < cap; ++b) {
      const core::recstream::Stats s = core::recstream::stats(b);
      const unsigned t = core::recstream::transport(b);
      int w = sniprintf(out + n, cap - n, "%srec: box %d %s, transport %u (starts %u), opened %lu refused %lu done %lu failed %lu, "
                        "%lu KB, lost %lu", b ? " | " : "", b, core::recstream::ready(b) ? "ready" : "NOT ready", t & 0xFF,
                        t >> 8, (unsigned long)s.opened, (unsigned long)s.refused, (unsigned long)s.done,
                        (unsigned long)s.failed, (unsigned long)(s.bytes >> 10), (unsigned long)s.lost);
      if (w < 0) break;
      n += w;
      for (int i = 0; i < core::recstream::kStreams && n < cap; ++i) {
        core::recstream::View v;
        if (!core::recstream::stream(b, i, &v) || v.state == core::recstream::kFree) continue;
        w = sniprintf(out + n, cap - n, "; %s %s (slot %u, %lu frames, lost %lu)", v.path[0] ? v.path : "-",
                      v.state <= core::recstream::kFailed ? kState[v.state] : "?", (unsigned)v.slot,
                      (unsigned long)v.frames, (unsigned long)v.lost);
        if (w < 0) break;
        n += w;
      }
    }
    return true;
  }
  if (strncmp(p, "rectest=", 8)) return false;
  const int b = p[8] - '0';
  const bool off = !strcmp(p + 9, ":off");
  const int sl = core::proc::kSlots - 1;
  if (b < 0 || b >= core::recstream::kBoxes || (p[9] && !off)) {
    sniprintf(out, cap, "rectest: rectest=<box 0|1> or rectest=<box>:off");
    return true;
  }
  core::recstream::TransportRec& r = g_rectest[b];
  core::proc::Proc* held = core::proc::slot(b, sl);
  if (off) {
    if (held == &r) core::proc::clear_slot(b, sl);
    sniprintf(out, cap, "rectest: box %d slot %d %s (takes %u, refused %u)", b, sl, held == &r ? "cleared" : "not ours",
              r.takes(), r.refused());
    return true;
  }
  if (held == &r) {
    sniprintf(out, cap, "rectest: box %d slot %d already placed (takes %u)", b, sl, r.takes());
    return true;
  }
  if (held || !core::proc::released(b, sl)) {
    sniprintf(out, cap, "rectest: box %d slot %d is taken (%s)", b, sl, held ? held->name() : "being freed");
    return true;
  }
  r.reset("GATE");
  const bool ok = core::proc::register_slot(b, sl, &r);
  sniprintf(out, cap, "rectest: box %d slot %d %s: a take /rec/GATE/MAIN.wav in the box's folder on each START", b, sl,
            ok ? "placed" : "refused");
  return true;
}
namespace {
void (*s_left_gen)(int) = nullptr;   // core/generic's slot_left (gen::begin set it)
void (*s_left_pi)(int) = nullptr;
void slot_left_both(int s) {
  if (s_left_gen) s_left_gen(s);
  if (s_left_pi) s_left_pi(s);
}
}  // namespace
void on_slot_left(void (*f)(int)) {
  if (core::device::g_slot_left != slot_left_both) s_left_gen = core::device::g_slot_left, core::device::g_slot_left = slot_left_both;
  s_left_pi = f;
}
bool box_command(const char* p, void (*run)(void*, const char*), void* ctx) {
  const char* rest;
  const int s = core::device::box_prefix(p, &rest);
  if (s == -1) return false;
  if (s < 0) {
    core::log("console: %s: %s", p, rest);
    return true;
  }
  if (!strncmp(rest, "name=", 5)) {   // box=S:name=<text>: the box's name, in its UID folder's name.txt (design 2026-11-26)
    if (!core::device::set_label(s, rest + 5)) core::log("console: %s: not named (no UID folder, or an empty name)", p);
    return true;
  }
  core::device::Scope in(core::device::g_links[s]);
  run(ctx, rest);
  return true;
}

// The console's generic commands (core 3): gen (the router), clock (each slot's step clock), route (the audio route), proc (the
// slots), dsp / dsp? (the DSP library's slots / the library), rui (the screen; rui=on|off asks the Rytm to open / close
// the page)
bool generic_command(const char* p, char* out, int cap) {
  if (!strcmp(p, "gen")) {
    const core::gen::Stats g = core::gen::stats();
    sniprintf(out, cap, "gen: project \"%s\", messages %lu, dropped %lu (last %02x), hellos %lu, foreign %lu, other slot %lu",
              project(), (unsigned long)g.messages, (unsigned long)g.dropped, (unsigned)g.last_dropped,
              (unsigned long)g.hellos, (unsigned long)g.foreign, (unsigned long)g.other_slot);
    return true;
  }
  if (!strcmp(p, "clock")) {   // each slot's (S8a), the base slot's marked
    int n = 0;
    for (int i = 0; i < core::clock::kSlots && n < cap; ++i) {
      const core::clock::Clock& q = core::clock::slot(i);
      const core::clock::Stats c = q.stats();
      int w = sniprintf(out + n, cap - n, "%sclock %d%s: %d tracks, transport %d, pattern %d (queued %d), %d.%d BPM, ticks %lu states %lu bad %lu off-track %lu",
                        i ? "; " : "", i, i == core::clock::base_slot() ? " (base)" : "", q.tracks(), (int)q.transport(),
                        q.pattern(), q.queued(), (int)q.bpm(), (int)(q.bpm() * 10.0) % 10, (unsigned long)c.ticks,
                        (unsigned long)c.states, (unsigned long)c.bad, (unsigned long)c.off_track);
      if (w < 0) break;
      n += w;
    }
    return true;
  }
  if (!strcmp(p, "kv")) {
    const int box = core::device::cur().index;   // the box in hand (box=S:kv), else the base box's (S8a: per box)
    const core::kv::link::StoreStats k = core::kv::link::store_stats(box);
    const core::locks::Stats l = core::locks::stats(box);
    sniprintf(out, cap, "kv: slot %d: project %08lx, %d records, hellos %lu reads %lu writes %lu keeps %lu refused %lu (last %d); "
              "locks: %d sets, ops %lu bad %lu values %lu", box, (unsigned long)k.project, k.records,
              (unsigned long)k.hellos, (unsigned long)k.reads, (unsigned long)k.writes, (unsigned long)k.keeps,
              (unsigned long)k.refused, k.last_refused, l.sets, (unsigned long)l.ops, (unsigned long)l.bad,
              (unsigned long)l.values);
    return true;
  }
  // route / proc / dsp: slot 0's as before, then " | slot 1: ..." while the other box has anything there (S8d, per box)
  if (!strcmp(p, "route")) {   // the route's points: "3 SD>MAIN L 0 dB (owner 6)"
    int n = 0;
    for (int b = 0; b < core::route::kBoxes && n >= 0 && n < cap; ++b) {
      const core::route::Stats r = core::route::stats(b);
      if (b && !r.open && !r.routed) break;
      int w = sniprintf(out + n, cap - n, "%sroute: %d open, routed %lu moved %lu closed %lu refused %lu (last %d) gains %lu bad %lu",
                        b ? " | slot 1 " : "", r.open, (unsigned long)r.routed, (unsigned long)r.moved, (unsigned long)r.closed,
                        (unsigned long)r.refused, r.refused ? r.last_refused : -1, (unsigned long)r.gains, (unsigned long)r.ops_bad);
      if (w < 0) break;
      n += w;
      for (int i = 0; i < core::route::kPoints && n < cap; ++i) {
        const core::route::Point q = core::route::point(b, i);
        if (!q.open) continue;
        w = sniprintf(out + n, cap - n, "; %d %s>%s gain %u (owner %u)", i, core::route::in_name(b, q.src),
                      core::route::out_name(b, q.dst), (unsigned)q.gain, (unsigned)q.owner);
        if (w < 0) break;
        n += w;
      }
    }
    return true;
  }
  if (!strcmp(p, "proc")) {
    int n = 0;
    for (int b = 0; b < core::proc::kBoxes && n >= 0 && n < cap; ++b) {
      const core::proc::Stats s = core::proc::stats(b);
      if (b && !core::proc::any(b) && !s.blocks) break;
      int w = sniprintf(out + n, cap - n, "%sproc: params %lu dropped %lu blocks %lu, slots", b ? " | slot 1 " : "",
                        (unsigned long)s.params, (unsigned long)s.dropped, (unsigned long)s.blocks);
      if (w < 0) break;
      n += w;
      for (int i = 0; i < core::proc::kSlots && n < cap; ++i) {
        const core::proc::Proc* q = core::proc::slot(b, i);
        w = sniprintf(out + n, cap - n, " %d:%s", i, q ? q->name() : "-");
        if (w < 0) break;
        n += w;
      }
    }
    return true;
  }
  if (!strcmp(p, "dsp")) {   // the DSP library's slots: "0 DELAY (owner 6)", a fading one "3 FILTER (owner 6, fading)"
    static const char* const kState[] = {"", "", ", fading", ", releasing"};
    int n = 0;
    for (int b = 0; b < core::dsp::kBoxes && n >= 0 && n < cap; ++b) {
      const core::dsp::Stats d = core::dsp::stats(b);
      if (b && !d.used && !d.placed) break;
      int w = sniprintf(out + n, cap - n, "%sdsp: %d used, placed %lu freed %lu refused %lu (last %d) infos %lu bad %lu",
                        b ? " | slot 1 " : "", d.used, (unsigned long)d.placed, (unsigned long)d.freed, (unsigned long)d.refused,
                        d.refused ? d.last_refused : -1, (unsigned long)d.infos, (unsigned long)d.ops_bad);
      if (w < 0) break;
      n += w;
      for (int i = 0; i < core::dsp::kSlots && n < cap; ++i) {
        const core::dsp::SlotView v = core::dsp::slot(b, i);
        if (v.state == core::dsp::kEmpty) continue;
        w = sniprintf(out + n, cap - n, "; %d %s (owner %u%s)", i, v.block, (unsigned)v.owner, kState[v.state & 3]);
        if (w < 0) break;
        n += w;
      }
    }
    return true;
  }
  if (!strcmp(p, "code")) {   // shipped code: "code: 1 loaded ...; TGAIN 47005289 (owner 9, 1 slot)"
    const core::code::Stats c = core::code::stats();
    int n = sniprintf(out, cap, "code: %d loaded, offers %lu fast %lu refused %lu (last %d), card %lu blobs %lu KB",
                      core::code::loaded(), (unsigned long)c.offers, (unsigned long)c.fast, (unsigned long)c.refused,
                      c.refused ? c.last_refused : -1, (unsigned long)c.card_blobs, (unsigned long)(c.card_bytes >> 10));
    core::code::BlobView bv;
    for (int i = 0; n > 0 && n < cap && core::code::blob(i, &bv); ++i) {
      char hx[9];
      core::lib::hex(bv.hash, 4, hx);
      int w = sniprintf(out + n, cap - n, "; %s %s (owners %d %d, %d slots)", bv.name, hx, bv.owner, bv.owner1, bv.users);
      if (w < 0) break;
      n += w;
    }
    return true;
  }
  if (!strcmp(p, "webmods")) {   // mods' web bundles: "webmods: card 2 bundles 3 KB; slot 0 SCOPE 1a2b3c4d (owner 3) ..."
    const core::webmods::Stats w = core::webmods::stats();
    int n = sniprintf(out, cap, "webmods: card %lu bundles %lu KB, offers %lu fast %lu uploads %lu refused %lu (last %d)",
                      (unsigned long)w.card_bundles, (unsigned long)(w.card_bytes >> 10), (unsigned long)w.offers,
                      (unsigned long)w.fast, (unsigned long)w.uploads, (unsigned long)w.refused,
                      w.refused ? w.last_refused : -1);
    for (int b = 0; b < core::webmods::kBoxes && n > 0 && n < cap; ++b) {
      core::webmods::View v;
      for (int i = 0; n > 0 && n < cap && core::webmods::list(b, i, &v); ++i) {
        char hx[9];
        core::lib::hex(v.hash, 4, hx);
        int k = sniprintf(out + n, cap - n, "; slot %d %s %s (owner %d)", b, v.name, hx, v.owner);
        if (k < 0) break;
        n += k;
      }
    }
    return true;
  }
  if (!strcmp(p, "dsp?")) {   // the library: each block and its params
    int n = sniprintf(out, cap, "dsp library:");
    for (int i = 0; i < core::dsp::library_size() && n > 0 && n < cap; ++i) {
      const core::dsp::BlockInfo* b = core::dsp::library(i);
      int w = sniprintf(out + n, cap - n, "%s %s", i ? ";" : "", b->name);
      for (int k = 0; k < b->nparams && w >= 0 && n + w < cap; ++k)
        w += sniprintf(out + n + w, cap - n - w, " %d:%s", k, b->params[k].name);
      if (w < 0) break;
      n += w;
    }
    return true;
  }
  if (rec_command(p, out, cap)) return true;   // rec, rectest=<box>[:off] (core/recstream, S8g)
  if (!strcmp(p, "usba=thru") || !strcmp(p, "usba=off")) {
    core::devmidi::set_thru(p[5] == 't');
    sniprintf(out, cap, "usba: thru %s", core::devmidi::thru() ? "on" : "off");
    return true;
  }
  if (!strcmp(p, "usba")) {
    const core::devmidi::Stats d = core::devmidi::stats();
    int n = sniprintf(out, cap, "usba: thru %s, messages %lu forwarded %lu to slots %lu released %lu ignored %lu, devices",
                      core::devmidi::thru() ? "on" : "off", (unsigned long)d.messages, (unsigned long)d.forwarded,
                      (unsigned long)d.to_slots, (unsigned long)d.released, (unsigned long)d.ignored);
    for (int i = 0; i < core::devmidi::kSrcs && n > 0 && n < cap; ++i) {
      int w = sniprintf(out + n, cap - n, " %d:%s", i + 1, core::devmidi::present(i) ? core::devmidi::name(i) : "-");
      if (w < 0) break;
      n += w;
    }
    // what the boxes send there (S8b / S8f): senders (bit box x 4 + slot), the sole box (-1 none or both), per box
    const core::usbaout::Stats u = core::usbaout::stats();
    if (n > 0 && n < cap)
      sniprintf(out + n, cap - n, "; out: senders %03lx sole %d, channel %lu/%lu clock %lu/%lu refused %lu held both %lu "
                "none %lu, queued %lu dropped %lu", (unsigned long)core::usbaout::senders(), core::usbaout::sole_box(),
                (unsigned long)u.channel[0], (unsigned long)u.channel[1], (unsigned long)u.clock[0],
                (unsigned long)u.clock[1], (unsigned long)u.refused, (unsigned long)u.held_both,
                (unsigned long)u.held_none, (unsigned long)d.out, (unsigned long)d.out_dropped);
    return true;
  }
  if (!strcmp(p, "samples")) {   // each box's pool: "samples: box 0 ready, project 1a2b3c4d, 3 listed 3 loaded, 12/96 MB ..."
    int n = 0;
    for (int b = 0; b < core::samples::kBoxes && n >= 0 && n < cap; ++b) {
      const core::samples::Stats q = core::samples::stats(b);
      int w = sniprintf(out + n, cap - n, "%ssamples: box %d %s, project %08lx, %d listed %d loaded, %lu/%lu MB, adds %lu "
                        "drops %lu loads %lu fails %lu", b ? " | " : "", b, core::samples::ready(b) ? "ready" : "NOT ready",
                        (unsigned long)q.project, q.listed, q.ready, (unsigned long)(q.bytes_used >> 20),
                        (unsigned long)(q.bytes_total >> 20), (unsigned long)q.adds, (unsigned long)q.drops,
                        (unsigned long)q.loads, (unsigned long)q.fails);
      if (w < 0) break;
      n += w;
    }
    return true;
  }
  if (!strcmp(p, "browse")) {
    const core::browse::Stats b = core::browse::stats();
    sniprintf(out, cap, "browse: asks %lu, listings %lu (%lu entries, %lu messages), superseded %lu, folders %d, left out "
              "%lu, errors %lu", (unsigned long)b.asks, (unsigned long)b.listings, (unsigned long)b.entries,
              (unsigned long)b.messages, (unsigned long)b.superseded, b.folders, (unsigned long)b.left_out,
              (unsigned long)b.errors);
    return true;
  }
  if (!strcmp(p, "rui=on") || !strcmp(p, "rui=off")) {
    core::screen::request(p[5] == 'n');
    sniprintf(out, cap, "rui: page %s requested%s", p[5] == 'n' ? "open" : "close",
              core::screen::client() ? "" : " (no client: the Rytm's page closes again)");
    return true;
  }
  if (!strcmp(p, "rui")) {
    const core::screen::Stats s = core::screen::stats();
    sniprintf(out, cap, "rui: %s, client %s, caps %d, hellos %lu, opens %lu closes %lu, frames %lu tiles %lu bytes %lu "
              "alive %lu, keys %lu encs %lu, splashes %lu popups %lu, bad %lu",
              core::screen::open() ? "open" : "closed", core::screen::client() ? core::screen::client()->name : "none",
              core::screen::caps(), (unsigned long)s.hellos, (unsigned long)s.opens, (unsigned long)s.closes,
              (unsigned long)s.frames, (unsigned long)s.tiles, (unsigned long)s.bytes, (unsigned long)s.keepalives,
              (unsigned long)s.keys, (unsigned long)s.encs, (unsigned long)s.splashes,
              (unsigned long)core::screen::popups(), (unsigned long)s.bad);
    return true;
  }
  return false;
}

}  // namespace bridge
