// core/screen/panel.h - each box's panel as the drawing service sees it (S8 named gap 1, 2026-11-29): the canvas size, the
// encoders, the key codes and the default catch mask, per box type, so a client draws and reads keys the same way on the
// Rytm MKII and the A4 MKII.
//
// Which panel a slot has: the box's 1B SCRKEYS table (1 Rytm MKII, 2 A4 MKII; a stack companion, sidecar-core 0.9+ and
// companion-a4 0.4+, sends it once per hello, after the Pi's 58), else the Rytm's: a box that never said 1B speaks the
// Rytm's codes whatever its type (docs/device-profiles.md "Remote UI on a box": an older A4 or Digitakt mod translates its
// keys and encoders to them), so its profile alone does not pick the A4's table. 1B is forgotten when the box leaves.
//
// What is the same on both boxes (A4 1.56 traced 2026-11-28, trace-a4-screen-calls-s8h): the frame (128 x 64, the same
// bitmap layout, ui::Canvas as it is), the 17 stock fonts' sizes, and the codes of the arrows, YES, NO, FUNC, PAGE, the
// transport, the 16 trigs, BANK A..H, GLOBAL, QPER, FILL, SONG, CHAIN, TEMPO and the encoder pushes (0x70 + encoder).
// What differs: the encoders (Rytm A..H + LEVEL = 9, LEVEL index 8; A4 A..J + LEVEL/DATA = 11, LEVEL index 10), the
// track keys (Rytm pads 0x90..0x9B; A4 0x20..0x25, where 0x90..0x94 are KIT SND TRK PTN SONG), the page keys
// (Rytm TRIG SRC SMPL FLTR AMP LFO 0x30..0x35; A4 PERF ARP NOTE OSC1 OSC2 FILTER AMP ENV LFO 0x30..0x38), the A4's
// keyboard (0x10..0x1C, the Rytm's FX MUTE CHRO SCNE PERF there) and the Rytm's TRK modifier 0x86 (none on the A4).
// Portable; any core (plain reads).
#pragma once
#include <stdint.h>

namespace core {
namespace screen {

// The box types of 1B (sim/protocol.py SCRKEYS)
enum PanelId : uint8_t { kPanelNone = 0, kPanelRytm = 1, kPanelA4 = 2 };

// The keys a client can name whatever the box. kKeyTrack1.. is the key for that track: the Rytm's pads BD..CB (1..12),
// the A4's track keys 1..4, FX (5), CV (6). kKeyPage1.. is the box's parameter page keys, left to right (Rytm TRIG SRC
// SMPL FLTR AMP LFO; A4 PERF ARP NOTE OSC1 OSC2 FILTER AMP ENV LFO). kKeyPushA + i: encoder i's push (kKeyPushA +
// level_enc: LEVEL's).
enum Key : uint8_t {
  kKeyNone = 0,
  kKeyLeft, kKeyRight, kKeyUp, kKeyDown, kKeyYes, kKeyNo,
  kKeyFunc, kKeyPage, kKeyRecord, kKeyPlay, kKeyStop,
  kKeyGlobal, kKeyQper, kKeyFill, kKeySong, kKeyChain, kKeyTempo,
  kKeyTrig1, kKeyTrig16 = kKeyTrig1 + 15,
  kKeyBankA, kKeyBankH = kKeyBankA + 7,
  kKeyPushA, kKeyPushLast = kKeyPushA + 15,
  kKeyTrack1, kKeyTrackLast = kKeyTrack1 + 11,
  kKeyPage1, kKeyPageLast = kKeyPage1 + 8,
  kKeyCount
};

struct Panel {
  PanelId id;
  const char* name;           // "rytm", "a4" (/status)
  int w, h;                   // the frame in pixels: 128 x 64 on both (ui::kW x ui::kH)
  uint8_t encoders;           // encoder indexes 0..encoders-1 in 32 and the catch mask
  uint8_t level_enc;          // LEVEL's (DATA's on the A4) index
  uint8_t tracks, pages;      // how many kKeyTrack / kKeyPage keys it has
  const uint8_t* codes;       // by Key: the box's code, 0xFF none
  const uint8_t* catch_keys;  // the default catch mask's keys (a client with no mask): navigation and the keys that
  uint8_t n_catch;            // would open a stock page or menu under the page; never the keyboard, trigs or transport
};

const Panel& panel_for(uint8_t id);   // 1B's box type; an unknown one: the Rytm's
const Panel& panel();                 // the slot in hand's (device::cur())
const Panel& panel_of(int slot);      // that slot's; out of range: the Rytm's
// A key code of the slot in hand's box <-> its name. key_of: kKeyNone for a code the panel does not name (the A4's
// keyboard, the Rytm's FX..PERF and TRK: clients still get the raw code). code_of: -1 for a key the box lacks.
Key key_of(int code);
int code_of(Key k);
Key key_of(const Panel& p, int code);
int code_of(const Panel& p, Key k);
const char* key_name(Key k);          // "YES", "TRACK3", "PUSHA" ...; "" kKeyNone or out of range
// The default catch mask (37) for panel p: its catch_keys and every encoder with its push. b: kMaskBytes (screen.h).
void default_mask(const Panel& p, uint8_t* b);

}  // namespace screen
}  // namespace core
