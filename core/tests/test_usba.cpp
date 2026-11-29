// core/tests/test_usba.cpp - S8b, the USB-A MIDI devices with two boxes (scope section 8, decided 2026-11-28):
//   input (core/devmidi): every device's MIDI to both box slots' forwards, like a thru chain; one slot without a forward;
//     held notes' note-offs to both at thru off and at an unplug; usba=off stops both;
//   output rules (core/usbaout): both boxes' channel messages merged, nothing but channel messages that way; a box's
//     clock and transport only while its senders alone are registered (one / both / none), relayed as-is with nothing
//     made up at a change of sender; a box leaving ends its senders.
#include <stdio.h>
#include <vector>

#include "check.h"
#include "../devmidi/devmidi.h"
#include "../usbaout/usbaout.h"

using namespace core;

static uint32_t pack(uint8_t s, uint8_t a, uint8_t b) { return (uint32_t)s << 16 | (uint32_t)a << 8 | b; }
static std::vector<uint32_t> g_box[2];
static void fwd0(uint8_t s, uint8_t a, uint8_t b) { g_box[0].push_back(pack(s, a, b)); }
static void fwd1(uint8_t s, uint8_t a, uint8_t b) { g_box[1].push_back(pack(s, a, b)); }

struct Out { int dst; uint32_t m; };
static std::vector<Out> g_chan;
static bool g_chan_full;
static bool chan_out(int dst, uint8_t s, uint8_t a, uint8_t b) {
  if (g_chan_full) return false;
  g_chan.push_back({dst, pack(s, a, b)});
  return true;
}
static std::vector<uint8_t> g_rt;
static void rt_out(uint8_t s) { g_rt.push_back(s); }

static void input() {
  for (auto& v : g_box) v.clear();
  devmidi::set_forward(0, fwd0);
  devmidi::set_forward(1, fwd1);
  devmidi::plugged(0, true, "KEYS");
  devmidi::plugged(1, true, "PADS");
  // thru to both boxes, the same stream in the same order: notes, CCs, clock and transport; no song position
  devmidi::midi(0, 0x90, 60, 100);
  devmidi::midi(1, 0xB3, 7, 90);
  devmidi::midi(0, 0xFA, 0, 0);
  devmidi::midi(0, 0xF8, 0, 0);
  devmidi::midi(0, 0xF2, 1, 2);
  const std::vector<uint32_t> want = {pack(0x90, 60, 100), pack(0xB3, 7, 90), pack(0xFA, 0, 0), pack(0xF8, 0, 0)};
  CHECK(g_box[0] == want && g_box[1] == want);
  CHECK(devmidi::stats().forwarded == 8 && devmidi::stats().messages == 4);
  // a box slot with no forward (no second box): the first still hears everything
  devmidi::set_forward(1, nullptr);
  devmidi::midi(1, 0x91, 62, 80);
  CHECK(g_box[0].size() == 5 && g_box[0][4] == pack(0x91, 62, 80) && g_box[1].size() == 4);
  devmidi::set_forward(1, fwd1);
  devmidi::set_forward(5, fwd1);   // no such slot: nothing changes
  devmidi::set_forward(-1, fwd1);
  // thru off (usba=off): both boxes get the held notes' note-offs (60 on ch 1 from KEYS, 62 on ch 2 from PADS; the
  // second box gets 62's though it came while it had no forward: harmless), then nothing more
  for (auto& v : g_box) v.clear();
  devmidi::set_thru(false);
  const std::vector<uint32_t> offs = {pack(0x80, 60, 0), pack(0x81, 62, 0)};
  CHECK(g_box[0] == offs && g_box[1] == offs);
  devmidi::midi(0, 0x90, 64, 70);
  devmidi::midi(0, 0xF8, 0, 0);
  CHECK(g_box[0].size() == 2 && g_box[1].size() == 2);
  // thru on, KEYS unplugged with 60 and 64 still held: both boxes get their note-offs
  devmidi::set_thru(true);
  for (auto& v : g_box) v.clear();
  devmidi::plugged(0, false, nullptr);
  const std::vector<uint32_t> keys_off = {pack(0x80, 60, 0), pack(0x80, 64, 0)};
  CHECK(g_box[0] == keys_off && g_box[1] == keys_off);
  // PADS (62 on ch 2 still held) unplugged: both again
  for (auto& v : g_box) v.clear();
  devmidi::plugged(1, false, nullptr);
  CHECK(g_box[0].size() == 1 && g_box[0] == g_box[1] && g_box[0][0] == pack(0x81, 62, 0));
  // the single-box call is slot 0's
  devmidi::set_forward(nullptr);
  devmidi::plugged(0, true, "KEYS");
  for (auto& v : g_box) v.clear();
  devmidi::midi(0, 0x90, 40, 1);
  CHECK(g_box[0].empty() && g_box[1].size() == 1);
  devmidi::plugged(0, false, nullptr);
  printf("  input: thru to both boxes, held notes released to both\n");
}

static void senders() {
  usbaout::reset();
  CHECK(usbaout::senders() == 0 && usbaout::sole_box() == -1 && !usbaout::sends(0) && !usbaout::sends(1));
  usbaout::set_sender(1, 2, true);
  usbaout::set_sender(1, 2, true);   // idempotent
  CHECK(usbaout::senders() == 1u << (1 * usbaout::kSenders + 2) && usbaout::sole_box() == 1 && usbaout::sends(1));
  usbaout::set_sender(1, 0, true);
  usbaout::set_sender(1, 2, false);   // one of box 1's two senders stops: box 1 still sends
  CHECK(usbaout::sole_box() == 1);
  usbaout::set_sender(0, 3, true);
  CHECK(usbaout::sole_box() == -1 && usbaout::sends(0) && usbaout::sends(1));
  usbaout::gone(1);
  CHECK(usbaout::sole_box() == 0 && !usbaout::sends(1));
  usbaout::set_sender(2, 0, true);   // no such box or slot: nothing changes
  usbaout::set_sender(0, usbaout::kSenders, true);
  usbaout::gone(7);
  CHECK(usbaout::senders() == 1u << 3);
  printf("  senders: per box and slot, idempotent, a box gone ends its own\n");
}

static void merge() {
  usbaout::reset();
  // nowhere to go yet: refused
  CHECK(!usbaout::channel(0, usbaout::kAll, 0x90, 60, 100) && usbaout::stats().refused == 1);
  usbaout::set_channel_out(chan_out);
  // both boxes' channel messages reach the devices in the order they came, each to the dst its mod chose
  CHECK(usbaout::channel(0, usbaout::kAll, 0x90, 60, 100));
  CHECK(usbaout::channel(1, 2, 0x91, 48, 90));
  CHECK(usbaout::channel(1, usbaout::kAll, 0xB1, 74, 200));   // data bytes kept to 7 bits
  CHECK(usbaout::channel(0, usbaout::kAll, 0x80, 60, 0));
  CHECK(g_chan.size() == 4);
  CHECK(g_chan[0].dst == 0 && g_chan[0].m == pack(0x90, 60, 100));
  CHECK(g_chan[1].dst == 2 && g_chan[1].m == pack(0x91, 48, 90));
  CHECK(g_chan[2].dst == 0 && g_chan[2].m == pack(0xB1, 74, 200 & 0x7F));
  CHECK(g_chan[3].m == pack(0x80, 60, 0));
  CHECK(usbaout::stats().channel[0] == 2 && usbaout::stats().channel[1] == 2);
  // the channel path does not depend on the senders (they rule the clock only)
  CHECK(usbaout::senders() == 0);
  // nothing but channel messages: no clock, no transport, no SysEx, no running data; no box or dst out of range
  CHECK(!usbaout::channel(0, usbaout::kAll, 0xF8, 0, 0));
  CHECK(!usbaout::channel(0, usbaout::kAll, 0xFA, 0, 0));
  CHECK(!usbaout::channel(0, usbaout::kAll, 0xF0, 0, 0));
  CHECK(!usbaout::channel(0, usbaout::kAll, 0x40, 0, 0));
  CHECK(!usbaout::channel(2, usbaout::kAll, 0x90, 1, 1));
  CHECK(!usbaout::channel(0, 5, 0x90, 1, 1));
  CHECK(!usbaout::channel(0, -1, 0x90, 1, 1));
  CHECK(g_chan.size() == 4 && usbaout::stats().refused == 8);
  // a full queue: dropped and counted, not counted as sent
  g_chan_full = true;
  CHECK(!usbaout::channel(1, usbaout::kAll, 0x90, 1, 1));
  g_chan_full = false;
  CHECK(usbaout::stats().refused == 9 && usbaout::stats().channel[1] == 2);
  printf("  merge: both boxes' channel messages to the devices, nothing else that way\n");
}

static void clock_rule() {
  usbaout::reset();
  usbaout::set_realtime_out(rt_out);
  g_rt.clear();
  // none: no box sends, no clock from either
  CHECK(!usbaout::realtime(0, 0xFA) && !usbaout::realtime(1, 0xF8));
  CHECK(g_rt.empty() && usbaout::stats().held_none == 2);
  // one: box 1 alone sends; its clock and transport go, box 0's do not
  usbaout::set_sender(1, 0, true);
  CHECK(usbaout::realtime(1, 0xFA));
  CHECK(usbaout::realtime(1, 0xF8));
  CHECK(!usbaout::realtime(0, 0xF8));
  CHECK(usbaout::realtime(1, 0xFB));
  CHECK(usbaout::realtime(1, 0xFC));
  CHECK((g_rt == std::vector<uint8_t>{0xFA, 0xF8, 0xFB, 0xFC}));
  CHECK(usbaout::stats().clock[1] == 4 && usbaout::stats().clock[0] == 0 && usbaout::stats().held_none == 3);
  // only F8 FA FB FC: song position and the rest are not this path's
  CHECK(!usbaout::realtime(1, 0xF2) && !usbaout::realtime(1, 0xFE) && !usbaout::realtime(1, 0x90));
  CHECK(g_rt.size() == 4);
  // both: box 0 starts sending too; no clock from either. Nothing is made up at the change (box 1's devices got FA and
  // F8s, no FC is sent for them)
  g_rt.clear();
  usbaout::set_sender(0, 2, true);
  CHECK(g_rt.empty());
  CHECK(!usbaout::realtime(0, 0xF8) && !usbaout::realtime(1, 0xF8) && !usbaout::realtime(1, 0xFC));
  CHECK(g_rt.empty() && usbaout::stats().held_both == 3);
  // one again: box 1 leaves its slot; box 0's clock goes from its next byte on, as it comes (an F8 mid-run, no FA made)
  usbaout::gone(1);
  CHECK(g_rt.empty());
  CHECK(!usbaout::realtime(1, 0xF8));
  CHECK(usbaout::realtime(0, 0xF8));
  CHECK((g_rt == std::vector<uint8_t>{0xF8}));
  // box 0's sender stops: none again
  usbaout::set_sender(0, 2, false);
  CHECK(!usbaout::realtime(0, 0xF8) && g_rt.size() == 1);
  // no realtime output wired: nothing goes, nothing claims it did
  usbaout::set_realtime_out(nullptr);
  usbaout::set_sender(0, 0, true);
  CHECK(!usbaout::realtime(0, 0xF8));
  printf("  clock: one sender's box only, none with both or none, relayed as-is\n");
}

int main() {
  input();
  senders();
  merge();
  clock_rule();
  printf("test_usba: PASS\n");
  return 0;
}
