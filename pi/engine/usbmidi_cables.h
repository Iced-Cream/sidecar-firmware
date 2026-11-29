// pi/engine/usbmidi_cables.h - the Sidecar device's one MIDI function with a cable (port) per box (port step S8c, Q2
// decided 2026-11-28; design-s8c-two-box-usbc-device-2026-11-28.md section 5). Portable, header only
// (tests/test_usbmidi_cables.cpp).
//
// Computer -> boxes: an OUT event packet's cable number (the high nibble of byte 0) picks the box; the packet goes into
// that box's own path (usbmidi_os_path.h ToRytmPath: its own filter, queue, SysEx state and usbmidi=os gate) with the
// cable set to 0, as one box's packets always were. The filters look at the CIN only, so two cables' SysEx interleaved
// packet by packet stay whole only because each cable has its own path. A cable beyond the boxes is dropped and counted.
// The one OUT endpoint is held (usbmidi=os flow control) while any box's path lacks room for a whole transfer: during a
// long OS-update SysEx to one box the other box's MIDI waits too (accepted with Q2); the hold is counted per box.
//
// Boxes -> computer: each box's packets through its own computer-bound filter, stamped with its cable, all into the one
// computer-bound queue and IN endpoint (ToCable).
//
// The reboot SysEx (usbreboot=1, reboot_sysex.h) is Pi-wide and honoured on either port: one matcher per cable, since a
// matcher, like the filters, follows one SysEx at a time.
#pragma once
#include <stdint.h>
#include <string.h>

#include "usbmidi_os_path.h"

namespace usbmidi_cables {

constexpr unsigned kMaxCables = 2;

inline unsigned Cable(const uint8_t* p) { return p[0] >> 4; }
// a box's packet (cable 0 from its own port) for the computer on cable k
inline void ToCable(const uint8_t* in, unsigned k, uint8_t* out) {
  memcpy(out, in, 4);
  out[0] = (uint8_t)((in[0] & 0x0F) | (k << 4));
}

template <uint32_t N>
class ToBoxes {
 public:
  // the paths, one a cable (box k on cable k); n 1 or 2
  ToBoxes(ToRytmPath<N>* const* paths, unsigned n) : n_(n > kMaxCables ? kMaxCables : n) {
    for (unsigned k = 0; k < kMaxCables; ++k) path_[k] = k < n_ ? paths[k] : nullptr;
  }
  unsigned Cables() const { return n_; }
  ToRytmPath<N>& Path(unsigned k) { return *path_[k]; }

  // the gadget IRQ: one of the computer's packets (padding already skipped); FALSE when its box's queue was full
  bool FromHost(const uint8_t* p, unsigned* cable = nullptr) {
    const unsigned k = Cable(p);
    if (cable) *cable = k;
    if (k >= n_) {
      ++stray_;
      return true;
    }
    uint8_t q[4];
    memcpy(q, p, 4);
    q[0] &= 0x0F;
    return path_[k]->FromHost(q);
  }
  // room in every box's path for one more OUT transfer of `packets`; held_by (when not null) gets the boxes without it,
  // a bit each, and each of those is counted as one hold (usbmidi.held[slot] in /status)
  bool Room(unsigned packets, unsigned* held_by = nullptr) {
    unsigned h = 0;
    for (unsigned k = 0; k < n_; ++k)
      if (!path_[k]->Room(packets)) h |= 1u << k;
    if (held_by) {
      *held_by = h;
      for (unsigned k = 0; k < n_; ++k)
        if (h & (1u << k)) ++held_[k];
    }
    return h == 0;
  }
  unsigned Holds(unsigned k) const { return k < kMaxCables ? held_[k] : 0; }
  unsigned Stray() const { return stray_; }   // packets on a cable no box has

 private:
  ToRytmPath<N>* path_[kMaxCables];
  unsigned n_;
  unsigned held_[kMaxCables] = {0, 0};
  unsigned stray_ = 0;
};

}  // namespace usbmidi_cables
