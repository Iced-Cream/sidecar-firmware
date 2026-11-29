// core/bulk/bulk.h - the generic bulk transfer (port step S8n, decided 2026-11-29: design-s8n-bundle-pi-service): a box's
// mod moves a whole blob of bytes to the Pi or takes one back, in chunks, resumable, over host-link 51 STORE. Code
// shipping's chunked transport (core/code: OFFER / CHUNK / COMMIT, WANT) generalised: the Pi knows nothing about the
// bytes; a "kind" names who takes them (kind 0, the box project: the bundle service; kind 1, a shipped code blob the Pi
// lacks after code's 33 OFFER answered 73 SEND: core/code, since 2026-11-29, which retired code's own 34 CHUNK / 35
// COMMIT; its OFFER stays the hash-first fast path).
//
// Host link (51, version 1; all bytes 7-bit; 32-bit values as 5 bytes, as core/code; names upper case ASCII, NUL padded
// to 8; a SHA-256 as 37 bytes 7-in-8):
//   box -> Pi  2C OPEN   <seq> <owner> <dir: 0 up, 1 down> <kind> <size 5> <name 8> [<sha256 37>]   answer 6C or 6F
//                        up: size the bytes the box will send, the hash (optional) checked at COMMIT;
//                        down: size 0, name what the box asks for (the kind's source says what that is)
//              2D CHUNK  <seq> <owner> <offset 5> <data: up to 112 bytes 7-in-8>   up: data, no answer (a gap asks 6C)
//                        <seq> <owner> <offset 5>                                   down: a pull, answer 6D
//              2E COMMIT <seq> <owner>                                              up: answer 6E (or 6C, 6F)
//              2F CLOSE  <seq> <owner>                                              ends the transfer either way, no answer
//   Pi -> box  6C WANT    <seq> <owner> <offset 5> <size 5>   up: send CHUNKs from offset; down: size the bytes there are
//              6D CHUNK   <seq> <owner> <offset 5> <data: up to 112 bytes 7-in-8>   down: the bytes at offset
//              6E DONE    <seq> <owner> <result>              up: the kind took the bytes (0) or its own code (1..127)
//              6F REFUSED <seq> <owner> <code>                3 full (too big, busy), 5 bad (also: no hash for a kind
//                                                             that needs one), 6 no such kind / name, 10 hash mismatch
// Per box (S8): an owner is a box's owner byte keyed by its link slot (kv::owner_key), so either box may use BULK and each
// answer goes to the box whose transfer it is (take_answer's box); a box's HELLO ends only its own transfer.
// One transfer at a time (the bulk buffer); a new OPEN from the same owner replaces its transfer, from another owner
// while one is under way is refused 3 (busy) until it ends or stalls (kStallMs without a CHUNK). The link's HELLO ends
// a transfer. An OPEN up with the same kind, name, size and hash as the transfer under way resumes it (6C from what
// arrived).
//
// Threads: from_host / take_answer on the control core; card_op / card_poll / card_hello on the card core (the kinds'
// callbacks run there: they may use the card). Without a card core (tests) everything runs on one thread.
#pragma once
#include <stdint.h>

namespace core {
namespace bulk {

enum Op : uint8_t { kOpen = 0x2C, kChunk = 0x2D, kCommit = 0x2E, kClose = 0x2F,
                    kWant = 0x6C, kData = 0x6D, kDone = 0x6E, kRefused = 0x6F };
enum Code : uint8_t { kOk = 0, kFull = 3, kBad = 5, kUnknown = 6, kHashBad = 10 };
enum Dir : uint8_t { kUp = 0, kDown = 1 };
constexpr int kKinds = 8;
constexpr int kKindBoxProject = 0;   // core/bundle/service
constexpr int kKindCode = 1;         // core/code: a blob after 73 SEND (the OPEN must carry its SHA-256)
constexpr int kKindWeb = 2;          // core/webmods: a mod's web bundle after 7C WEB SEND (S8j; SHA-256 required)
constexpr uint32_t kStallMs = 5000;
constexpr int kNameMax = 8;

// A kind: who takes the bytes an upload brought, and who gives the bytes a download asks for (either may be null: that
// direction refused 6). Card core.
struct Kind {
  uint32_t max;   // bytes an upload may bring (and the buffer must hold)
  // up: the whole upload, checked (size; the hash when the box sent one). 0: taken; 1..127: the box's DONE result
  int (*committed)(int owner, const char* name, const uint8_t* d, uint32_t n);
  // down: the bytes for name (valid until the transfer ends); false: no such thing (refused 6)
  bool (*source)(int owner, const char* name, const uint8_t** d, uint32_t* n);
  bool need_hash;   // an OPEN up without the SHA-256 is refused 5
};
bool set_kind(int kind, const Kind& k);   // boot (or a test); false: kind out of range

// Boot: the bulk buffer (the largest upload any kind takes). False: none given.
bool begin(uint8_t* buf, uint32_t bytes);

bool is_bulk_op(uint8_t op);
// control core: a whole 51 message with a bulk op. 1: for the card core (kv::link queues it to card_op); 0: answered
// or dropped here; -1: malformed (dropped, counted)
int from_host(const uint8_t* m, int n);
// control core: the next answer, whole F0..F7; 0: none. *box: the box it is for (the asking owner's link slot)
int take_answer(uint8_t* out, int cap, int* box = nullptr);

// card core; box: the link slot the message came in on
void card_op(int box, const uint8_t* m, int n);
void card_poll();           // often: a stalled transfer forgotten
void card_hello(int box);   // box's HELLO reached the card core: its transfer ends (another box's goes on)

struct Stats {
  uint32_t opens, chunks, commits, closes, done, refused, wants, data, stalls, ops_bad;
  int last_refused;
  bool on;
  uint8_t dir, kind, owner;   // owner: kv::owner_key (the box in bit 7)
  uint32_t got, size;
};
Stats stats();
void reset_for_tests();

}  // namespace bulk
}  // namespace core
