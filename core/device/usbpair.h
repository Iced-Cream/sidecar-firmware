// core/device/usbpair.h - the Sidecar device's shape on USB-C with two boxes (port step S8c; design
// Projects/Sidecar/notes/design-s8c-two-box-usbc-device-2026-11-28.md, decided 2026-11-28): which boxes the device carries,
// in which order, under which identity, and the pair remembered in /.sidecar.
//
// Rules (Q1, decided 2026-11-28: keep the last pair):
//   - two boxes attached: the two-box device for them; they are the pair from then on (saved when it changed).
//   - one box attached, and it is in the remembered pair: the two-box device stays, the away box's function silent on the
//     timer (a box's OS update, reboot or replug never cuts the other box's audio).
//   - one box attached that is not in the pair: the one-box device for it, and the pair forgotten (a different box took
//     the place of both; the next second box makes a new pair). Reading of "until a different box takes its place" for
//     the case where neither box of the pair is there: the design leaves it open.
//   - no box attached: the two-box device while a pair is remembered (a boot with the same pair enumerates it at once),
//     else today's no-box device.
// Function order is canonical, never attach order: by box type (Rytm, A4, Digitakt), then DeviceUID. The same pair gives
// the same device whichever box came first.
//
// Identity: one box and no box keep the serial "PI4" (today's); two boxes "PI4-<t1><uid1>-<t2><uid2>" (type letter R/A/D,
// the last 4 hex digits of each DeviceUID, upper case, canonical order), so Windows and macOS keep each physical pair's
// names and endpoints apart (T192/T194). UIDs are the big-endian value (device-uid-byte-order), 8 hex digits on the card.
//
// The pair file (core/fmt "usbpair", /.sidecar/usbpair.txt): one line, "<t1> <uid1> <t2> <uid2>", e.g.
// "R 3fa2c001 A 9f003fa2", canonical order, the UIDs as 8 lowercase hex digits. Portable, header only
// (core/tests/test_usbpair.cpp).
#pragma once
#include <stdint.h>
#include <string.h>

namespace core {
namespace usbpair {

constexpr char kPath[] = "/.sidecar/usbpair.txt";

enum Type : uint8_t { kNone = 0, kRytm, kA4, kDigitakt, kTypes };   // the canonical order
struct Box {
  uint8_t type;   // Type
  uint32_t uid;   // DeviceUID, the big-endian value
};
inline bool same(const Box& a, const Box& b) { return a.type == b.type && a.uid == b.uid; }
inline bool valid(const Box& b) { return b.type > kNone && b.type < kTypes; }
// canonical order: type, then UID
inline bool before(const Box& a, const Box& b) { return a.type != b.type ? a.type < b.type : a.uid < b.uid; }

inline char letter(uint8_t t) { return t == kRytm ? 'R' : t == kA4 ? 'A' : t == kDigitakt ? 'D' : '?'; }
inline uint8_t from_letter(char c) { return c == 'R' ? kRytm : c == 'A' ? kA4 : c == 'D' ? kDigitakt : kNone; }
// the box's name for the computer (its own Overbridge product name)
inline const char* product(uint8_t t) {
  return t == kRytm ? "Analog Rytm MKII" : t == kA4 ? "Analog Four MKII" : t == kDigitakt ? "Digitakt" : "Box";
}

struct Pair {
  Box box[2];   // canonical order: box[0] is function 1
  bool set;
};
inline Pair make(const Box& x, const Box& y) {
  Pair p;
  p.set = true;
  p.box[0] = before(y, x) ? y : x;
  p.box[1] = before(y, x) ? x : y;
  return p;
}
inline bool same(const Pair& a, const Pair& b) {
  return a.set == b.set && (!a.set || (same(a.box[0], b.box[0]) && same(a.box[1], b.box[1])));
}
inline bool in(const Pair& p, const Box& b) { return p.set && (same(p.box[0], b) || same(p.box[1], b)); }

enum Shape : uint8_t { kNoBox = 0, kOneBox, kTwoBox };
struct Decision {
  Shape shape;
  Pair pair;    // kTwoBox: the device's two functions; the pair remembered after this (set false: forgotten)
  Box one;      // kOneBox: the box
  bool save;    // the pair changed: write the file (or remove it when !pair.set)
};
// what the device is for the boxes attached now (0..2 of them) and the pair remembered (from the card, or seen this boot)
inline Decision decide(const Pair& remembered, const Box* attached, int n) {
  Decision d;
  memset(&d, 0, sizeof d);
  d.pair = remembered;
  if (n >= 2 && !same(attached[0], attached[1])) {
    d.shape = kTwoBox;
    d.pair = make(attached[0], attached[1]);
    d.save = !same(d.pair, remembered);
  } else if (n >= 1) {
    if (in(remembered, attached[0])) {
      d.shape = kTwoBox;
    } else {
      d.shape = kOneBox;
      d.one = attached[0];
      d.pair.set = false;
      d.save = remembered.set;
    }
  } else {
    d.shape = remembered.set ? kTwoBox : kNoBox;
  }
  return d;
}
// the device changes (a replug) when the shape or the boxes it carries change
inline bool changed(const Decision& a, const Decision& b) {
  if (a.shape != b.shape) return true;
  if (a.shape == kTwoBox) return !same(a.pair, b.pair);
  if (a.shape == kOneBox) return !same(a.one, b.one);
  return false;
}

inline void hex(char* o, uint32_t v, int digits, bool upper) {
  const char* h = upper ? "0123456789ABCDEF" : "0123456789abcdef";
  for (int i = digits - 1; i >= 0; --i, v >>= 4) o[i] = h[v & 15];
}
// the two-box device's serial: "PI4-R3F2A-AC001" (cap >= 16); the board's prefix ("PI4", "PI5") first
inline int serial(char* o, int cap, const char* board, const Pair& p) {
  const int nb = (int)strlen(board), n = nb + 12;
  if (!p.set || cap < n + 1) return 0;
  memcpy(o, board, nb);
  char* q = o + nb;
  for (int k = 0; k < 2; ++k) {
    *q++ = '-';
    *q++ = letter(p.box[k].type);
    hex(q, p.box[k].uid & 0xFFFF, 4, true);
    q += 4;
  }
  *q = 0;
  return n;
}
// function k's name for the computer: "Analog Rytm MKII (Sidecar)", or with two boxes of one type
// "Analog Rytm MKII 3F2A (Sidecar)" (the last 4 hex digits of its UID: stable across boots, unlike a slot)
inline int label(char* o, int cap, const Pair& p, int k) {
  const Box& b = p.box[k];
  const bool twin = p.set && p.box[0].type == p.box[1].type;
  const char* name = product(b.type);
  const int nn = (int)strlen(name), n = nn + (twin ? 5 : 0) + 10;
  if (cap < n + 1) return 0;
  memcpy(o, name, nn);
  char* q = o + nn;
  if (twin) {
    *q++ = ' ';
    hex(q, b.uid & 0xFFFF, 4, true);
    q += 4;
  }
  memcpy(q, " (Sidecar)", 10);
  q[10] = 0;
  return n;
}

// the file's line (cap >= 22, with the newline): "R 3fa2c001 A 9f003fa2\n"
inline int format(char* o, int cap, const Pair& p) {
  if (!p.set || cap < 23) return 0;
  char* q = o;
  for (int k = 0; k < 2; ++k) {
    if (k) *q++ = ' ';
    *q++ = letter(p.box[k].type);
    *q++ = ' ';
    hex(q, p.box[k].uid, 8, false);
    q += 8;
  }
  *q++ = '\n';
  *q = 0;
  return (int)(q - o);
}
// one line as format() writes it (a trailing \r, \n and spaces allowed; hex digits of either case); false: not a pair
// (two of one box, an unknown type, the order not canonical)
inline bool parse(const char* s, int n, Pair* p) {
  while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) --n;
  if (n != 21 || s[1] != ' ' || s[10] != ' ' || s[12] != ' ') return false;
  Pair r;
  r.set = true;
  for (int k = 0; k < 2; ++k) {
    const char* f = s + k * 11;
    r.box[k].type = from_letter(f[0]);
    if (!valid(r.box[k])) return false;
    uint32_t v = 0;
    for (int i = 2; i < 10; ++i) {
      const char c = f[i];
      const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
      if (d < 0) return false;
      v = v << 4 | (uint32_t)d;
    }
    r.box[k].uid = v;
  }
  if (!before(r.box[0], r.box[1])) return false;   // canonical, and two different boxes
  *p = r;
  return true;
}

}  // namespace usbpair
}  // namespace core
