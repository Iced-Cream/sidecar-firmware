// core/recstream/rectest.h - the gate's recorder block (S8g Pi wiring, 2026-11-29): what a recorder blob does with the
// imports it gets, so the emulator gate and the host test can write a WAV from each box before the client mod and its
// blob exist (sidecar-core). Not a library block and not a feature: the console's rectest=<box> places it in the box's
// last processor slot (pi/engine/bridge.cpp), and nothing else does.
//
// It arms on its own box's transport (scx_transport, core/clock's slot for the box): each START (a new start count while
// the box plays) opens a take, "<take>/MAIN" (a name already on the card gets _2 ..), the box's MAIN (IN 0-1) as one
// stereo 24-bit file; the box's STOP (or a new START) closes it. Placed while the box already plays, the next START opens
// the first take: it never records half a take. Only the imports a shipped blob has (scx_*), so the same calls run.
#pragma once
#include <stdio.h>

#include "../clock/clock.h"
#include "../platform.h"
#include "../proc/proc.h"
#include "recstream.h"

namespace core {
namespace recstream {

class TransportRec : public proc::Proc {
 public:
  void process(const proc::Block& b) override {
    const unsigned t = scx_transport();
    const unsigned state = t & 0xFFu, starts = t >> 8;
    if (!seen_) seen_ = true, starts_ = starts;   // placed: what came before is not ours
    const bool new_start = starts != starts_;
    starts_ = starts;
    if (h_ > 0 && (state != clock::kPlay || new_start)) {
      scx_rec_close(h_);
      h_ = -1;
    }
    if (h_ <= 0 && state == clock::kPlay && new_start) {
      char n[kNameMax + 1];
      sniprintf(n, sizeof n, "%s/MAIN", take_);
      h_ = scx_rec_open(n, 2, 24);
      if (h_ > 0) ++takes_;
      else ++refused_;
    }
    if (h_ > 0) {
      const float* st[2] = {b.in[0], b.in[1]};
      if (st[0] && st[1] && scx_rec_write(h_, st, b.frames) < 0) h_ = -1;   // ended without us (card error, 4 GB)
    }
  }
  void set_param(int, int) override {}
  void link_reset() override { seen_ = false; }   // the box's link went: its start count goes on, but not this take's
  const char* name() const override { return "RECTEST"; }

  // control side, before it is placed again
  void reset(const char* take) {
    take_ = take, h_ = -1, seen_ = false, starts_ = 0;
  }
  int handle() const { return h_; }
  unsigned takes() const { return takes_; }
  unsigned refused() const { return refused_; }

 private:
  const char* take_ = "GATE";
  int h_ = -1;
  bool seen_ = false;
  unsigned starts_ = 0, takes_ = 0, refused_ = 0;
};

}  // namespace recstream
}  // namespace core
