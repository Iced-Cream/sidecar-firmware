// core/bundle/service.h - the Pi's bundle service (port step S8n; ops decided 2026-11-29, design-s8n-bundle-pi-service):
// one bundle per box project, packed and unpacked on the card core. The box's mod starts a job with a dedicated op; the
// box project itself travels over the generic bulk transfer (core/bulk, kind 0).
//
// Host link (51, version 1; 32-bit values as 5 bytes; one job a Pi at a time; seq is the EXPORT / IMPORT's):
//   box -> Pi  3E EXPORT <seq> <owner> <len> <project name, 1..16 printable ASCII>
//                 79 PROGRESS phase 1: send the box project now (BULK up, kind 0, any name); on its COMMIT the Pi packs
//                 (phase 2) the box stream, the open project's STORE folder, its pool list and the pool samples it names
//                 (the asking box's pool, core/samples) and the hashes of the blobs loaded into
//                 /Bundles/<name>.sidecar.zip (" 2", " 3" ... when taken), then 7A DONE 0
//              3F IMPORT <seq> <owner> <len> <file name in /Bundles, 1..100>
//                 79 PROGRESS phases 3 (checking: the whole bundle, nothing written on one wrong byte), 4 (restoring:
//                 the samples, then the STORE folder and the pool list under the bundle's project ID, or a new ID when
//                 the box has records or a pool list under it), then 7A DONE 0 with the project ID the box must use and
//                 the box stream's size; the box takes the stream with BULK down, kind 0, "PROJECT"
//              25 CANCEL <seq> <owner>       the job ends, a half-done bundle or restore removed; 7A DONE 1
//   Pi -> box  79 PROGRESS <seq> <owner> <phase> <done 5> <total 5>
//              7A DONE <seq> <owner> <code> <project 5> <size 5> <len> <text>
//                 0 ok (export: the bundle's file name and size; import: the project's name, ID and box stream size),
//                 1 cancelled, 3 full, 5 bad, 6 no such bundle, 7 no project open, 8 busy, 10 damaged, 11 a format
//                 this Sidecar does not read
//
// Pool samples (S8n part 3, rules from the old line's BUNDLES.md "Import" / "Pool lists"):
//   export: the card's pool list for the project (<box folder>/samples/<project>.lst) goes in as it is (entry
//     "pool/samples.lst", format samplepool); every file it names is hashed (a piece a card_poll), files with the same
//     content share one entry (all their paths listed), a file not on the card is listed in "missing". Entry names:
//     "samples/<path below /Samples>", else "samples/_/<sha256, 16 hex>-<file name>".
//   import: each sample path goes to the first of: its own path (under /Samples, no '.' folder), then
//     /Samples/Projects/<project>/<path below /Samples>, /Samples/Projects/<project>/<file name>, "<name> 2" .. "<name> 9"
//     there, that is free (written) or already holds the same content (reused; compared by SHA-256). The pool list is
//     written under the project's ID with each row's path changed to where its sample went, so the box's sounds find
//     their samples by the same index.
// Streaming: samples never sit in the job buffer. The export renders the zip a 64 KB piece a card_poll (zip.h render)
//   into <bundle>.tmp, reading each sample again from the card with its hashes checked as it goes (a file changed
//   since it was hashed fails the export, 5), then renames it. The import reads the bundle by ranges: structure and
//   manifest first, then every entry hashed (nothing written on one wrong byte), the restore plan, the samples copied
//   (<dest>.tmp, renamed), the records and the pool list last. The job buffer holds the box stream (kBoxMax), the
//   records, the pool list, the manifest (1 MB) and one piece: a project past it is refused 3.
// Not covered: power cuts in the middle of a restore (no staging folder and commit log as the old line's); a sample
//   whose content sits elsewhere on the card is written again (no library to look it up); an instrument (.sfz) moved
//   away from its own path finds members it names relatively only where they moved with it; a box whose UID was
//   never read (a hello or a stock Rytm's 35 with no USB UID and no RPC answer) exports UID 00000000.
//
// Threads: from_host / take_answer on the control core; card_* on the card core (bulk's kind 0 callbacks too).
#pragma once
#include <stdint.h>

#include "manifest.h"

namespace core {
namespace bundle {
namespace service {

enum Op : uint8_t { kExport = 0x3E, kImport = 0x3F, kCancel = 0x25, kProgress = 0x79, kDone = 0x7A };
enum Code : uint8_t { kOk = 0, kCancelled = 1, kFull = 3, kBad = 5, kNotFound = 6, kNoProject = 7, kBusy = 8,
                      kDamaged = 10, kFormat = 11 };
enum Phase : uint8_t { kWaitBox = 1, kPacking = 2, kChecking = 3, kRestoring = 4 };
constexpr uint32_t kJobBytes = 32u << 20;   // the Pi's job buffer
constexpr uint32_t kBoxMax = 4u << 20;      // a box project's stream (the bulk buffer)
constexpr const char* kDir = "/Bundles";

// What the service needs to know about the box and the Sidecar for a manifest (box type / UID / name, the Sidecar's
// version and board, created / clock). Called on the card core at an export. Null: the box of the job's link slot
// (its holder's type, its DeviceUID, its name.txt label); 00000000 when its UID is not known.
using Describe = void (*)(Manifest* m);
// Boot: the job buffer. Registers bulk kind 0. False: no buffer.
bool begin(uint8_t* job, uint32_t bytes, Describe d = nullptr);

bool is_bundle_op(uint8_t op);
int from_host(const uint8_t* m, int n);   // control core: 1 for the card core, 0 dropped here, -1 malformed
int take_answer(uint8_t* out, int cap, int* box = nullptr);   // control core; *box: the asking box (S8)

void card_op(int box, const uint8_t* m, int n);   // box: the link slot the op came in on (its sample pool)
void card_poll();    // the job's next piece (a hash, a write, a copy)
void card_hello(int box);   // box's HELLO: its job under way ends (cancelled); another box's goes on (S8)

struct Stats {
  uint32_t exports, imports, done, failed, cancelled, ops_bad;
  int last_code;
  bool busy;
  uint8_t phase;
  char last[104];   // the last bundle written or read
};
Stats stats();
void reset_for_tests();

}  // namespace service
}  // namespace bundle
}  // namespace core
