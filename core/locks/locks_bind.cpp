// core/locks/locks_bind.cpp - the lock service on the engine's generic parts: each box slot's step clock ticks in
// (core::clock::slot(s).on_tick: the slot's own box's 2C, so a box's locks play on its own clock; the tick's fifth byte,
// bit 0, says the step holds a trig - a sender without it gets locks on their own steps only) and resolved values out to
// that box's processor slots and route gains (core::proc::set_param, core::route::set_gain: the control core's, where the
// host link and the ticks arrive). Per box since S8a (Q1a, decided 2026-11-28).
#include "../clock/clock.h"
#include "../proc/proc.h"
#include "../route/route.h"
#include "locks.h"

namespace core {
namespace locks {

static_assert(kBoxes == clock::kSlots, "a box's locks play on its slot's clock");

// the tick's values to the box's route gains land by the tick's block (core/route stamp); processor slots take them at once
static void on_tick(const clock::Tick& t) {
  const int b = t.slot;
  route::stamp(b, t.block);
  tick(b, t.track, t.step, t.extra & 1);
  route::stamp(b, -1);
}
// target route::kTarget (64) is the audio route's gains: param = the point (core/route)
static void to_proc(int box, int slot, int param, int v) {
  if (slot == route::kTarget) route::set_gain(box, param, v);
  else proc::set_param(box, slot, param, v);
}

bool attach() {
#ifndef ARDUINO
  set_sink(to_proc);
  bool ok = true;
  for (int s = 0; s < clock::kSlots; ++s) ok = clock::slot(s).on_tick(on_tick) && ok;
  return ok;
#else
  (void)on_tick; (void)to_proc;
  return false;
#endif
}

}  // namespace locks
}  // namespace core
