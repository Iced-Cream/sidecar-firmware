#!/bin/bash
# tools/run_portable_tests.sh - the tests that need no hardware, no firmware and no cross toolchain; the CI's "test"
# check runs exactly this (Linux and macOS):
#   - core: the generic engine core (make -C core test);
#   - pi/engine/tests: the Pi engine's portable parts (ASan/UBSan; the FatFs ones only where a Circle checkout is);
#   - pi/engine/tests/*.test.mjs: the web page's logic (Node 20 or newer).
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd)
CXX=${CXX:-c++}

make -C "$R/core" CXX="$CXX" test

# The FatFs tests copy Circle's addon/fatfs (pi/circle/build.sh's checkout); without it they are named as skipped.
PT=$R/pi/engine/tests
skip=(test_ws)   # the /ws API's voice topics are not on the generic line (pi/engine/tests/Makefile NOT_HERE)
case $(uname -m) in arm64|aarch64) ;; *) skip+=(test_gadget_ep0);; esac   # Circle's DWC2 sources read cntpct_el0 inline
[ -f "$R/pi/circle/build/circle/addon/fatfs/ff.c" ] || skip+=(test_stor_fatfs test_stor_fatfs_exfat test_stor_fatfs_lfn3)
[ -f "$R/pi/circle/build/circle/lib/usb/gadget/dwusbgadgetendpoint.cpp" ] || skip+=(test_gadget_ep0)   # patches a copy of Circle's gadget sources
[ -f "$R/pi/circle/build/circle/lib/usb/usbmidihost.cpp" ] || skip+=(test_midi_rxqueue)   # patches a copy of Circle's usbmidihost.cpp
tests=()
for f in "$PT"/test_*.cpp test_stor_fatfs_exfat test_stor_fatfs_lfn3; do
  t=$(basename "$f" .cpp)
  [[ " ${skip[*]} " == *" $t "* ]] || tests+=("build/$t")
done
[ ${#skip[@]} -eq 0 ] || echo "pi/engine/tests: skipped here: ${skip[*]}"
make -C "$PT" CXX="$CXX" TESTS="${tests[*]}"

(cd "$R" && node --test pi/engine/tests/*.test.mjs)
echo "ALL PORTABLE TESTS PASS"
