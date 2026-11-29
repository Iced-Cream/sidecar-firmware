// pi/engine/audio_return.h - the audio path back to the Rytm in the stripped engine (2026-11-04): what the Sidecar
// sends on Overbridge OUT. The engine renders nothing of its own: OUT carries the computer's audio from the USB-C
// Sidecar (sidecar_gadget.h, as before) and what core/proc's processor slots add. With every slot empty (the stripped
// engine's default: no processor is built in) the fill below adds nothing and costs one test a block, so OUT is the
// pass-through it was.
//
// Per box (S8d, 2026-11-28): each box's stream (CObUsb::Slot(), the link slot: 0 the Rytm, 1 the other box) has its own
// IN ring, its own route and its own processor slots; a box's OUT gets only what its own route and slots add.
//
// The route (core/route, the audio route phase 2026-11-04) runs first: its open points add Rytm IN channels onto OUT
// channels at their gains; then the slots. With no point open and no slot filled, nothing is kept or added.
//
// Where the processors run, for now: core 0, in the OUT fill (the xHCI interrupt or the paced pump), on the IN frames
// the IN completion handed over. A processor there has the fill's time only; moving the slots onto a render core (a
// ring each way, as the master FX had) comes with the first processor that needs more. Hosted (no Circle headers).
#pragma once
#include <stdint.h>

namespace aret {
const int kChannels = 12;
const int kMaxFrames = 64;
const int kBoxes = 2;                                         // core/route, core/proc kBoxes
// box: the link slot whose stream it is (0 .. kBoxes - 1; out of range: nothing)
bool Wanted(int box);                                         // a slot of the box is filled or a point open: In() keeps its IN frames
void Reset(int box);                                          // a new stream of the box: the IN frames left from the last one dropped
void In(int box, const int32_t (*in)[kChannels], int n);      // core 0, the IN completion: the box's frames (only kept while Wanted)
void Fill(int box, int32_t (*out)[kChannels], int n);         // core 0, the OUT fill: the box's route and slots added to out (n <= kMaxFrames)
uint32_t InDropped(int box);                                  // IN frames that found the ring full (the OUT side fell behind)
uint32_t InMissing(int box);                                  // OUT frames whose IN frame had not come (zeros used)
}  // namespace aret
