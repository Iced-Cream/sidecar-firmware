// pi/engine/devfwd.h - the USB-A devices' MIDI to each box slot (S8b, scope section 8; core/devmidi set_forward(box, f)):
// which transport carries a slot now, the packet word, and the second box's "an engine SysEx is half sent" gate. Portable:
// tests/test_devfwd.cpp.
//
// A box slot is attach order, a transport is the USB path (0 the host link: g_KeysToRytm, sent by usbmidi_merge.h; 1 the
// second box's link1, sent by link1::Send). Either box may be on either transport (the host link's box can be slot 1), so
// each forward asks which transport holds its slot at the time of the message (core::device::route_of, two loads). A slot
// no transport carries (the box is gone, or not yet claimed) gets nothing: dropped and counted.
//
// The keys go between whole messages on both transports: never inside a SysEx of the computer's or of the engine's. On
// link1 the engine's long SysEx come as pieces, one record each (usbmidi_pack_piece); OpenSysEx remembers that the last
// one ended without its F7, as usbmidi_merge.h's engine_open_ does for the host link, with the same give-up after
// kStall Polls with no piece (the keys go again).
#pragma once
#include <stdint.h>

namespace devfwd {

constexpr int kTransports = 2;

// the transport carrying slot s now (route_of(t): the slot transport t carries, -1 none); -1 when none does
template <class RouteOf>
inline int transport_of(int s, RouteOf route_of) {
  if (s < 0) return -1;
  for (int t = 0; t < kTransports; ++t)
    if (route_of(t) == s) return t;
  return -1;
}

// one channel or realtime message as a USB MIDI event packet word, cable 0 (CIN in the low nibble, the bytes above)
inline uint32_t packet(uint8_t s, uint8_t a, uint8_t b) {
  uint32_t cin = s >= 0xF8 ? 0x0F : (uint32_t)(s >> 4);
  return cin | (uint32_t)s << 8 | (uint32_t)a << 16 | (uint32_t)b << 24;
}

struct OpenSysEx {
  static constexpr unsigned kStall = 250;   // Polls a SysEx may stay open with no piece of it (usbmidi_merge.h's)
  bool open = false;
  unsigned idle = 0, stalls = 0;
  // a record went out: a SysEx (F0 ..) or the next piece of one (data bytes first) leaves it open unless it ends in F7
  void record(const uint8_t* r, int n) {
    if (n <= 0) return;
    if (r[0] == 0xF0 || !(r[0] & 0x80)) open = r[n - 1] != 0xF7;
    idle = 0;
  }
  // a Poll with no record: an open SysEx whose next piece never came is given up
  void quiet() {
    if (open && ++idle > kStall) open = false, idle = 0, stalls++;
  }
  void reset() { open = false, idle = 0; }
};

}  // namespace devfwd
