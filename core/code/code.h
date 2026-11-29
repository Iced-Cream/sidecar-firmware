// core/code/code.h - shipped code on the Pi (design "Sidecar code shipping", 2026-11-07; phase 1, the loader): a Rytm
// client mod carries a native AArch64 blob (SCX, core/code/scx.h), the companion offers it by its SHA-256, the Pi keeps
// it on its card by that hash and loads it into the DSP library as one more block, which graphs PLACE by name (core/dsp)
// like a built-in. The engine stays generic: one loader, nothing per mod.
//
// Host link (51 STORE, version 1, beside the DSP ops 30..32; all bytes 7-bit):
//   Rytm -> Pi  33 OFFER  <seq> <owner> <sha256: 32 bytes 7-in-8 = 37> <size 5> <name 8>   answer 73, 74 or 75
//               36 DROP   <owner> <name 8>                                                  no answer
//               (34 CHUNK / 35 COMMIT retired 2026-11-29: dropped and counted; the upload is BULK's, below)
//   Pi -> Rytm  73 SEND     <seq> <owner> <offset 5: 0>   the Pi lacks the blob: upload it over core/bulk
//               74 LOADED   <seq> <owner> <name 8>     PLACE <name> works for this owner now
//               75 REFUSED  <seq> <owner> <code>       3 full, 5 bad, 9 abi, 10 hash mismatch, 11 import, 12 clash (the
//                                                      same box's other owner holds it, or the name),
//                                                      13 crashed before
// 32-bit values (size, offset) as 5 bytes (v >> 28, v >> 21 & 7F, v >> 14 & 7F, v >> 7 & 7F, v & 7F), as 51's project
// ID. Names are upper case ASCII, NUL padded to 8.
//
// The upload (since 2026-11-29, design-s8n-bundle-pi-service Q1a): after 73 the box sends BULK 2C OPEN up, kind 1
// (bulk::kKindCode), the OFFER's name and size and the SHA-256 (required for this kind), the bytes in 2D CHUNKs from the
// 6C WANT's offset, then 2E COMMIT. BULK's 6E DONE then says whether code took the bytes: 0, they matched the OFFER
// (owner, name, size, hash), checked, and are on the card, and the OFFER ends with one 74 or 75 (its seq) once the
// control core has loaded them (always after the DONE); non-zero, the OFFER ends there (no 75 follows): 3 busy (the last blob is still being
// handed to the control core: offer again), 5 no such OFFER, 9 abi, 10 not the OFFER's hash, 11 import.
// A BULK 6F during the upload (busy, no hash, the OPEN's hash wrong at COMMIT) leaves the OFFER pending: OPEN again.
// The pending OFFERs (kPending, one an owner) are forgotten at a HELLO; a stalled upload is BULK's (5 s), and an OFFER
// again starts it over or resumes it. One BULK transfer at a time: a code upload and a bundle's box project wait for
// each other (6F 3 busy).
//
// Fast path: an OFFER whose hash is loaded answers 74 at once (control core); one the card holds is read, checked and
// loaded without a transfer. The companion's HELLO forgets which owner offered what (blobs stay loaded, and on the
// card).
//
// Card (the card core's, through kv::Backend): /.rytm/code/<sha256 hex>.scx, written atomically once a transfer is
// committed and its hash and format check; /.rytm/code/index.txt, one line a blob (hash size name last bad), rebuilt
// from the folder when missing; a 16 MB cap (set_cache_cap), oldest offered evicted first, never one offered this boot.
// Crash mark /.rytm/code/.armed: the hashes whose code has run for less than a second (constructors at load, then the
// first second after the first PLACE). A boot that finds it marks those hashes bad: refused with 13 until a new version.
//
// Memory: one code arena carved at boot (8 MB on the Pi), 64 KB a unit, a blob in whole units. The board makes a blob's
// units writable to place it, writable + executable while its constructors run, then read-only + executable; a freed
// blob's units go back to writable, never executable (Board::protect).
//
// Threads: from_host / poll / take_answer / hello on the control core (with core/dsp); card_* on the card core.
// Without a card core (tests) everything runs on one thread. Not in this phase: the companion's code service, the slot
// trig service, LFI sandboxing, a fault or CPU guard per slot.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "../kv/kv.h"
#include "loader.h"

namespace core {
namespace code {

enum Op : uint8_t { kOffer = 0x33, kRetiredChunk = 0x34, kRetiredCommit = 0x35, kDrop = 0x36, kSend = 0x73, kLoaded = 0x74,
                    kRefused = 0x75 };
constexpr int kPending = 8;                    // OFFERs waiting for their upload (one an owner)
constexpr uint32_t kUnit = 64u << 10;          // the arena's unit, the Pi's page size (64 KB granule)
constexpr size_t kArenaBytes = 8u << 20;       // the Pi's code arena
constexpr uint64_t kCacheCap = 16ull << 20;    // the card cache's default cap
constexpr int kBlobs = 16;                     // loaded at once (= dsp::kShipped)
constexpr int kIndexMax = 256;                 // blobs the card index holds

// What the board gives the loader (the Pi: page tables and caches, pi/engine/code_mmu.cpp). null: nothing to do (a
// test whose arena is already readable, writable and executable).
enum Prot : uint8_t { kProtRW = 0, kProtRWX = 1, kProtRX = 2 };
struct Board {
  // [p, p + n) (whole units) to prot; for kProtRWX / kProtRX also cleans the data cache and invalidates the
  // instruction cache over it. False: could not.
  bool (*protect)(void* p, size_t n, Prot prot);
};

// Boot, control core, before the first message: the arena (unit aligned, a multiple of kUnit), two blob buffers of
// kMaxBlob each (the card core's own and the load buffer), the board; registers BULK kind 1 (the upload: core/bulk's
// buffer, bulk::begin, must hold kMaxBlob). False: refused (alignment, sizes).
bool begin(void* arena, size_t arena_bytes, uint8_t* buf_a, uint8_t* buf_b, const Board* board,
           kv::Backend* card = nullptr);   // null: the board's card (kv::CardBackend)
void set_cache_cap(uint64_t bytes);

bool is_code_op(uint8_t op);
// control core: a whole 51 message with a code op. 0: done here (answered or dropped); 1: for the card core
// (kv::link queues it to card_op); -1: malformed (dropped, counted).
// Per box (S8): box is the link slot the message came in on. An owner is that box's owner byte keyed by its slot
// (kv::owner_key): a blob is PLACEd only by an owner that offered it, each answer goes to the box that asked
// (take_answer's box), and a box's HELLO forgets only its own owners and pending OFFERs. The blobs and the card cache
// stay shared by hash. A blob has one owner a box (S8 gap 4, 2026-11-29): the same blob offered by both boxes is loaded
// once, the second box's OFFER answers 74 at once and either box's owner may PLACE it; a DROP lets go of that box's
// hold only, and the blob is unloaded once neither box holds it and no slot does. Within one box a second owner byte
// offering a blob the first holds still answers 75 12, and so does a new version of a name the other box holds.
// Both boxes offering one blob neither has yet: both get 73; BULK takes one upload at a time, so the second box's OPEN
// waits (6F busy) and uploads again, and its load is the first's (answered 74).
int from_host(int box, const uint8_t* m, int n);
void hello(int box);                        // control core: box's companion HELLO (or its link reset)
void poll();                                // control core, often: loads what the card core read, drops, crash marks
int take_answer(uint8_t* out, int cap, int* box = nullptr);   // control core: the next answer, whole F0..F7; 0: none

// card core
bool card_can_take(const uint8_t* m, int n);   // false: the op must wait (the load buffer is still the control core's)
void card_op(int box, const uint8_t* m, int n);
void card_hello(int box);                      // box's companion HELLO reached the card core: its OFFERs are dropped
void card_poll();                              // often: crash marks, the index, a stalled transfer asked again

// /status, tests
struct BlobView { const char* name; const uint8_t* hash; int owner, owner1; int users; uint32_t bytes; };   // box 0's, box 1's owner key, -1 none
int loaded();
bool blob(int i, BlobView* v);
struct Stats {
  // sends: 73s; uploads: BULK kind 1 taken; waited: of those, taken while the load buffer was still the control core's
  uint32_t offers, fast, from_card, sends, uploads, waited, loaded, refused, drops, unloaded, ops_bad;
  int last_refused;
  uint32_t card_blobs;
  uint64_t card_bytes;
};
Stats stats();

// for tests: the card side's state forgotten (as at a boot), so the next card call reads the card again
void card_reboot_for_test();

}  // namespace code
}  // namespace core
