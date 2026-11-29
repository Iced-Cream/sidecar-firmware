// pi/engine/uac2_fn.h - one audio function of the Sidecar device on USB-C, for any box type (port step S8c part 2; design
// Projects/Sidecar/notes/design-s8c-two-box-usbc-device-2026-11-28.md section 3). Portable, header only (tests/test_uac2_fn.cpp).
//
// The two-box device carries a function a box (sidecar_desc.h build_funcs). Box 1 of a pair with a Rytm first keeps the gadget's
// own Rytm path (sidecar_gadget.cpp: the 12 / 12 layout, uac2test, the self-test stand-in, unchanged bytes); every other
// function of the two-box device runs here: box 2 always, box 1 when the pair has no Rytm (A4 + Digitakt, two A4s, ...).
//
// Own clock, nothing resampled: the IN packets (11/12/13 frames toward kInTarget in the IN ring) and the feedback (the box's
// frames over 65536 microframes, plus a correction toward kOutTarget in the OUT ring) come from this function's box only,
// its Overbridge IN blocks (FromBlock, the xHCI IRQ). Without them for 20 ms (the box away: Q1, keep the last pair) the
// function runs on the generic timer with silence, as the gadget does with no Rytm, and its OUT ring drains at the timer's
// rate; the box back, its frames win again.
//
// Channels: a box's stream hands every consumer the Rytm's 12-channel block layout (ob_usb.cpp WidenIn: an A4's MAIN and
// tracks on 0-5, its two inputs on 10-11). The function's own channels (sidecar_desc.h channels ()) are picked from it by
// in[]; its OUT channels go to the box's OUT block channel out[] (the A4's 6 on 0-5, the Digitakt's 2 on 0-1).
//
// Threads: the gadget IRQ (FillIn, InSent, TakeOut, Feedback, the alts) and the xHCI IRQ (FromBlock, ToBox) both run on core
// 0 and never nest; task-level callers mask IRQs.
#pragma once
#include <stdint.h>
#include <string.h>

namespace uac2fn {

constexpr unsigned kRing = 512, kNominal = 12, kInTarget = 40, kOutTarget = 48, kMaxCh = 12, kStereoCh = 2;

// a box type's channels (core/device/usbpair.h types: 1 Rytm, 2 A4, 3 Digitakt) against the 12-channel block
struct Map {
  uint8_t nIn, nOut;
  uint8_t in[kMaxCh];    // function IN channel c <- block channel in[c]
  uint8_t out[kMaxCh];   // function OUT channel c -> box OUT channel out[c]
};
inline Map map_for(uint8_t type) {
  Map m;
  memset(&m, 0, sizeof m);
  for (unsigned c = 0; c < kMaxCh; ++c) m.in[c] = m.out[c] = (uint8_t)c;
  switch (type) {
    case 1: m.nIn = 12, m.nOut = 12; break;   // Rytm: as the block
    case 2: {                                 // A4: MAIN L R, T1-T4, INPUT L R (block 10, 11); OUT MAIN L R, T1-T4
      static const uint8_t In[8] = {0, 1, 2, 3, 4, 5, 10, 11};
      memcpy(m.in, In, sizeof In);
      m.nIn = 8, m.nOut = 6;
    } break;
    case 3: m.nIn = 12, m.nOut = 2; break;    // Digitakt: its 12 as they come (INPUT on 10, 11); OUT MAIN L R
    default: break;                           // unknown: no channels (the function is never built)
  }
  return m;
}

// the gadget's clock for one call: the generic timer's counter, its rate, and device frames since the gadget's start (16.16)
struct Clock {
  uint64_t now, hz, timer_q16;
};

class Fn {
 public:
  struct Stats {
    unsigned out_pkts, out_frames, out_bad, out_over, out_under;
    unsigned in_pkts, in_frames, in_under, in_over, in_hist[3];
    unsigned ring_min, ring_max, in_min, in_max, fb_sent, fb, blocks;
  };

  void Setup(uint8_t type) {
    map_ = map_for(type);
    Reset();
  }
  // a new stream state (the device built again: a replug), the box's frames forgotten
  void Reset() {
    in_head_ = in_tail_ = out_head_ = out_tail_ = 0;
    src_frames_ = src_tick_ = 0;
    have_src_ = in_primed_ = in_running_ = false;
    in_pos_ = 0;
    out_priming_ = true;
    level_q8_ = 0;
    sink_pos_ = last_consume_ = 0;
    win_started_ = win_src_ = false;
    win_uframes_ = last_frame_ = fb_base_ = 0;
    win_q16_ = 0;
    out_alt_ = in_alt_ = 0;
    memset(&st_, 0, sizeof st_);
    st_.ring_min = st_.in_min = ~0u;
  }
  const Map& map() const { return map_; }
  unsigned InChannels() const { return map_.nIn; }
  unsigned OutChannels() const { return map_.nOut; }
  unsigned MaxOutBytes() const { return (kNominal + 1) * map_.nOut * 3; }
  uint8_t OutAlt() const { return out_alt_; }
  uint8_t InAlt() const { return in_alt_; }
  void SetMac(bool on) { mac_ = on; }
  const Stats& stats() const { return st_; }
  bool Source(const Clock& k) const { return have_src_ && k.now - src_tick_ < k.hz / 50; }   // the box within 20 ms

  // SET_INTERFACE on the function's OUT / IN streaming interface
  void SetOutAlt(uint8_t alt) {
    out_alt_ = alt;
    out_head_ = out_tail_ = 0;
    out_priming_ = true;
    level_q8_ = 0;
    win_started_ = false;
  }
  void SetInAlt(uint8_t alt, const Clock& k) {
    in_alt_ = alt;
    if (!alt) return;
    while (in_head_ - in_tail_ > kInTarget) ++in_tail_;   // a short delay, not the backlog
    in_primed_ = in_running_ = false;
    in_pos_ = (k.timer_q16 >> 16) - kNominal;
  }

  // the box's side (xHCI IRQ): n frames of the 12-channel block, 32-bit samples (ob::block_sample)
  void FromBlock(const int32_t* wide, unsigned n, const Clock& k) {
    for (unsigned f = 0; f < n; ++f, wide += kMaxCh) {
      if (in_head_ - in_tail_ >= kRing) {
        if (in_alt_ && in_running_) ++st_.in_over;
        ++in_tail_;
      }
      int32_t* d = in_[in_head_ % kRing];
      for (unsigned c = 0; c < map_.nIn; ++c) d[c] = wide[map_.in[c]] >> 8;   // 24-bit
      ++in_head_;
    }
    src_frames_ += n;
    src_tick_ = k.now;
    have_src_ = true;
    ++st_.blocks;
  }
  // the box's OUT fill (xHCI IRQ): the computer's frames added (saturating) to F's channels out[]
  void ToBox(int32_t (*F)[kMaxCh], unsigned n, const Clock& k) {
    for (unsigned f = 0; f < n; ++f) {
      if (!out_alt_) continue;
      unsigned level = out_head_ - out_tail_;
      if (out_priming_) {
        if (level < kOutTarget) continue;
        out_priming_ = false;
      }
      if (level == 0) {
        ++st_.out_under;
        out_priming_ = true;
        continue;
      }
      const int32_t* mac = out_[out_tail_++ % kRing];
      if (!mac_) continue;
      for (unsigned c = 0; c < map_.nOut; ++c) {
        int64_t v = (int64_t)F[f][map_.out[c]] + ((int64_t)mac[c] << 8);
        F[f][map_.out[c]] = v > 0x7FFFFFFF ? 0x7FFFFFFF : v < -0x7FFFFFFFLL - 1 ? (int32_t)0x80000000 : (int32_t)v;
      }
    }
    last_consume_ = k.now;
  }

  // the computer's side (gadget IRQ)
  void TakeOut(const uint8_t* p, unsigned len) {
    ++st_.out_pkts;
    const unsigned fb = map_.nOut * 3;
    if (!fb) return;
    if (len % fb) ++st_.out_bad;
    unsigned n = len / fb;
    st_.out_frames += n;
    for (unsigned f = 0; f < n; ++f, p += fb) {
      if (out_head_ - out_tail_ >= kRing) {
        ++st_.out_over;
        continue;
      }
      int32_t* d = out_[out_head_ % kRing];
      for (unsigned c = 0; c < map_.nOut; ++c)
        d[c] = (int32_t)(((uint32_t)p[3 * c] << 8) | ((uint32_t)p[3 * c + 1] << 16) | ((uint32_t)p[3 * c + 2] << 24)) >> 8;
      ++out_head_;
    }
  }
  // the first IN packet the computer read: the ring trimmed to its target once (sidecar_gadget.cpp InSent)
  void InSent() {
    ++st_.in_pkts;
    if (in_running_) return;
    in_running_ = true;
    while (in_head_ - in_tail_ > kInTarget) ++in_tail_;
  }
  // the next IN packet into p; its length in bytes
  unsigned FillIn(uint8_t* p, const Clock& k) {
    const bool src = Source(k);
    unsigned n = kNominal;
    if (src) {
      unsigned level = in_head_ - in_tail_;
      if (level < st_.in_min) st_.in_min = level;
      if (level > st_.in_max) st_.in_max = level;
      if (!in_primed_ && level >= kInTarget) in_primed_ = true;
      if (level > kInTarget + 7) n = kNominal + 1;
      else if (level < kInTarget - 7) n = kNominal - 1;
      in_pos_ = (k.timer_q16 >> 16) - kNominal;   // ready for a fall-back to the timer
    } else {
      uint64_t due = k.timer_q16 >> 16;
      int64_t d = (int64_t)(due - in_pos_);
      if (d > (int64_t)(8 * kNominal) || d < -(int64_t)(8 * kNominal)) in_pos_ = due - kNominal, d = kNominal;
      n = d < (int64_t)kNominal - 1 ? kNominal - 1 : d > (int64_t)kNominal + 1 ? kNominal + 1 : (unsigned)d;
      in_pos_ += n;
    }
    ++st_.in_hist[n - (kNominal - 1)];
    st_.in_frames += n;
    const unsigned nch = in_alt_ == 2 ? kStereoCh : map_.nIn;   // alt 2 (uac2lr): MAIN L/R only
    for (unsigned f = 0; f < n; ++f) {
      const int32_t* fr = nullptr;
      if (src && in_primed_) {
        if (in_head_ != in_tail_) fr = in_[in_tail_++ % kRing];
        else ++st_.in_under, in_primed_ = false;
      }
      for (unsigned c = 0; c < nch; ++c) {
        int32_t v = fr ? fr[c] : 0;
        *p++ = (uint8_t)v, *p++ = (uint8_t)(v >> 8), *p++ = (uint8_t)(v >> 16);
      }
    }
    return n * nch * 3;
  }
  // every feedback packet: the box's frames (else the timer's) against the host's microframes nFrame (14 bits), and the
  // OUT ring's level; 16.16 frames a packet (bInterval 2)
  unsigned Feedback(unsigned frame_no, const Clock& k) {
    const bool src = Source(k);
    const uint64_t q = src ? src_frames_ << 16 : k.timer_q16;
    const unsigned window = src ? 65536 : 8192;
    if (!win_started_ || win_src_ != src) {
      win_started_ = true;
      win_src_ = src;
      win_q16_ = q;
      win_uframes_ = 0;
      if (!fb_base_) fb_base_ = 6u << 16;   // 6 frames a microframe (48 kHz) until a window closes
    } else {
      win_uframes_ += (frame_no - last_frame_) & 0x3FFF;
      if (win_uframes_ >= window) {
        fb_base_ = (unsigned)((q - win_q16_) / win_uframes_);
        win_q16_ = q;
        win_uframes_ = 0;
      }
    }
    last_frame_ = frame_no;

    const uint64_t due = k.timer_q16 >> 16;
    const bool consumer = k.now - last_consume_ < k.hz / 50;   // the box takes OUT
    if (!consumer) {   // nobody plays it: the ring drains at the timer's rate
      int64_t d = (int64_t)(due - sink_pos_);
      if (d < 0 || d > 4096) d = 0;
      for (int64_t i = 0; i < d; ++i) {
        unsigned level = out_head_ - out_tail_;
        if (out_priming_ && level >= kOutTarget) out_priming_ = false;
        if (out_priming_) break;
        if (level == 0) {
          out_priming_ = true;
          break;
        }
        ++out_tail_;
      }
    }
    sink_pos_ = due;

    const unsigned level = out_head_ - out_tail_;
    if (level < st_.ring_min) st_.ring_min = level;
    if (level > st_.ring_max) st_.ring_max = level;
    level_q8_ += ((int32_t)(level << 8) - level_q8_) >> 3;
    int32_t corr = 0;
    if (!out_priming_) {
      corr = (int32_t)(((int64_t)((int32_t)kOutTarget * 256 - level_q8_) * 65536) / (8000 * 256));
      const int32_t lim = (int32_t)(fb_base_ / 200);
      if (corr > lim) corr = lim;
      if (corr < -lim) corr = -lim;
    }
    const unsigned v = (unsigned)((int32_t)fb_base_ + corr) << 1;
    st_.fb = v;
    ++st_.fb_sent;
    return v;
  }
  unsigned InLevel() const { return in_head_ - in_tail_; }
  unsigned OutLevel() const { return out_head_ - out_tail_; }

 private:
  Map map_ = {};
  bool mac_ = true;
  int32_t in_[kRing][kMaxCh];
  int32_t out_[kRing][kMaxCh];
  unsigned in_head_, in_tail_, out_head_, out_tail_;
  uint64_t src_frames_, src_tick_;
  bool have_src_, in_primed_, in_running_;
  uint64_t in_pos_;
  bool out_priming_;
  int32_t level_q8_;
  uint64_t sink_pos_, last_consume_;
  bool win_started_, win_src_;
  unsigned win_uframes_, last_frame_, fb_base_;
  uint64_t win_q16_;
  uint8_t out_alt_, in_alt_;
  Stats st_;
};

}  // namespace uac2fn
