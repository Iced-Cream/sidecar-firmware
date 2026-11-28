// pi/engine/tests/test_usbmidi_cables.cpp - usbmidi_cables.h: one MIDI function, a cable per box (S8c). Cable k reaches
// box k only; box k returns on cable k; SysEx on both cables interleaved packet by packet stays whole per box; one box's
// usbmidi=os gate passes its OS image while the other box's drops it; the hold for room counted per box, the other
// cable's messages delayed while held, never lost or mixed; the reboot SysEx on either cable.
#include <stdio.h>

#include <vector>

#include "check.h"
#include "reboot_sysex.h"
#include "tohost_q.h"
#include "usbmidi_cables.h"
#include "usbmidi_pack.h"

using Bytes = std::vector<uint8_t>;
using namespace usbmidi_cables;

static Bytes Pack(const Bytes& m, unsigned cable) {   // one message as event packets on a cable
  Bytes out;
  if (m[0] == 0xF0) {
    out.resize(usbmidi_sysex_bytes((int)m.size()));
    out.resize(usbmidi_pack_sysex(m.data(), (int)m.size(), out.data()));
  } else {
    uint8_t cin = m[0] >= 0xF8 ? 0xF : m[0] >> 4;
    out = {cin, m[0], m.size() > 1 ? m[1] : (uint8_t)0, m.size() > 2 ? m[2] : (uint8_t)0};
  }
  for (size_t i = 0; i < out.size(); i += 4) out[i] = (uint8_t)((out[i] & 0x0F) | (cable << 4));
  return out;
}
// two packet streams interleaved one packet at a time
static Bytes Zip(const Bytes& a, const Bytes& b) {
  Bytes out;
  for (size_t i = 0; i < a.size() || i < b.size(); i += 4) {
    if (i < a.size()) out.insert(out.end(), a.begin() + i, a.begin() + i + 4);
    if (i < b.size()) out.insert(out.end(), b.begin() + i, b.begin() + i + 4);
  }
  return out;
}
template <class P>
static Bytes Drain(P& p) {
  Bytes out;
  uint32_t w;
  while (p.Pop(&w)) {
    uint8_t b[4];
    memcpy(b, &w, 4);
    out.insert(out.end(), b, b + 4);
  }
  return out;
}
static Bytes OsMsg(uint8_t cmd, int len, uint8_t first = 0) {   // an OS .syx message (device byte 0C)
  Bytes m = {0xF0, 0x00, 0x20, 0x3C, 0x0C, 0x00, cmd};
  for (int i = 0; i < len; i++) m.push_back(i == 0 && first ? first : (uint8_t)(i * 7 & 0x7F));
  m.push_back(0xF7);
  return m;
}
static Bytes Cat(std::initializer_list<Bytes> l) {
  Bytes out;
  for (const Bytes& b : l) out.insert(out.end(), b.begin(), b.end());
  return out;
}

int main() {
  // ---- routing, both ways
  {
    OwnedToRytmPath<2048> p0, p1;
    ToRytmPath<2048>* paths[] = {&p0, &p1};
    ToBoxes<2048> to(paths, 2);
    const Bytes n0 = Pack({0x90, 60, 100}, 0), n1 = Pack({0x91, 62, 90}, 1), stray = Pack({0x92, 1, 1}, 5);
    unsigned k = 9;
    CHECK(to.FromHost(n0.data(), &k) && k == 0);
    CHECK(to.FromHost(n1.data(), &k) && k == 1);
    CHECK(to.FromHost(stray.data(), &k) && k == 5 && to.Stray() == 1);
    CHECK(Drain(p0) == Pack({0x90, 60, 100}, 0));   // box 0's own port: cable 0
    CHECK(Drain(p1) == Pack({0x91, 62, 90}, 0));    // box 1's too
    // the boxes' packets for the computer: box k on cable k, one queue
    ToHostQueue<64> q;
    q.Up();
    uint8_t o[4];
    const Bytes b0 = Pack({0xB0, 7, 100}, 0), b1 = Pack({0xB0, 7, 50}, 0);
    ToCable(b0.data(), 0, o);
    q.Push(o);
    ToCable(b1.data(), 1, o);
    q.Push(o);
    uint8_t out[16];
    CHECK(q.Pop(out, sizeof out) == 8);
    CHECK(Cable(out) == 0 && out[3] == 100 && Cable(out + 4) == 1 && out[7] == 50 && (out[4] & 0x0F) == 0xB);
  }

  // ---- SysEx on both cables interleaved packet by packet: whole per box (each cable its own filter); the computer-
  // bound side the same with the boxes' filters and the cable stamped
  {
    OwnedToRytmPath<2048> p0, p1;
    ToRytmPath<2048>* paths[] = {&p0, &p1};
    ToBoxes<2048> to(paths, 2);
    Bytes m0 = {0xF0, 0x00, 0x20, 0x3C, 0x07, 0x00, 0x53};   // a Rytm dump request shape, 40 bytes
    while (m0.size() < 39) m0.push_back((uint8_t)(m0.size() & 0x7F));
    m0.push_back(0xF7);
    Bytes m1 = {0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7};          // identity request
    const Bytes host = Zip(Pack(m0, 0), Cat({Pack(m1, 1), Pack(m1, 1), Pack({0x91, 1, 2}, 1)}));
    for (size_t i = 0; i < host.size(); i += 4) CHECK(to.FromHost(&host[i]));
    CHECK(Drain(p0) == Pack(m0, 0));
    CHECK(Drain(p1) == Cat({Pack(m1, 0), Pack(m1, 0), Pack({0x91, 1, 2}, 0)}));

    MidiFilter f0(false), f1(false);
    ToHostQueue<256> q;
    q.Up();
    const Bytes a = Pack(m0, 0), b = Pack(m1, 0);
    for (size_t i = 0; i < a.size() || i < b.size(); i += 4) {
      if (i < a.size()) f0.Feed(&a[i], [&](const uint8_t* p) { uint8_t o[4]; ToCable(p, 0, o); q.Push(o); });
      if (i < b.size()) f1.Feed(&b[i], [&](const uint8_t* p) { uint8_t o[4]; ToCable(p, 1, o); q.Push(o); });
    }
    uint8_t out[1024];
    unsigned n = q.Pop(out, sizeof out);
    Bytes c0, c1;
    for (unsigned i = 0; i < n; i += 4) (Cable(out + i) ? c1 : c0).insert((Cable(out + i) ? c1 : c0).end(), out + i, out + i + 4);
    CHECK(c0 == Pack(m0, 0) && c1 == Pack(m1, 1));
  }

  // ---- usbmidi=os per box: box 0 on (its image passes), box 1 off (its image dropped, its other MIDI intact)
  {
    OwnedToRytmPath<4096> p0, p1;
    ToRytmPath<4096>* paths[] = {&p0, &p1};
    ToBoxes<4096> to(paths, 2);
    OsGate g0, g1;
    g0.SetMode(usbmidi_os::kOn);
    g1.SetMode(usbmidi_os::kOff);
    ApplyGate(p0, g0, false);
    ApplyGate(p1, g1, false);
    const Bytes image = Cat({Pack(OsMsg(0x7F, 4, 0x01), 0), Pack(OsMsg(0x7E, 300), 0), Pack(OsMsg(0x7F, 4, 0x02), 0)});
    const Bytes image1 = Cat({Pack(OsMsg(0x7F, 4, 0x01), 1), Pack(OsMsg(0x7E, 300), 1), Pack({0x91, 64, 1}, 1)});
    const Bytes host = Zip(image, image1);
    for (size_t i = 0; i < host.size(); i += 4) CHECK(to.FromHost(&host[i]));
    Bytes want0 = image;
    for (size_t i = 0; i < want0.size(); i += 4) want0[i] &= 0x0F;
    CHECK(Drain(p0) == want0);
    CHECK(Drain(p1) == Pack({0x91, 64, 1}, 0));   // the image never reaches box 1; its note does
  }

  // ---- the hold: one box's queue without room holds the one OUT endpoint, counted for that box; the other cable's
  // messages wait (nothing taken while held) and arrive whole and in order once there is room again
  {
    OwnedToRytmPath<64> p0, p1;
    ToRytmPath<64>* paths[] = {&p0, &p1};
    ToBoxes<64> to(paths, 2);
    const unsigned kTransfer = 16;   // packets in one OUT transfer here
    unsigned held = 0;
    CHECK(to.Room(kTransfer, &held) && held == 0);
    for (unsigned i = 0; i < 48; i++) {
      const Bytes n = Pack({0x90, (uint8_t)i, 1}, 0);
      CHECK(to.FromHost(n.data()));
    }
    CHECK(!to.Room(kTransfer, &held) && held == 1 && to.Holds(0) == 1 && to.Holds(1) == 0);
    // box 0's queue drains (core 0's loop): room again, and box 1's messages that waited go through as sent
    CHECK(Drain(p0).size() == 48 * 4);
    CHECK(to.Room(kTransfer, &held) && held == 0);
    for (unsigned i = 0; i < 8; i++) {
      const Bytes n = Pack({0x91, (uint8_t)i, 2}, 1);
      CHECK(to.FromHost(n.data()));
    }
    const Bytes got = Drain(p1);
    CHECK(got.size() == 8 * 4);
    for (unsigned i = 0; i < 8; i++) CHECK(got[4 * i] == 0x09 && got[4 * i + 2] == i);
  }

  // ---- the reboot request on either cable, interleaved with the other cable's SysEx: one matcher a cable
  {
    const Bytes magic(RebootSysEx::Magic(), RebootSysEx::Magic() + RebootSysEx::kLen);
    const Bytes other = {0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7};
    for (unsigned c = 0; c < 2; c++) {
      RebootSysEx r[2];
      const Bytes host = Zip(Pack(magic, c), Pack(other, 1 - c));
      for (size_t i = 0; i < host.size(); i += 4) r[Cable(&host[i])].Feed(&host[i]);
      CHECK(r[c].Matched() && !r[1 - c].Matched());
    }
  }
  printf("test_usbmidi_cables: OK\n");
  return 0;
}
