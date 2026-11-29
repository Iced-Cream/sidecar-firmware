// core/tests/test_device.cpp - the device profiles and the hello (core/device/device.h) in the generic engine: the Rytm
// the default; an unknown hello or another protocol told so; a known box taken at its hello (its output filtered, its
// reports translated into the engine's 0x04 / 0x03 / 0x11 by its table, its other messages dropped); the Rytm's 35
// giving the link back; two slots by attach order (S2, S4 of the generic two-box port): a box's hello takes the lowest free
// slot in its own folder at once (no restart, nothing written), on the host link or the second box's transport; each slot's
// answers to its own transport; the Digitakt's and the A4's profiles registered. test_attach_order has the order's cases.
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>   // mkdtemp
#include <vector>

#include "check.h"
#include "device/device.h"
#include "device/audio.h"
#include "device/a4.h"
#include "device/digitakt.h"
#include "fmt/fmt.h"
#include "generic/generic.h"
#include "hooks.h"
#include "platform.h"

using namespace core;

static int g_restarts = 0;
static std::vector<std::vector<uint8_t>> g_out;
static void out(const uint8_t* m, int n) { g_out.emplace_back(m, m + n); }
static void send(const std::vector<uint8_t>& m) { gen::sysex(m.data(), (int)m.size()); }
static std::vector<uint8_t> sidecar(std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xf0, 0x7d, 0x52, 0x54};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xf7);
  return m;
}
static constexpr uint16_t kBoxId = 0x3F00;   // the range for private tests (docs/device-profiles.md)
// Two tracks, three parameters: P1 fixed 12, P2 from its parameter 2, P3 from 0, P4 fixed 33
static const device::Profile kBox = {
    kBoxId, "Test box", 0x1234, 0x0001,
    4, 2, 3,
    {0x7D, 'T', 'B'},
    0x61, 0x62, 0x63,
    0,
    0x00, 0,   // the voice byte's machine (0: the old engine's PLAITS)
    {-1, 2, 0, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1},
    {12, 0, 0, 33, 64, 64, 64, 100, 64, 64, 0, 0, 0, 120, 0, 100},
    {1u << 0x15},   // of the engine's messages it takes only 15
    nullptr};
static std::vector<uint8_t> box(std::vector<uint8_t> body) {
  std::vector<uint8_t> m = {0xf0, 0x7d, 'T', 'B'};
  m.insert(m.end(), body.begin(), body.end());
  m.push_back(0xf7);
  return m;
}
static std::vector<uint8_t> hello(int id, int proto = 1) {
  return sidecar({device::kCmdHello, 1, (uint8_t)(id >> 7), (uint8_t)(id & 0x7f), (uint8_t)proto, 'T', 'B'});
}

static bool exists_on_card(const char* card, const char* path) {
  struct stat st;
  return stat((std::string(card) + path).c_str(), &st) == 0;
}

int main() {
  char tmpl[] = "/tmp/core-device-XXXXXX";
  CHECK(mkdtemp(tmpl));
  host_set_card(tmpl);
  hooks.to_rytm = ::out;
  CHECK(gen::begin());

  // the default: the Rytm, nothing in between
  CHECK(!device::foreign() && device::active().id == device::kIdRytm && hooks.to_rytm == ::out);
  CHECK(device::rytm().tracks == 12 && device::rytm().usb_vid == 0x1935 && device::rytm().usb_pid == 0x0b48);
  CHECK(device::rytm().audio && device::rytm().audio->channels == 12);

  // a hello nobody knows, or of another protocol: told so, the Rytm stays
  send(hello(0x1234));
  CHECK(g_out.size() == 1 && g_out[0][4] == device::kCmdHello && g_out[0].size() == 10 && g_out[0][8] == device::kUnknown);
  CHECK(!device::foreign());
  CHECK(device::add(&kBox) && !device::add(&kBox));   // the id is taken the second time
  g_out.clear();
  send(hello(kBoxId, 9));
  CHECK(g_out.size() == 1 && g_out[0][8] == device::kBadProto && !device::foreign());

  // its hello: answered, and it is the box from here on
  g_out.clear();
  send(hello(kBoxId));
  CHECK(g_out.size() == 1 && g_out[0][6] == kBoxId >> 7 && g_out[0][7] == (kBoxId & 0x7f) && g_out[0][8] == device::kOk);
  CHECK(device::foreign() && device::active().id == kBoxId && hooks.to_rytm != ::out);

  // its trig through the table: the engine's 0x04 on voice 1, P1 fixed, P2 its c, P3 its a, P4 fixed
  {
    std::vector<uint8_t> t = box({0x61, 1, 48, 127, 10, 0, 20, 64, 30, 0});
    const uint8_t* d = t.data();
    int len = (int)t.size();
    uint8_t m[device::kMaxMessage];
    CHECK(device::translate(device::cur(), d, len, m) && d == m && len == 43);
    CHECK(m[4] == 0x04 && m[5] == 1 && m[6] == 48 && m[7] == 127);
    CHECK(m[8] == 12 && m[10] == 30 && m[11] == 0 && m[12] == 10 && m[14] == 33);
    std::vector<uint8_t> off = box({0x63, 1});
    d = off.data(), len = (int)off.size();
    CHECK(device::translate(device::cur(), d, len, m) && len == 7 && m[4] == 0x11 && m[5] == 1);
    std::vector<uint8_t> past = box({0x61, 2, 48, 100, 1, 0, 2, 0, 3, 0});   // a track past its voices
    d = past.data(), len = (int)past.size();
    uint32_t d0 = device::dropped();
    CHECK(!device::translate(device::cur(), d, len, m) && device::dropped() == d0 + 1);
  }
  // the engine's messages to it: only what its profile takes
  g_out.clear();
  const uint8_t juno[8] = {0xf0, 0x7d, 0x52, 0x54, 0x15, 0, 0, 0xf7}, other[8] = {0xf0, 0x7d, 0x52, 0x54, 0x14, 1, 0, 0xf7};
  uint32_t d1 = device::dropped();
  to_rytm(juno, 8);
  to_rytm(other, 8);
  CHECK(g_out.size() == 1 && g_out[0][4] == 0x15 && device::dropped() == d1 + 1);
  // a Rytm plugged in: its hello 35 gives it back; the output is the platform's again
  send(sidecar({0x35, 1, 0, 100, 3}));
  CHECK(!device::foreign() && hooks.to_rytm == ::out && device::active().id == device::kIdRytm);

  // reset() from a box
  send(hello(kBoxId));
  CHECK(device::foreign());
  device::reset();
  CHECK(!device::foreign() && hooks.to_rytm == ::out);

  // a box with a state folder of its own: its folder from its hello on, in slot 0 (the first box: the presumed Rytm's slot);
  // nothing restarts, no choice is written;
  // the Rytm's folder not touched, the Pi's files stay
  static const device::Profile kBox2 = [] { device::Profile p = kBox; p.id = kBoxId + 1; p.state_dir = "/.boxtest"; return p; }();
  CHECK(device::add(&kBox2));
  mkdir((std::string(tmpl) + "/.rytm").c_str(), 0755);
  hooks.device_restart = [] { ++g_restarts; };
  g_out.clear();
  send(hello(kBoxId + 1));
  CHECK(g_out.size() == 1 && g_out[0][8] == device::kOk && device::foreign() && device::active().id == kBoxId + 1);
  CHECK(device::cur().index == 0 && !strcmp(device::cur().state, "/.boxtest") && !device::g_links[1].state);
  for (int k = 0; k < 100; ++k) gen::idle_save();
  CHECK(g_restarts == 0 && !exists_on_card(tmpl, "/.rytm/device"));
  {
    Fs fs;
    File f;
    CHECK(fs.mkdir("/.rytm/store") && f.open("/.rytm/store/P.txt", kWrite) && f.write("x", 1) == 1);
    f.close();
    CHECK(f.open("/.sidecar/wifi.txt", kWrite));
    f.close();
    CHECK(exists_on_card(tmpl, "/.boxtest/store/P.txt") && !exists_on_card(tmpl, "/.rytm/store/P.txt"));
    CHECK(exists_on_card(tmpl, "/.sidecar/wifi.txt") && !exists_on_card(tmpl, "/.boxtest/wifi.txt"));
    CHECK(f.open("/.rytm/store/P.txt", kRead));   // the engine's own path reads it back
    f.close();
    {   // a free slot (no folder: /.rytm's paths as they are), named, at the same time
      device::Scope s1(device::g_links[1]);
      CHECK(!fs.exists("/.rytm/store/P.txt"));
    }
  }
  g_out.clear();
  send(hello(kBoxId + 1));   // its periodic hello: the same
  CHECK(g_out.size() == 1 && g_out[0][8] == device::kOk);
  // a Rytm plugged in now on the same transport: the box before it left (slot 0 still its until the next idle pass), the
  // Rytm takes the free slot 1, /.rytm, and is the base; no restart
  send(sidecar({0x35, 1, 0, 100, 3}));
  CHECK(!device::foreign() && !device::cur().state && device::cur().index == 1 && hooks.to_rytm == ::out && g_restarts == 0);
  CHECK(!device::held(0) && !strcmp(device::g_links[0].state, "/.boxtest"));   // (its folder kept for writes still queued)
  {
    char b[64];
    const char* p = "/.rytm/store/P.txt";
    CHECK(device::state_path(p, b, sizeof b) == p);   // the Rytm's paths: the very pointer
  }

  // Two transports at once: the Rytm on the host link (slot 0, her 35 first), a box on the second box's USB MIDI (transport 1,
  // slot 1). Each is handled as its own slot's, in its own folder, and each slot's answers go back on its own transport.
  {
    static std::vector<std::vector<uint8_t>> out1;
    out1.clear();
    device::reset();
    device::set_out(1, [](const uint8_t* m, int n) { out1.emplace_back(m, m + n); });
    auto send1 = [](const std::vector<uint8_t>& m) { gen::sysex_link(1, m.data(), (int)m.size()); };
    send(sidecar({0x35, 1, 0, 100, 3}));   // the Rytm's hello on the host link: slot 0 hers
    CHECK(device::rytm_slot() == 0 && !device::g_links[0].presumed);
    g_out.clear();
    send1(hello(kBoxId + 1));
    CHECK(g_out.empty() && out1.size() == 1 && out1[0][8] == device::kOk);   // the answer on the box's own transport
    CHECK(device::g_links[1].box == &kBox2 && !strcmp(device::g_links[1].state, "/.boxtest") && !device::g_links[0].box);
    {   // the engine's messages: to the slot in hand, through that box's filter (kBox takes 15 only)
      g_out.clear(), out1.clear();
      { device::Scope s1(device::g_links[1]); to_rytm(juno, 8); to_rytm(other, 8); }
      CHECK(g_out.empty() && out1.size() == 1 && out1[0][4] == 0x15);
      { device::Scope s0(device::g_links[0]); to_rytm(other, 8); }
      CHECK(g_out.size() == 1 && g_out[0][4] == 0x14 && out1.size() == 1);   // the Rytm: everything
    }
    {   // each slot's files in its own folder at once (the card queue's requests carry the slot they were queued for)
      Fs fs;
      File f;
      { device::Scope s1(device::g_links[1]); CHECK(f.open("/.rytm/store/Q.txt", kWrite) && f.write("1", 1) == 1); f.close(); }
      { device::Scope s0(device::g_links[0]); CHECK(fs.mkdir("/.rytm/store") && f.open("/.rytm/store/Q.txt", kWrite) && f.write("0", 1) == 1); f.close(); }
      CHECK(exists_on_card(tmpl, "/.boxtest/store/Q.txt") && exists_on_card(tmpl, "/.rytm/store/Q.txt"));
    }
    device::set_out(1, nullptr);   // the second box's USB MIDI gone: slot 1 free again, the Rytm stays slot 0
    CHECK(!device::held(1) && device::rytm_slot() == 0);
    for (int k = 0; k < 3; ++k) gen::idle_save();
    g_out.clear();
    send(hello(kBoxId));           // a box on the host link now: the Rytm there left, the box takes the lowest free slot
    CHECK(g_out.size() == 1 && g_out[0][8] == device::kOk && device::slot_held_by(&kBox) >= 0 && device::rytm_slot() < 0);
    device::reset();
    // a lone A4 as the host link (the Pi's kernel.cpp): its hello takes slot 0 for transport 0. Its remote UI keeps the slot
    // against a 35 while it is there; once its USB MIDI goes (transport_gone), a Rytm plugged in there takes a slot of her own
    g_out.clear();
    send(hello(device::kIdA4));
    CHECK(g_out.size() == 1 && g_out[0][8] == device::kOk && device::g_links[0].box == &device::kA4 && device::cur().index == 0);
    send(sidecar({0x35, 1, 0, 100, 3}));
    CHECK(device::g_links[0].box == &device::kA4);
    device::transport_gone(0);
    CHECK(!device::held(0) && !device::held(1) && device::route_of(0) == -1);
    for (int k = 0; k < 3; ++k) gen::idle_save();
    send(sidecar({0x35, 1, 0, 100, 3}));
    CHECK(!device::foreign() && device::cur().index == 0 && device::rytm_slot() == 0 && hooks.to_rytm == ::out);
    device::reset();
  }

  // the Digitakt's and the A4's profiles (docs/device-profiles.md): registered by the engine itself, so add() refuses them again
  CHECK(device::by_id(device::kIdDigitakt) == &device::kDigitakt && !device::add(&device::kDigitakt));
  CHECK(device::by_id(device::kIdA4) == &device::kA4 && device::kA4.audio && device::kA4.audio->in_channels == device::kA4InChannels);
  CHECK(device::by_usb(device::kA4Vid, device::kA4Pid) == &device::kA4);   // a stock A4: its own slot's stream, claimed at enumeration
  CHECK(device::by_usb(device::kA4Vid, device::kA4Pid, true) == &device::kA4);   // usb=mirror: the stock A4 as it is
  CHECK(device::kDigitakt.audio && device::kDigitakt.audio->ret == out::kStereoMix);

  printf("test_device: ok\n");
  return 0;
}
