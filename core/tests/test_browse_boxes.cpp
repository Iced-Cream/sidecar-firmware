// core/tests/test_browse_boxes.cpp - card browse with two boxes asking at once (S8 gap 3, 2026-11-29): each box slot has
// its own ask and its own answer, so the other box's ask in the middle of a listing never takes over: both boxes get their
// whole listing, each on its own link. A box's own newer ask still drops its older one; a box that leaves its slot has its
// ask dropped. Each case runs both ways round (slot 0 first, then slot 1 first): slot 0 and slot 1 behave the same.
// The Rytm on the host link (slot 0), an A4 on the second box's link (slot 1), through core/generic as in
// test_slots_symmetric; the card is read on the control side here (no card core), kStepEntries a step.
#include <sys/stat.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "browse/browse.h"
#include "check.h"
#include "device/a4.h"
#include "device/device.h"
#include "generic/generic.h"
#include "hooks.h"
#include "platform.h"

namespace core { void host_fake_time(bool on, uint64_t us); }
using namespace core;
using Msgs = std::vector<std::vector<uint8_t>>;

static Msgs g_out[2];
static void out0(const uint8_t* m, int n) { g_out[0].emplace_back(m, m + n); }
static void out1(const uint8_t* m, int n) { g_out[1].emplace_back(m, m + n); }
static void in(int t, std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xF0, 0x7D, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xF7);
  gen::sysex_link(t, m.data(), (int)m.size());
}
static void ask(int t, int f) { in(t, {browse::kCmdList, (uint8_t)(f >> 7 & 0x7F), (uint8_t)(f & 0x7F)}); }
static void clear() { g_out[0].clear(), g_out[1].clear(); }
static void settle() { for (int i = 0; i < 400; ++i) browse::host_step(8); }
static void touch(const std::string& p, int bytes) {
  FILE* f = fopen(p.c_str(), "wb");
  for (int i = 0; i < bytes; ++i) fputc(0, f);
  fclose(f);
}

// a link's 0E messages as listings: each listing's messages in order (first 0, 6, 12 ...), no gap, ending at its total
struct Listing { int folder = -1, total = -1, messages = 0; std::vector<std::string> names; };
static std::vector<Listing> listings(const Msgs& o) {
  std::vector<Listing> v;
  for (auto& m : o) {
    if (m.size() < 14 || m[4] != browse::kCmdListing) continue;
    int folder = m[5] << 7 | m[6], first = m[9] << 7 | m[10], total = m[11] << 7 | m[12];
    if (first == 0) v.emplace_back(), v.back().folder = folder, v.back().total = total;
    CHECK(!v.empty());
    Listing& l = v.back();
    CHECK(l.folder == folder && l.total == total && first == (int)l.names.size());
    ++l.messages;
    size_t p = 13;
    while (p + 8 <= m.size() - 1) {
      int n = m[p + 7];
      l.names.emplace_back((const char*)&m[p + 8], n);
      p += 8 + n;
    }
    CHECK(m.back() == 0xF7 && p == m.size() - 1);
  }
  return v;
}
// exactly one whole listing of folder f, with total entries
static bool one(const Msgs& o, int f, int total) {
  std::vector<Listing> v = listings(o);
  return v.size() == 1 && v[0].folder == f && v[0].total == total && (int)v[0].names.size() == total;
}

static int g_big = -1;   // the big folder's number (from the root's listing)
constexpr int kBig = 100;   // entries in it: four card steps of 32, seventeen messages of six
constexpr int kRoot = 3;    // Big, Small, r.wav

// The other box asks while the first box's listing is still being read off the card: both get theirs.
static void while_reading(int a, int b) {
  clear();
  ask(a, g_big);
  CHECK(browse::host_step(8) == 0);   // one card step: 32 of 100 read, nothing to send yet
  ask(b, 0);
  settle();
  CHECK(one(g_out[a], g_big, kBig));
  CHECK(one(g_out[b], 0, kRoot));
}
// The other box asks while the first box's answer is part sent: the first box's goes on to the end, the other's follows.
static void while_sending(int a, int b) {
  clear();
  ask(a, g_big);
  int sent = 0;
  for (int i = 0; i < 20 && !sent; ++i) sent = browse::host_step(2);
  CHECK(sent == 2 && listings(g_out[a]).size() == 1 && listings(g_out[a])[0].messages == 2);
  ask(b, g_big);
  settle();
  CHECK(one(g_out[a], g_big, kBig));
  CHECK(one(g_out[b], g_big, kBig));
}
// Both boxes ask at once, the same step: both answered, each with its own folder.
static void together(int a, int b) {
  clear();
  ask(a, 0);
  ask(b, g_big);
  settle();
  CHECK(one(g_out[a], 0, kRoot));
  CHECK(one(g_out[b], g_big, kBig));
}
// A box's own newer ask still drops its older one (and leaves the other box's alone).
static void own_newer(int a, int b) {
  clear();
  ask(b, g_big);
  ask(a, g_big);
  CHECK(browse::host_step(8) == 0);
  ask(a, 0);
  settle();
  CHECK(one(g_out[a], 0, kRoot));
  CHECK(one(g_out[b], g_big, kBig));
}
// A box that leaves its slot has its ask dropped: nothing goes out on its link, the other box's answer comes whole.
static void left(int a, int b) {
  clear();
  ask(b, g_big);
  ask(a, g_big);
  CHECK(browse::host_step(8) == 0);
  browse::slot_left(a);
  settle();
  CHECK(listings(g_out[a]).empty());
  CHECK(one(g_out[b], g_big, kBig));
  // the next ask in that slot is answered as usual
  clear();
  ask(a, 0);
  settle();
  CHECK(one(g_out[a], 0, kRoot) && g_out[b].empty());
}

int main() {
  char tmpl[] = "/tmp/core-browse-boxes-XXXXXX";
  CHECK(mkdtemp(tmpl));
  std::string root = std::string(tmpl) + "/Samples";
  mkdir(root.c_str(), 0755);
  mkdir((root + "/Big").c_str(), 0755);
  mkdir((root + "/Small").c_str(), 0755);
  touch(root + "/r.wav", 10);
  for (int i = 0; i < kBig; ++i) touch(root + "/Big/f" + std::to_string(100 + i) + ".wav", i);
  host_set_card(tmpl);
  host_fake_time(true, 1000000);
  hooks.to_rytm = out0;
  CHECK(gen::begin());
  device::set_out(1, out1);
  device::rytm_on_usb(true);   // slot 0 the base slot
  in(0, {0x35, 1, 0, 100, 1});
  in(1, {device::kCmdHello, 1, (uint8_t)(device::kIdA4 >> 7), (uint8_t)(device::kIdA4 & 0x7F), device::kProto, 'A', '4'});
  CHECK(device::g_links[1].box == &device::kA4 && device::g_base == &device::g_links[0]);

  // the root, from each box: the same folder numbers for both (the folder table is the Pi's)
  for (int t = 0; t < 2; ++t) {
    clear();
    ask(t, 0);
    settle();
    std::vector<Listing> v = listings(g_out[t]);
    CHECK(v.size() == 1 && v[0].total == kRoot && v[0].names[0] == "Big" && g_out[1 - t].empty());
  }
  {
    // the Big folder's number: the first entry's id
    clear();
    ask(0, 0);
    settle();
    const std::vector<uint8_t>& m = g_out[0][0];
    CHECK(m[13] == 1);
    g_big = m[14] << 7 | m[15];
    CHECK(g_big > 0);
  }

  for (int a = 0; a < 2; ++a) {
    const int b = 1 - a;
    while_reading(a, b);
    while_sending(a, b);
    together(a, b);
    own_newer(a, b);
    left(a, b);
  }
  printf("  per box: the other box's ask mid-read and mid-send, both at once, a box's newer ask, a box gone; both ways\n");
  printf("test_browse_boxes: PASS\n");
  return 0;
}
