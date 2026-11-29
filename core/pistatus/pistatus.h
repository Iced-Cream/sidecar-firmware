// core/pistatus/pistatus.h - the Pi status reply (S8h; sim/protocol.py 51 1C / 5C): a read-only status per box, asked
// by the box (sidecar-core's sc_pi_status) and drawn box-side by a client mod (sidecar-main's status page). No
// Pi-drawn page. The box asks 1C <seq> <groups> (bit 0 this box, 1 the other box, 2 Pi-wide); the answer is 5C <seq>
// <part> <nparts> <TLV ...>, at most kPart TLV bytes a part, an entry never split. TLV: <tag> <len> <bytes>, all
// 7-bit, numbers as 7-bit groups high first; a reader skips tags it does not know, so the list can grow.
//
// Per box (S8h, one screen a slot): the box asking is the slot in hand (device::cur()); the other box is the other slot.
// Written here from what the core keeps: this box's slot, link, type and UID (core/device; the head of the reply), its
// route points, processor slots and clock (its own, S8a); the project's name and ID, the store's records and the lock
// sets only for the base box (kv and locks are single-instance: another box gets none rather than the base box's, a
// named gap until their S8 step); the other box's link (0 none), type, UID tail (its last 4 hex digits), project (when it
// is the base box) and whether it plays. Providers the platform sets add to a group (Pi-wide: Wi-Fi, address, paired
// devices, USB-C, uptime, temperature, power, card), from counters it already keeps for /status.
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
// kLink's values (sim/protocol.py: 0 USB-C, 1 relay, 2 USB-A, 3 TCP) and kBoxType's (SCR_KEYS_*)
enum : uint8_t { kLinkUsbc = 0, kLinkRelay = 1, kLinkUsba = 2, kLinkTcp = 3 };
enum : uint8_t { kTypeRytm = 1, kTypeA4 = 2, kTypeDigitakt = 3 };
// Slot s's link as the platform knows it; -1 (or no function): the transport carrying it, 0 kLinkUsbc, 1 kLinkUsba
using LinkKindFn = int (*)(int s);
void set_link_kind(LinkKindFn f);

int build(uint8_t groups, uint8_t* out, int cap);   // the TLV bytes for these groups
bool ask(const uint8_t* m, int n);                 // a whole 51 1C: answered at once (core::to_rytm); false: malformed
bool attach();                                     // 1C through core/kv/link.cpp's on_ops (boot, once)

struct Stats { uint32_t asks, parts, bad, dropped; };
Stats stats();
void reset();   // tests
}  // namespace pistatus
}  // namespace core
