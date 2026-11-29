// core/pistatus/pistatus.cpp - see pistatus.h.
#include "pistatus/pistatus.h"

#include <string.h>

#include "clock/clock.h"
#include "device/device.h"
#include "hooks.h"
#include "kv/link.h"
#include "locks/locks.h"
#include "proc/proc.h"
#include "route/route.h"

namespace core {
namespace pistatus {
namespace {
Provider g_prov[3];
Stats g_st;
int gi(Group g) { return g == kThis ? 0 : g == kOther ? 1 : 2; }

void this_box(Tlv& t) {
  const int box = device::cur().index;   // the asking box's project, records and lock sets (S8a), route and processor slots (S8d)
  uint32_t id = 0;
  const char* nm = kv::link::project_name(box, &id);
  if (nm[0]) t.text(kProject, nm);
  if (id) t.num(kProjectId, id);
  int rec = kv::link::store_stats(box).records;
  if (rec >= 0) t.num(kRecords, (uint32_t)rec);
  t.num(kLockSets, (uint32_t)locks::stats(box).sets);
  int open = route::stats(box).open;
  t.num(kRoutePoints, (uint32_t)(open > 0 ? open : 0));
  int slots = 0;
  for (int i = 0; i < proc::kSlots; ++i) slots += proc::slot(box, i) != nullptr;
  t.num(kProcSlots, (uint32_t)slots);
  const clock::Clock& ck = clock::slot(box);   // its own step clock (S8a)
  double bpm = ck.bpm();
  if (bpm > 0 || ck.pattern() >= 0) {
    uint32_t b10 = bpm > 0 ? (uint32_t)(bpm * 10 + 0.5) : 0;
    if (b10 > 16383) b10 = 16383;
    int p = ck.pattern();
    uint8_t c[4] = {(uint8_t)(ck.transport() == clock::kPlay), (uint8_t)(b10 >> 7), (uint8_t)(b10 & 0x7F),
                    (uint8_t)(p >= 0 ? p : 0x7F)};
    t.bytes(kClock, c, 4);
  }
}
}  // namespace

void Tlv::num(uint8_t tag, uint32_t v) {
  uint8_t g[5];
  int k = 1;
  while (k < 5 && (v >> (7 * k))) ++k;
  for (int i = 0; i < k; ++i) g[i] = (uint8_t)((v >> (7 * (k - 1 - i))) & 0x7F);
  bytes(tag, g, k);
}
void Tlv::text(uint8_t tag, const char* s) {
  uint8_t d[32];
  int k = 0;
  for (; s && *s && k < 32; ++s) d[k++] = (uint8_t)(*s >= 0x20 && *s < 0x7F ? *s : '?');
  bytes(tag, d, k);
}
void Tlv::bytes(uint8_t tag, const uint8_t* d, int len) {
  if (len < 0 || len > 0x7F || n + 2 + len > cap) { ++dropped; return; }
  b[n++] = tag & 0x7F;
  b[n++] = (uint8_t)len;
  for (int i = 0; i < len; ++i) b[n++] = d[i] & 0x7F;
}

void set_provider(Group g, Provider p) { g_prov[gi(g)] = p; }

int build(uint8_t groups, uint8_t* out, int cap) {
  Tlv t{out, 0, cap, 0};
  if (groups & kThis) {
    if (g_prov[0]) g_prov[0](t);   // slot, link, type and UID first: a page reads the head of the reply
    this_box(t);
  }
  if ((groups & kOther) && g_prov[1]) g_prov[1](t);
  if ((groups & kPi) && g_prov[2]) g_prov[2](t);
  g_st.dropped += (uint32_t)t.dropped;
  return t.n;
}

bool ask(const uint8_t* m, int n) {
  if (n != 10 || m[4] != 0x51 || m[5] != 1 || m[6] != kOpAsk || m[9] != 0xF7) { ++g_st.bad; return false; }
  ++g_st.asks;
  uint8_t seq = m[7], tlv[kMax];
  int len = build(m[8], tlv, kMax);
  // the parts: entries whole, at most kPart bytes each
  int starts[kMax / 2 + 2], np = 0, cur = 0, i = 0;
  starts[np++] = 0;
  while (i + 1 < len) {
    int e = 2 + tlv[i + 1];
    if (i > cur && i + e - cur > kPart) starts[np++] = cur = i;
    i += e;
  }
  starts[np] = len;
  for (int k = 0; k < np; ++k) {
    uint8_t msg[8 + 3 + kPart + 2];
    int o = 0;
    msg[o++] = 0xF0, msg[o++] = 0x7D, msg[o++] = 0x52, msg[o++] = 0x54, msg[o++] = 0x51, msg[o++] = 1;
    msg[o++] = kOpReply, msg[o++] = seq & 0x7F, msg[o++] = (uint8_t)k, msg[o++] = (uint8_t)np;
    for (int j = starts[k]; j < starts[k + 1]; ++j) msg[o++] = tlv[j];
    msg[o++] = 0xF7;
    to_rytm(msg, o);
    ++g_st.parts;
  }
  return true;
}

bool attach() { return kv::link::on_ops(kOpAsk, kOpAsk, ask); }
Stats stats() { return g_st; }
void reset() {
  g_st = Stats{};
  for (Provider& p : g_prov) p = nullptr;
}
}  // namespace pistatus
}  // namespace core
