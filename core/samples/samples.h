// core/samples/samples.h - the sample service (decided 2026-11-10 for DSP SAMPLE: "a generic sample service +
// block"): the project's sample pool on the Pi's card, held in RAM for the DSP library's SAMPLE block (core/dsp/sample.h)
// and any later reader (MULTISAMPLE, CHOP, GRANULAR, the looper's takes). Nothing here knows what a Rytm mod does with
// a sample; a mod names files and plays pool entries by their index.
//
// The pool: up to kEntries card files per project (the Rytm's project ID, kv::link's NAME), each an index 0..127 that
// stays its own until it is dropped. Kept on the card as /.rytm/samples/<project, 8 hex>.lst (one line a entry:
// "<index> <path>"), read back when the project comes, so a project's sounds find their samples again by index.
//
// RAM: every listed entry is loaded whole (WAV: PCM 8/16/24/32-bit or 32-bit float, mono or stereo, any rate; kept as
// 16-bit, its channels and rate as the file's), at most kMaxFrames frames (a longer file: its start), from one arena the
// board gives (begin). Entries take the arena in order; a dropped entry's room comes back only with the next project
// (or a full reload). A file that does not fit is FULL.
//
// Instruments (2026-11-10, MULTISAMPLE and CHOP's slice maps on the library; parsed by upstream's core/msamp/sfz):
// an entry whose path ends .sfz or .elmulti is an instrument, not a sample. Loading it reads the file, lists each
// sample it names as a pool entry of its own (found by path, as SADD does; they load as any entry and stay listed),
// and keeps up to kZones regions (all of an SFZ region: key and velocity ranges, triggers, round robin and random, key
// centre, tuning, level, pan, offset / end, loops, ampeg). A reader asks layers() for a note: the regions that play it.
// Its SNAME frames = its regions.
//
// Host link (51 STORE, version 1; the card core's, as kv's ops):
//   Rytm -> Pi  3A SADD  <seq> <owner> <path: 7-bit ASCII, 1..kPathMax, from the card's root>  answer 76
//               3B SDROP <owner> <index>                                                    no answer
//               3C SINFO <seq> <owner> <index>                                              answer 77
//               3D SADDB <seq> <owner> <folder hi lo> <file hi lo>                          answer 76
//                    a file as core/browse's listing (0E) named it: the Pi finds its whole path (names in a listing
//                    are cut); code 9 if the folder or file is not there (any more), 5 if the path is past kPathMax
//   Pi -> Rytm  76 SINDEX <seq> <owner> <index | 7F> <code>   code: 0 added (or already listed: its index), 3 the pool
//                                                              is full, 5 bad path, 9 no such file
//               77 SNAME  <seq> <owner> <index> <state> <frames: 4 x 7 bits> <name: up to 16 chars, the file's name>
// owner is the asker's (for the answer); the pool is the project's, one for every mod.
//
// Per box (S8f, decided 2026-11-28, scope section 8): each connected box (box 0 / box 1, the link slots, core/proc's
// boxes) has its own pool: its own entries, instruments, arena, project (that box's NAME) and list, kept in that box's
// own folder (/.rytm/samples for a Rytm, /.a4/samples for an A4: the "/.rytm/..." literal through device::state_path,
// under the card core's CardScope for the box). Ops come in on the box's own link and answer on it; a block plays only
// its own box's pool (Proc::box). The card's files (/Samples) are shared: both boxes may list the same file, each loads
// its own copy. card_poll serves the two pools in turn.
//
// Threads: card_op / card_poll / on_project on the card core (core 0's loop; the Mac and tests: the caller); take_answer
// on the control core (host_step); get() on the render side, lock-free: an entry is published (state READY) only once
// its frames are all in RAM, and its memory is reused only kRetireMs after it was unpublished, long after any render
// call that read it has returned. Portable C++17 (core/platform.h's File).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace core {
namespace samples {

constexpr int kEntries = 128;
constexpr int kPathMax = 96;
constexpr uint32_t kMaxFrames = 8u << 20;   // a sample's frames in RAM at most (175 s at 48 kHz)
constexpr uint32_t kRetireMs = 50;          // an unpublished entry's memory is reused no sooner than this
enum Op : uint8_t { kAdd = 0x3A, kDrop = 0x3B, kInfo = 0x3C, kAddRef = 0x3D, kIndex = 0x76, kName = 0x77 };
enum Code : uint8_t { kOk = 0, kFull = 3, kBad = 5, kMissing = 9 };
enum State : uint8_t { kEmpty = 0, kListed, kLoading, kReady, kFailed, kTooBig };

bool is_samples_op(uint8_t op);

constexpr int kBoxes = 2;   // pools: one a connected box (core/proc::kBoxes)
// box: 0 .. kBoxes - 1; out of range: refused / nothing / an empty view, whatever the call returns.
// the board's RAM for box's samples (any alignment; 2-byte aligned inside) and the folder for its pool lists (a
// "/.rytm/..." path, mapped into the box's folder). A box without begin() refuses its ops' adds (bad) and plays nothing.
bool begin(int box, void* arena, size_t bytes, const char* lists = "/.rytm/samples");
bool ready(int box);

// card core: a whole 51 message with a samples op from box's link (the answer is queued for it); false: malformed
bool card_op(int box, const uint8_t* m, int n);
// card core: one step of the work of one pool (a project's list read, a file opened, or one card read of kChunk), the
// boxes in turn: false if both are idle
constexpr uint32_t kChunk = 32768;
bool card_poll();
// any core: box's project changed (kv::link's NAME on its link); its list is read on the card core's next card_poll
void on_project(int box, uint32_t project);
// control core: box's next queued answer (76 / 77), whole F0..F7; 0: none
int take_answer(int box, uint8_t* out, int cap);

// render side: entry i's sample, if READY. pcm: interleaved 16-bit, ch 1 or 2; rate the file's (Hz)
struct View {
  const int16_t* pcm;
  uint32_t frames;
  uint8_t ch;
  float rate;
  uint32_t clm;   // a 'clm ' chunk's frame size (a wavetable's, Serum's "<!>2048"), 0 none
  bool has_loop;  // the file's loop (a WAV's smpl chunk, its first): loop_s..loop_e inclusive, inside the frames
  uint32_t loop_s, loop_e;
};
bool get(int box, int i, View* v);
// An instrument's region (upstream msamp's Region, its sample a pool entry: get() it). A reader plays it as upstream's
// MULTISAMPLE start_region does.
constexpr int kInstruments = 16;
constexpr int kZones = 128;
constexpr uint32_t kNone = 0xFFFFFFFFu;
enum LoopMode : uint8_t { kLoopAuto = 0, kNoLoop, kOneShot, kLoopContinuous, kLoopSustain };   // SFZ's
struct Layer {
  uint8_t entry, keycenter;
  uint8_t trigger;                 // 0 attack, 1 release (a note off's region)
  uint8_t loop_mode;               // LoopMode
  int16_t transpose;               // semitones
  int16_t pitch_keytrack;          // cents a key
  float tune, volume, amplitude;   // cents, dB, %
  float pan, width, position;      // -100..100
  float amp_veltrack;              // %
  uint32_t offset, end;            // frames (end inclusive, kNone: the sample's last)
  uint32_t loop_start, loop_end;   // inclusive, kNone: the sample's loop
  float attack, hold, decay, sustain, release;   // ampeg_*: s, s, s, %, s
  // the sample's own loop when its file has none (upstream plan_sample: the first region on it with a loop_end)
  bool iloop;
  uint32_t iloop_s, iloop_e;
};
// render side: entry i is a READY instrument; the regions a key / velocity / trigger plays (upstream play_key: up to
// max, round robin counted per region, r01 the call's random 0..1 against lorand / hirand). The count; 0 none (or not
// an instrument).
int layers(int box, int i, int key, int vel, int trigger, float r01, Layer* out, int max);
bool instrument(int box, int i);

// diagnostics (/status, tests)
struct Stats {
  uint32_t adds, drops, loads, fails, bytes_used, bytes_total, project;
  int listed, ready;
};
Stats stats(int box);
State state(int box, int i);
// card core / tests: entry i's card path ("" empty). Every i with state() != kEmpty is the box project's pool: what a
// bundle of that project carries (S8n lists it here).
const char* path(int box, int i);

// S8n bundles: a project's pool list as the card keeps it (the bundle carries the file, the import writes it under the
// project's new ID). list_file: its "/.rytm/..." path for box (open it under device::CardScope(box)); false: no such
// box or project 0. parse_list: its rows in file order, read_list's rules (bad lines and a second row of an index
// skipped). format_list: rows as the file's text; -1 no room.
bool list_file(int box, uint32_t project, char* out, int cap);
struct Row { uint8_t index; char path[kPathMax + 1]; };
int parse_list(const char* text, uint32_t n, Row* rows, int max);
int format_list(const Row* rows, int n, char* out, int cap);

void reset_for_tests();   // both pools

}  // namespace samples
}  // namespace core
