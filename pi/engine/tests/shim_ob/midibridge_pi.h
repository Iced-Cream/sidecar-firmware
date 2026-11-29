#pragma once
#include "midibridge.h"
namespace midibridge_pi {
// the bridge's queue toward transport t: the host link's (0) here, as the switch (S8) gives it when the bridge's box is on it
inline midibridge::ToRytm* QueueFor(int t) { static midibridge::ToRytm q; return t == 0 ? &q : nullptr; }
inline midibridge::Pacer* Pace() { static midibridge::Pacer p; return &p; }
inline void SetRytmFail(bool) {}
}
