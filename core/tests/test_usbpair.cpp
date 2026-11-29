// core/tests/test_usbpair.cpp - core/device/usbpair.h: the Sidecar device's shape with two boxes (S8c). Canonical order
// for both attach orders and same-type pairs, the keep-last-pair rule through a sequence of attaches and detaches, the
// per-pair serial and function names, and the pair file's line both ways.
#include <cstdio>
#include <cstring>

#include "check.h"
#include "device/usbpair.h"

using namespace core::usbpair;

static const Box R1 = {kRytm, 0x3fa2c001}, R2 = {kRytm, 0x00113f2a}, A1 = {kA4, 0x9f003fa2}, D1 = {kDigitakt, 0xc0ffee01};

static Decision run(const Pair& remembered, std::initializer_list<Box> boxes) {
  Box b[2];
  int n = 0;
  for (const Box& x : boxes) b[n++] = x;
  return decide(remembered, b, n);
}

int main() {
  // canonical order: type, then UID, whatever the attach order
  {
    const Box all[] = {R1, R2, A1, D1};
    for (const Box& x : all)
      for (const Box& y : all) {
        if (same(x, y)) continue;
        Pair p = make(x, y), q = make(y, x);
        CHECK(p.set && same(p, q) && before(p.box[0], p.box[1]));
      }
    CHECK(same(make(A1, R1).box[0], R1) && same(make(D1, A1).box[0], A1) && same(make(R1, R2).box[0], R2));
  }
  // the rule, step by step from a fresh card
  {
    Pair none;
    memset(&none, 0, sizeof none);
    Decision d = run(none, {});
    CHECK(d.shape == kNoBox && !d.save);
    d = run(none, {R1});
    CHECK(d.shape == kOneBox && same(d.one, R1) && !d.pair.set && !d.save);
    Decision e = run(d.pair, {R1, A1});   // the second box: the pair, saved
    CHECK(e.shape == kTwoBox && e.save && same(e.pair, make(R1, A1)) && changed(d, e));
    Decision f = run(e.pair, {A1, R1});   // the other order: the same device, nothing saved
    CHECK(f.shape == kTwoBox && !f.save && !changed(e, f));
    Decision g = run(f.pair, {A1});       // the Rytm away (an OS update): the two-box device stays
    CHECK(g.shape == kTwoBox && !g.save && same(g.pair, make(R1, A1)) && !changed(f, g));
    Decision h = run(g.pair, {});         // both away, and a boot with neither yet: still the pair
    CHECK(h.shape == kTwoBox && !h.save && !changed(g, h));
    Decision i = run(h.pair, {A1, D1});   // a different box takes the Rytm's place: the new pair, saved
    CHECK(i.shape == kTwoBox && i.save && same(i.pair, make(A1, D1)) && changed(h, i));
    Decision j = run(i.pair, {R2});       // neither of the pair, one box: its one-box device, the pair forgotten
    CHECK(j.shape == kOneBox && same(j.one, R2) && !j.pair.set && j.save && changed(i, j));
    Decision k = run(j.pair, {R2, R1});   // two Rytms
    CHECK(k.shape == kTwoBox && k.save && same(k.pair.box[0], R2) && same(k.pair.box[1], R1));
    Decision l = run(k.pair, {R1, R1});   // one box seen twice is one box
    CHECK(l.shape == kTwoBox && !l.save);
  }
  // identity and names
  {
    char s[32];
    CHECK(serial(s, sizeof s, "PI4", make(A1, R1)) == 15 && !strcmp(s, "PI4-RC001-A3FA2"));
    CHECK(serial(s, sizeof s, "PI5", make(R1, R2)) == 15 && !strcmp(s, "PI5-R3F2A-RC001"));
    CHECK(serial(s, 15, "PI4", make(A1, R1)) == 0);
    Pair none;
    memset(&none, 0, sizeof none);
    CHECK(serial(s, sizeof s, "PI4", none) == 0);
    char n[48];
    CHECK(label(n, sizeof n, make(R1, A1), 0) > 0 && !strcmp(n, "Analog Rytm MKII (Sidecar)"));
    CHECK(label(n, sizeof n, make(R1, A1), 1) > 0 && !strcmp(n, "Analog Four MKII (Sidecar)"));
    CHECK(label(n, sizeof n, make(R1, R2), 0) > 0 && !strcmp(n, "Analog Rytm MKII 3F2A (Sidecar)"));
    CHECK(label(n, sizeof n, make(R1, R2), 1) > 0 && !strcmp(n, "Analog Rytm MKII C001 (Sidecar)"));
    CHECK(label(n, sizeof n, make(D1, A1), 1) > 0 && !strcmp(n, "Digitakt (Sidecar)"));
    CHECK(label(n, 20, make(R1, A1), 0) == 0);
  }
  // the file's line
  {
    char line[32];
    Pair p;
    CHECK(format(line, sizeof line, make(A1, R1)) == 22 && !strcmp(line, "R 3fa2c001 A 9f003fa2\n"));
    CHECK(parse(line, (int)strlen(line), &p) && same(p, make(R1, A1)));
    CHECK(parse("R 3FA2C001 A 9F003FA2\r\n", 23, &p) && same(p, make(R1, A1)));
    CHECK(!parse("A 9f003fa2 R 3fa2c001", 21, &p));    // not canonical
    CHECK(!parse("R 3fa2c001 R 3fa2c001", 21, &p));    // one box twice
    CHECK(!parse("R 3fa2c00g A 9f003fa2", 21, &p));
    CHECK(!parse("Q 3fa2c001 A 9f003fa2", 21, &p));
    CHECK(!parse("R 3fa2c001  A 9f003fa2", 22, &p));
    CHECK(!parse("", 0, &p));
    const Box all[] = {R1, R2, A1, D1};
    for (const Box& x : all)
      for (const Box& y : all) {
        if (same(x, y)) continue;
        CHECK(format(line, sizeof line, make(x, y)) == 22 && parse(line, 22, &p) && same(p, make(x, y)));
      }
  }
  printf("test_usbpair: OK\n");
  return 0;
}
