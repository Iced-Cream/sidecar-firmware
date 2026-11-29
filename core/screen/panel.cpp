// core/screen/panel.cpp - see panel.h. The codes: the Rytm's from rytm-emu's measured panel map (sim/protocol.py RUI_KEYS);
// the A4's from the A4 1.56 panel slot table, all 96 entries read against analog-emu's A4_KEYS (trace 2026-11-28 5.1),
// UP / DOWN read in its scale menu's handler (sim/protocol.py A4_KEYS).
#include "screen/panel.h"

#include <string.h>

#include "device/device.h"
#include "screen/screen.h"
#include "ui/ui.h"

namespace core {
namespace screen {
namespace {

struct Codes {
  uint8_t c[kKeyCount];
};

// what both boxes share (panel.h): the arrows, YES, NO, FUNC, PAGE, transport, trigs, banks, menus, encoder pushes
constexpr void common(Codes& t, int encoders) {
  for (auto& x : t.c) x = 0xFF;
  t.c[kKeyLeft] = 0x40, t.c[kKeyRight] = 0x41, t.c[kKeyUp] = 0x42, t.c[kKeyDown] = 0x43;
  t.c[kKeyYes] = 0x44, t.c[kKeyNo] = 0x45;
  t.c[kKeyFunc] = 0x80, t.c[kKeyPage] = 0x84;
  t.c[kKeyRecord] = 0x50, t.c[kKeyPlay] = 0x51, t.c[kKeyStop] = 0x52;
  t.c[kKeyGlobal] = 0xB0, t.c[kKeyQper] = 0xB1, t.c[kKeyFill] = 0xB2;
  t.c[kKeySong] = 0x81, t.c[kKeyChain] = 0x82, t.c[kKeyTempo] = 0x83;
  for (int i = 0; i < 16; ++i) t.c[kKeyTrig1 + i] = (uint8_t)i;
  for (int i = 0; i < 8; ++i) t.c[kKeyBankA + i] = (uint8_t)(0xC0 + i);
  for (int i = 0; i < encoders; ++i) t.c[kKeyPushA + i] = (uint8_t)(0x70 + i);
}

constexpr int kRytmEnc = 9, kA4Enc = 11;
constexpr Codes rytm_codes() {
  Codes t{};
  common(t, kRytmEnc);
  for (int i = 0; i < 12; ++i) t.c[kKeyTrack1 + i] = (uint8_t)(0x90 + i);   // pads BD..CB
  for (int i = 0; i < 6; ++i) t.c[kKeyPage1 + i] = (uint8_t)(0x30 + i);     // TRIG SRC SMPL FLTR AMP LFO
  return t;
}
constexpr Codes a4_codes() {
  Codes t{};
  common(t, kA4Enc);
  for (int i = 0; i < 6; ++i) t.c[kKeyTrack1 + i] = (uint8_t)(0x20 + i);    // tracks 1..4, FX, CV
  for (int i = 0; i < 9; ++i) t.c[kKeyPage1 + i] = (uint8_t)(0x30 + i);     // PERF ARP NOTE OSC1 OSC2 FILTER AMP ENV LFO
  return t;
}
constexpr Codes kRytmCodes = rytm_codes(), kA4Codes = a4_codes();

// Default catch masks. The Rytm's is the one core/screen always had.
constexpr uint8_t kRytmCatch[] = {0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x84,   // LEFT RIGHT UP DOWN YES NO PAGE
                                  0x30, 0x31, 0x32, 0x33, 0x34, 0x35,         // TRIG SRC SMPL FLTR AMP LFO
                                  0x10, 0xB0, 0xB4, 0xB5, 0xB1, 0x81, 0x82,   // FX GLOBAL SAMPLER PLAYMODE QPER SONG CHAIN
                                  0x86};                                      // TRK
// The A4's: the same roles in its codes. Its keyboard (0x10..0x1C) and track keys (0x20..0x25) stay stock's, as the
// Rytm's pads do; 0x86 is an empty slot on the A4.
constexpr uint8_t kA4Catch[] = {0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x84,               // LEFT RIGHT UP DOWN YES NO PAGE
                                0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38,   // PERF ARP NOTE OSC1..LFO
                                0xB3, 0xB0, 0xB1, 0x81, 0x82,                           // MIX GLOBAL QPER SONG MODE CHAIN
                                0x90, 0x91, 0x92, 0x93, 0x94};                          // KIT SND TRK PTN SONG
static_assert(sizeof kRytmCatch <= 255 && sizeof kA4Catch <= 255, "n_catch");

constexpr Panel kRytm = {kPanelRytm, "rytm", ui::kW, ui::kH, kRytmEnc, 8, 12, 6, kRytmCodes.c, kRytmCatch,
                         (uint8_t)sizeof kRytmCatch};
// The A4 MKII's frame is 128 x 64 in the Rytm's bitmap layout (A4 1.56: its frame bitmap is made 0x80 x 0x40; trace 3).
// LEVEL/DATA is encoder 10 (11 on an Analog Keys, which has no profile here).
constexpr Panel kA4P = {kPanelA4, "a4", ui::kW, ui::kH, kA4Enc, 10, 6, 9, kA4Codes.c, kA4Catch, (uint8_t)sizeof kA4Catch};
static_assert(kA4Enc <= 16 && kRytmEnc <= 16, "the catch mask holds 16 encoders (kKeyPushA..kKeyPushLast)");

constexpr const char* kNames[] = {
    "", "LEFT", "RIGHT", "UP", "DOWN", "YES", "NO", "FUNC", "PAGE", "RECORD", "PLAY", "STOP",
    "GLOBAL", "QPER", "FILL", "SONG", "CHAIN", "TEMPO",
    "TRIG1", "TRIG2", "TRIG3", "TRIG4", "TRIG5", "TRIG6", "TRIG7", "TRIG8",
    "TRIG9", "TRIG10", "TRIG11", "TRIG12", "TRIG13", "TRIG14", "TRIG15", "TRIG16",
    "BANKA", "BANKB", "BANKC", "BANKD", "BANKE", "BANKF", "BANKG", "BANKH",
    "PUSHA", "PUSHB", "PUSHC", "PUSHD", "PUSHE", "PUSHF", "PUSHG", "PUSHH",
    "PUSHI", "PUSHJ", "PUSHK", "PUSHL", "PUSHM", "PUSHN", "PUSHO", "PUSHP",
    "TRACK1", "TRACK2", "TRACK3", "TRACK4", "TRACK5", "TRACK6", "TRACK7", "TRACK8",
    "TRACK9", "TRACK10", "TRACK11", "TRACK12",
    "PAGE1", "PAGE2", "PAGE3", "PAGE4", "PAGE5", "PAGE6", "PAGE7", "PAGE8", "PAGE9",
};
static_assert(sizeof kNames / sizeof *kNames == kKeyCount, "a name for every key");

// The box's 1B, else the Rytm's: a box that has not said 1B speaks the Rytm's codes (docs/device-profiles.md, "Remote UI on a
// box": an older A4 or Digitakt mod translates its keys), whatever its profile
const Panel& for_link(const device::Link& l) { return panel_for(screen::view(l.index).keys_table); }
}  // namespace

const Panel& panel_for(uint8_t id) { return id == kPanelA4 ? kA4P : kRytm; }
const Panel& panel() { return for_link(device::cur()); }
const Panel& panel_of(int slot) {
  if (slot < 0 || slot >= device::kLinks) return kRytm;
  return for_link(device::g_links[slot]);
}
Key key_of(const Panel& p, int code) {
  if (code < 0 || code > 0xFE) return kKeyNone;
  for (int k = 1; k < kKeyCount; ++k)
    if (p.codes[k] == code) return (Key)k;
  return kKeyNone;
}
int code_of(const Panel& p, Key k) {
  if (k <= kKeyNone || k >= kKeyCount || p.codes[k] == 0xFF) return -1;
  return p.codes[k];
}
Key key_of(int code) { return key_of(panel(), code); }
int code_of(Key k) { return code_of(panel(), k); }
const char* key_name(Key k) { return k > kKeyNone && k < kKeyCount ? kNames[k] : ""; }
void default_mask(const Panel& p, uint8_t* b) {
  memset(b, 0, kMaskBytes);
  for (int i = 0; i < p.n_catch; ++i) b[3 + p.catch_keys[i] / 7] |= (uint8_t)(1u << (p.catch_keys[i] % 7));
  for (int e = 0; e < p.encoders; ++e) {   // every encoder, with its push
    const int k = 0x70 + e;
    b[e / 7] |= (uint8_t)(1u << (e % 7));
    b[3 + k / 7] |= (uint8_t)(1u << (k % 7));
  }
}

}  // namespace screen
}  // namespace core
