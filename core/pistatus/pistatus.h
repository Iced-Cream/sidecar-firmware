// core/pistatus/pistatus.h - the Pi status reply (S8h; sim/protocol.py 51 1C / 5C): a read-only status per box, asked
// by the box (sidecar-core's sc_pi_status) and drawn box-side by a client mod (sidecar-main's status page). No
// Pi-drawn page. The box asks 1C <seq> <groups> (bit 0 this box, 1 the other box, 2 Pi-wide); the answer is 5C <seq>
// <part> <nparts> <TLV ...>, at most kPart TLV bytes a part, an entry never split. TLV: <tag> <len> <bytes>, all
// 7-bit, numbers as 7-bit groups high first; a reader skips tags it does not know, so the list can grow.
//
// This box's items that the core keeps are written here (the project's name and ID, the store's records, the lock
// sets, the route points, the processor slots, the clock); the rest come from providers the platform sets (this box's
// slot, link, type and UID from core/device; the other box once there are two slots, S2; Pi-wide: Wi-Fi, address,
// paired devices, USB-C, uptime, temperature, power, card), from counters it already keeps for /status.
// Threads: the control core (ask() from core/kv/link.cpp's from_host). Portable.
#pragma once
#include <stdint.h>

namespace core {
namespace pistatus {

constexpr uint8_t kOpAsk = 0x1C, kOpReply = 0x5C;
constexpr int kPart = 100;    // TLV bytes a part
constexpr int kMax = 480;     // TLV bytes in all
enum Group : uint8_t { kThis = 1, kOther = 2, kPi = 4 };
// the tags (sim/protocol.py STATUS_TAGS)
enum Tag : uint8_t {
  kSlot = 0x01, kLink = 0x02, kBoxType = 0x03, kUid = 0x04, kProject = 0x05, kProjectId = 0x06, kClock = 0x07,
  kRecords = 0x08, kLockSets = 0x09, kRoutePoints = 0x0A, kProcSlots = 0x0B, kCodeBlobs = 0x0C,
  kOtherType = 0x20, kOtherUid = 0x21, kOtherLink = 0x22, kOtherProject = 0x23, kOtherPlaying = 0x24,
  kWifi = 0x40, kAddress = 0x41, kPaired = 0x42, kUsbc = 0x43, kUptime = 0x44, kTemp = 0x45, kPower = 0x46,
  kCardFree = 0x47,
};

// A TLV writer: an entry that does not fit is left out whole (counted)
struct Tlv {
  uint8_t* b;
  int n, cap, dropped;
  void num(uint8_t tag, uint32_t v);
  void text(uint8_t tag, const char* s);   // printable ASCII, at most 32
  void bytes(uint8_t tag, const uint8_t* d, int len);   // 7-bit each
};
using Provider = void (*)(Tlv& t);
void set_provider(Group g, Provider p);   // null: none (the group then holds only the core's items, or nothing)

int build(uint8_t groups, uint8_t* out, int cap);   // the TLV bytes for these groups
bool ask(const uint8_t* m, int n);                 // a whole 51 1C: answered at once (core::to_rytm); false: malformed
bool attach();                                     // 1C through core/kv/link.cpp's on_ops (boot, once)

struct Stats { uint32_t asks, parts, bad, dropped; };
Stats stats();
void reset();   // tests
}  // namespace pistatus
}  // namespace core
