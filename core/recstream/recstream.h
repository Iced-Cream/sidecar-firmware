// core/recstream/recstream.h - the card-stream import (port step S8g, decided 2026-11-28, scope section 8: "the recorder
// is a client mod plus a shipped blob; the generic engine adds, per box, the box's own incoming channels as block inputs
// and a card-stream import: the blob hands audio over, core 0 writes a WAV in the box's folder").
//
// The engine records nothing by itself. A block in one of a box's processor slots (a shipped blob, core/code; or a
// library block) opens a stream, hands it frames from its process() and closes it; the card core writes each stream as
// one WAV in the box's own folder: "/.rytm/rec/<name>.wav" through device::state_path under the card core's CardScope
// for the box (/.rytm/rec for a Rytm, /.a4/rec for an A4). What to record, when, and the take's name are the block's
// (and its client mod's, which steers it with PARAM / TRIG): the Pi has no recorder of its own any more (B4 in the
// generic inventory; the voice line's recorder is in git history, 3a8bf7d).
//
// Block inputs: what a block reads is core/proc's Block: in[c] the box's IN channel c (the engine's 12-channel frame),
// its slot's sin / sout. Which IN channels carry the box's own audio is route::in_mask(box) (the Rytm all 12; the A4
// MAIN 0-1, tracks 2-5, INPUT 10-11): shipped code asks scx_in_mask().
//
// Streams: kStreams a box, each one file: 1 or 2 channels, 16 or 24 bit, 48 kHz PCM (core/rec/rec_wav.h: a 512-byte
// header so the data starts on a sector; the sizes are a placeholder until the close patches them). A multitrack take is
// several streams opened in the same process() call and fed the same frames: every file starts on the same frame and
// stays the same length, whatever the card does (below), so they line up in a DAW. A name is 1..kNameMax of A-Z a-z 0-9
// _ - with at most one '/' (a take's folder: "TAKE07/BD"); a name already on the card gets _2 .. _99.
//
// Keeping time: each stream has a ring in the box's memory (begin()). When the card falls behind and the ring is full,
// write() takes what fits and owes the rest as silence; the silence goes into the ring ahead of the next frames as soon
// as there is room, and whatever is still owed at the close is written at the end. Frames are never dropped from the
// file's time line, only replaced by silence (counted: lost).
//
// Ends: close() from the block; the block's slot freed or placed again (core/dsp FREE, the box's HELLO or link gone
// through core::slot_gone; core/proc's serial tells), after kGraceMs so a block still inside its last process() is done;
// the 4 GB WAV limit; a card error (failed: the header patched to what was written). A closed stream's state stays
// readable by its handle until the block opens another stream there.
//
// Threads: open / write / close / state on the box's render side (one producer a box: its OUT fill, inside a slot's
// process()); card_poll on the card core (the Pi's core 0 loop; the tests: the caller); begin before either; stats /
// stream from any core (a snapshot). No allocation, no lock, no log on the render side. Portable C++17 (core::File,
// core::Fs: core/platform.h).
//
// The Pi (pi/engine/bridge.cpp, S8g Pi wiring 2026-11-29): begin() per box with kPiBytes from the heap at boot, card_poll
// as one of the card queue's requests (core 0's card_pass), /status "rec", console rec. Not here: a host-link listing of a
// box's takes for its client mod; the repair of a file a power cut left open (its header keeps the placeholder sizes, which
// most readers read to the file's end).
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "../proc/proc.h"

namespace core {
namespace recstream {

constexpr int kBoxes = proc::kBoxes;
constexpr int kStreams = 8;            // a box's streams at once (the voice line's recorder: 12 IN channels = 6 stereo files)
constexpr int kNameMax = 32;
constexpr uint32_t kPiece = 65536;     // a card write at most (the card queue's wait; Pi stor_vol.h's TRB rule)
constexpr uint32_t kFlushMs = 250;     // less than a piece waits at most this long in the ring
constexpr uint32_t kGraceMs = 50;      // a stream whose block went is finished no sooner than this
enum State : uint8_t { kFree = 0, kOpening, kRecording, kClosing, kDone, kFailed, kGone = 0xFF };   // kGone: not this handle's

// Box's ring memory: kStreams rings of bytes / kStreams each (the Pi: the board's, as samples::begin). Before any
// stream of the box. False: box out of range, or less than kMinBytes. A box without begin() refuses every open.
constexpr size_t kMinBytes = (size_t)kStreams * 4096;
constexpr size_t kPiBytes = (size_t)8 << 20;   // the Pi's a box: 1 MB a stream, 3.6 s of a stereo 24-bit file's card wait
bool begin(int box, void* mem, size_t bytes);
bool ready(int box);

// ---- render side, inside slot `slot`'s process() on box `box` ----
// a new stream: a handle (> 0), or -1 (not begun, no free stream, bad name / channels / bits)
int open(int box, int slot, const char* name, int channels, int bits);
// frames of the stream's channels (planes[c][i], -1..1, clamped); the frames the ring took (the rest: owed as silence),
// -1 for a handle that is not open, not the slot's, or not this box's
int write(int box, int slot, int h, const float* const* planes, int frames);
bool close(int box, int slot, int h);     // false: not the slot's open stream
int state(int box, int slot, int h);      // a State; kGone for another slot's or a reused handle

// The box's transport for a block that arms on it (S8g Pi wiring, 2026-11-29): bits 0-7 its state (core/clock's
// play_state: 0 STOP, 1 PLAY, 2 PAUSE), bits 8-31 its starts so far (mod 2^24: a block that sees the count move opens a
// new take even when it missed the STOP between). Each box's own clock (core/clock slot `box`), never the other box's.
// Any core; shipped code's scx_transport().
unsigned transport(int box);

// ---- card core ----
// one step: a stream's file opened, one write of at most kPiece, or a stream finished, the boxes and streams in turn.
// False: nothing to do.
bool card_poll();

// ---- any core: /status, tests ----
struct View {
  uint8_t state, slot, channels, bits;
  char path[64];          // the card's path once opened ("/.rytm/rec/TAKE07/BD.wav", before the box's folder mapping)
  uint64_t frames;        // frames in the file (silence included)
  uint64_t lost;          // frames owed as silence because the ring was full
};
bool stream(int box, int i, View* v);   // i 0..kStreams-1
struct Stats { uint32_t opened, refused, done, failed, ended_gone, ended_full, writes; uint64_t bytes, lost; };
Stats stats(int box);

void reset_for_tests();   // every box's streams forgotten (open files closed), memory unset

}  // namespace recstream
}  // namespace core

// The shipped-code imports (core/code/loader.cpp's export table, scx.h): the same calls for the block whose process()
// runs now (core/proc current()). Render side only; outside a process() call they refuse (-1 / 0 / kGone).
extern "C" {
int scx_rec_open(const char* name, int channels, int bits);
int scx_rec_write(int h, const float* const* planes, int frames);
int scx_rec_close(int h);   // 1 closed, 0 not the block's open stream
int scx_rec_state(int h);
unsigned scx_in_mask(void);
unsigned scx_transport(void);   // recstream::transport of the block's own box
}
