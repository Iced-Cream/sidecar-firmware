// pi/engine/tests/test_devfwd.cpp - devfwd.h (S8b): each box slot's USB-A messages go to the transport carrying that slot
// now, whichever box came first; a slot no transport carries gets nothing; the packet word; link1's half-sent SysEx gate.
#include "check.h"
#include "../devfwd.h"

static int g_route[2];
static int route_of(int t) { return g_route[t]; }

int main() {
  // nothing claimed: no transport for either slot (and no slot outside 0..1)
  g_route[0] = g_route[1] = -1;
  CHECK(devfwd::transport_of(0, route_of) == -1 && devfwd::transport_of(1, route_of) == -1);
  // the host link's box came first (slot 0), the second box second (slot 1)
  g_route[0] = 0, g_route[1] = 1;
  CHECK(devfwd::transport_of(0, route_of) == 0 && devfwd::transport_of(1, route_of) == 1);
  CHECK(devfwd::transport_of(-1, route_of) == -1 && devfwd::transport_of(2, route_of) == -1);
  // the second box came first: slot 0 is on transport 1, slot 1 on the host link (slot 0 and 1 symmetric)
  g_route[0] = 1, g_route[1] = 0;
  CHECK(devfwd::transport_of(0, route_of) == 1 && devfwd::transport_of(1, route_of) == 0);
  // one box alone, on transport 1 as slot 0: slot 1 gets nothing, slot 0 goes to link1
  g_route[0] = -1, g_route[1] = 0;
  CHECK(devfwd::transport_of(0, route_of) == 1 && devfwd::transport_of(1, route_of) == -1);

  // packet words: as cores.cpp's old DevToRytm for channel messages; realtime as CIN F
  CHECK(devfwd::packet(0x93, 60, 100) == (0x9u | 0x93u << 8 | 60u << 16 | 100u << 24));
  CHECK(devfwd::packet(0xB0, 7, 1) == (0xBu | 0xB0u << 8 | 7u << 16 | 1u << 24));
  CHECK(devfwd::packet(0xC2, 5, 0) == (0xCu | 0xC2u << 8 | 5u << 16));
  CHECK(devfwd::packet(0xF8, 0, 0) == (0xFu | 0xF8u << 8));
  CHECK(devfwd::packet(0xFC, 0, 0) == (0xFu | 0xFCu << 8));

  // link1's engine SysEx gate: a whole SysEx closes, pieces keep it open until the one with F7
  devfwd::OpenSysEx o;
  const uint8_t whole[] = {0xF0, 0x00, 0x20, 0x3C, 0xF7};
  const uint8_t first[] = {0xF0, 0x00, 0x20, 0x3C, 0x01};
  const uint8_t mid[] = {0x10, 0x11, 0x12};
  const uint8_t last[] = {0x13, 0xF7};
  o.record(whole, 5);
  CHECK(!o.open);
  o.record(first, 5);
  CHECK(o.open);
  o.record(mid, 3);
  CHECK(o.open);
  o.record(last, 2);
  CHECK(!o.open);
  // a piece that never came: given up after kStall quiet Polls, counted
  o.record(first, 5);
  for (unsigned i = 0; i < devfwd::OpenSysEx::kStall; ++i) o.quiet();
  CHECK(o.open && o.stalls == 0);
  o.quiet();
  CHECK(!o.open && o.stalls == 1);
  // quiet with nothing open changes nothing; a piece resets the idle count
  o.quiet();
  CHECK(!o.open && o.stalls == 1);
  o.record(first, 5);
  for (unsigned i = 0; i < devfwd::OpenSysEx::kStall; ++i) o.quiet();
  o.record(mid, 3);
  for (unsigned i = 0; i < devfwd::OpenSysEx::kStall; ++i) o.quiet();
  CHECK(o.open && o.stalls == 1);
  o.reset();
  CHECK(!o.open);
  // an empty record changes nothing
  o.record(first, 0);
  CHECK(!o.open);
  puts("test_devfwd: PASS");
  return 0;
}
