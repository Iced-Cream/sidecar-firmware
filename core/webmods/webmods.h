// core/webmods/webmods.h - mods' web bundles (port step S8j, decided 2026-11-28: scope "Mods' own web pages"): a client
// mod (a +Drive mod) carries its own web page, ships it to the Pi through code shipping's transport as a non-executable
// kind, and the Pi keeps it on its card and serves it at /next/mods/<name>/. The Pi never runs anything from a bundle: it
// stores files and hands them to a browser. One store a Pi (/.sidecar, decided 2026-11-28 "one per Pi"); the list of the
// bundles a box's mods shipped is per box, either slot alike.
//
// Host link (51 STORE, version 1, all bytes 7-bit; 32-bit values as 5 bytes, names upper case NUL padded to 8, a SHA-256
// as 37 bytes 7-in-8, as core/code):
//   box -> Pi  26 WEB OFFER <seq> <owner> <sha256 37> <size 5> <name 8>   answer 7B, 7C or 7D
//              27 WEB DROP  <owner> <name 8>                              no answer: off this box's list (the files stay)
//   Pi -> box  7B WEB READY   <seq> <owner> <name 8>   the bundle is on the card and listed for this box
//              7C WEB SEND    <seq> <owner>            the Pi lacks it: upload it over BULK kind 2 (core/bulk), the OPEN
//                                                      with the OFFER's name, size and SHA-256 (required); BULK's 6E DONE
//                                                      0 is then followed by one 7B (or 7D 3 if the card write failed);
//                                                      DONE non-zero ends the OFFER: 3 full, 5 bad format, 6 no such
//                                                      OFFER, 10 not the OFFER's hash
//              7D WEB REFUSED <seq> <owner> <code>     3 full (over the cap, too many files), 5 bad (name, size),
//                                                      12 name clash (the other box lists that name with another hash)
// The fast path: an OFFER whose name and hash the card holds is listed at once (7B), no transfer; a box's mods offer their
// bundles again after each HELLO, as their code blobs. A new hash under a known name replaces the old files.
//
// Per box (S8): the owner is the box's owner byte keyed by its link slot (kv::owner_key); answers go to that box. A box's
// HELLO (or its slot's box leaving) empties its list and forgets its pending OFFERs; the other box's are kept.
//
// The bundle (format "SCWB" version 1; little-endian; sim/protocol.py web_bundle builds one):
//   0  "SCWB"   4  version 1   5  flags 0   6  u16 file count (1..kMaxFiles)
//   8  per file: u8 path length (1..kPathMax), the path, u32 size
//   then each file's bytes in the same order; the total is exactly the header, the table and the files.
// Paths: a-z A-Z 0-9 - _ . and '/', no segment starting with '.' (no "..", no hidden names), no empty segment, no trailing
// '/', no repeats; "index.html" must be one of them (the page /next/mods/<name>/ opens). Any file type: served with
// webnext's Content-Type by extension; the Pi executes none of it.
//
// Card: /.sidecar/www-mods/<name lower case>/<path>, and /.sidecar/www-mods/<name>.bundle (the hash, the size and the
// paths: what a replace removes; beside the folder, so never served); /.sidecar/www-mods/index.txt, one line a bundle
// ("<name> <sha256 hex> <size> <last>"), rebuilt from the .bundle files when missing. The card's total is capped
// (kCardCap): the oldest offered bundle that no box lists goes first; a bundle over the cap alone is refused 3.
//
// /ws scope (scope_of / scope_allows / scope_box): a page under /next/mods/<name>/ opens /ws/mods/<name>[/<slot>] (the path
// form: Circle hands the upgrade no query); the session's scope is the owner that offered the bundle on that box. It sees
// that box's per-box topics only (none of the Pi-wide ones: status, log, boxes), and only that owner's own blocks,
// records and topics are its to read or change; it sends no console commands.

// Threads: from_host / take_answer on the control core; card_op / card_poll / card_hello / card_slot_gone on the card
// core (BULK's kind callback runs there too). list() / json() / scope_of() read the card core's list from another core:
// a list changes a few times a session, and a torn read shows a half-old row for one request at most. Without a card core
// (tests) everything runs on one thread.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "../kv/kv.h"

namespace core {
namespace webmods {

enum Op : uint8_t { kOffer = 0x26, kDrop = 0x27, kReady = 0x7B, kSend = 0x7C, kRefused = 0x7D };
enum Code : uint8_t { kOk = 0, kFull = 3, kBad = 5, kUnknown = 6, kHashBad = 10, kClash = 12 };
constexpr int kBulkKind = 2;                 // core/bulk's kind for the upload
constexpr int kBoxes = 2;
constexpr int kPerBox = 16;                  // bundles listed for one box
constexpr int kPending = 8;                  // OFFERs answered 7C, waiting for their upload
constexpr int kMaxFiles = 64;
constexpr int kPathMax = 100;
constexpr int kNameMax = 8;
constexpr uint32_t kMaxBundle = 1u << 20;    // a bundle's size cap (+Drive payloads; the BULK buffer holds more)
constexpr uint64_t kCardCap = 16ull << 20;   // every stored bundle together
constexpr int kIndexMax = 64;
constexpr char kDir[] = "/.sidecar/www-mods";

// ---- the bundle format (portable; tests, sim) ----
struct File { const char* path; uint8_t path_len; uint32_t off, size; };
// 0: well formed, files[0..*n) point into d; else kBad (format) or kFull (too many files)
int parse(const uint8_t* d, uint32_t n, File* files, int max, int* nfiles);
bool name_ok(const char* name);          // a mod name: 1..8 of A-Z 0-9 _ -
void folder(const char* name, char* out);   // the card folder's name: the name in lower case (out: kNameMax + 1)

// ---- the service ----
// Boot, after bulk::begin: registers BULK kind 2. card: null, the board's card.
bool begin(kv::Backend* card = nullptr);
void set_cap(uint32_t bundle, uint64_t card);   // tests; 0 keeps the default

bool is_web_op(uint8_t op);
// control core: a whole 51 message with a web op. 1: for the card core (kv::link queues it to card_op); 0: answered or
// dropped here; -1: malformed (dropped, counted)
int from_host(int box, const uint8_t* m, int n);
// control core: the next answer, whole F0..F7; 0: none. *box: the box it is for
int take_answer(uint8_t* out, int cap, int* box = nullptr);

// card core; box: the link slot the message came in on
void card_op(int box, const uint8_t* m, int n);
void card_poll();
void card_hello(int box);       // the box's HELLO: its list and pending OFFERs go
void card_slot_gone(int box);   // its box left the slot: the same

// ---- what /status, the page and /ws read ----
struct View { char name[kNameMax + 1]; uint8_t hash[32]; uint32_t bytes; int owner; };   // owner: as the box sent it
int listed(int box);
bool list(int box, int i, View* v);
// {"boxes":[{"slot":0,"mods":[{"name":"FOO","url":"/next/mods/foo/","sha":"<16 hex>","bytes":N,"owner":N}]},...],
//  "card":{"bundles":N,"bytes":N,"cap":N}}; 0: did not fit
size_t json(char* out, size_t max);
// one box's: {"slot":S,"mods":[...]} (the /ws "mods@S" topic); 0: did not fit
size_t json_box(int box, char* out, size_t max);

// GET /next/mods/<name>/[<path>] -> "SD:/.sidecar/www-mods/<name>/<path>" (index.html for the folder); false: not a mod
// URL or unsafe. name in the URL is the folder's (lower case).
bool path(const char* url, char* out, size_t max);

struct Scope { int box; int owner; char name[kNameMax + 1]; };   // owner: kv::owner_key; -1 none
// "/ws/mods/<name>[/<slot>]" (the name in either case): the scope of the mod's page; false: not that form, or no such mod
// listed (on that slot; without a slot, the one box listing it: two boxes listing it need the slot)
bool scope_of(const char* path, Scope* s);
// may a scoped session use what box's owner owns? (owner as kv::owner_key)
inline bool scope_allows(const Scope& s, int box, int owner_key) { return s.owner >= 0 && s.box == box && s.owner == owner_key; }
// may it see a topic of box (-1: a Pi-wide topic, never)?
inline bool scope_box(const Scope& s, int box) { return s.owner >= 0 && box >= 0 && s.box == box; }

struct Stats {
  uint32_t offers, fast, sends, uploads, ready, refused, drops, ops_bad, evicted, write_fail;
  int last_refused;
  uint32_t card_bundles;
  uint64_t card_bytes;
};
Stats stats();
void card_reboot_for_test();   // the card side forgotten, as at a boot

}  // namespace webmods
}  // namespace core
