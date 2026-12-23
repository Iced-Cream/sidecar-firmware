# pi/engine/tests/Makefile - the Pi engine's portable parts on the host: make -C pi/engine/tests (shim/: the few
# Circle headers the gadget and HID tests need). Also the build's version stamp (tools/tests/test_gen_version.sh) and the Rytm MIDI
# bridge's relay (tools/tests/test_rytm_bridge.py).
$(shell ../../../tools/gen_version.sh)
CXX ?= c++
CXXFLAGS := -std=c++17 -O2 -g -Wall -Wextra -I.. -I../../../core -Ishim -fsanitize=address,undefined -fno-sanitize-recover=all
SRC := ../midi_in.cpp ../emu_proto.cpp
# test_gadget_ep0: Circle's DWC2 sources read cntpct_el0 inline once (the iso late stamp); on another host than arm64 that
# read becomes 0 in the test's copy (build/dwc), so it runs there too. It needs CIRCLE_BUILD (a clean Circle tree).
HOST_ARM := $(filter arm64 aarch64,$(shell uname -m))
NOT_HERE := $(if $(CIRCLE_BUILD),,test_gadget_ep0.cpp test_midi_rxqueue.cpp)
TESTS := $(patsubst %.cpp,build/%,$(filter-out $(NOT_HERE),$(wildcard test_*.cpp))) build/test_stor_fatfs_exfat build/test_stor_fatfs_lfn3
CORE := ../../../core
.PHONY: all clean fatfs-mac
all: $(TESTS)
	@set -e; for t in $(TESTS); do ./$$t; done; ../../../tools/tests/test_gen_version.sh; python3 ../../../tools/tests/test_rytm_bridge.py -q; python3 test_sdboot.py -q; python3 test_bootimg.py -q; echo "ALL PI PORTABLE TESTS PASS"
build/%: %.cpp $(SRC) $(wildcard ../*.h) $(wildcard shim/circle/*.h) check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $< $(SRC)
# usb=mirror with two boxes: which one USB-C shows, which one the Teensy relay shows (mirror_assign.h, docs/usb-mirror.md)
build/test_mirror_assign: test_mirror_assign.cpp ../mirror_assign.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# usb=mirror's audio for a second port (mirror_stream.h, docs/teensy-mirror.md)
# a box's OUT starved by the host controller, named in the log (periodic_starve.h, diagnosis-periodic-starvation.md)
build/test_periodic_starve: test_periodic_starve.cpp ../periodic_starve.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# usb=mirror: a box shown only once its audio runs both ways; a starved stream restarted (attach_gate.h)
build/test_attach_gate: test_attach_gate.cpp ../attach_gate.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
build/test_slip_detect: test_slip_detect.cpp ../slip_detect.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
build/test_mirror_stream: test_mirror_stream.cpp ../mirror_stream.h ../mirror_desc.h ../ob_block.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# usb=mirror through a Teensy: the link's channel map and control slot (relay_proto.h, docs/teensy-mirror.md)
build/test_relay_proto: test_relay_proto.cpp ../relay_proto.h ../mirror_desc.h ../ob_block.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# the Teensy relay's own code leaving its computer when the Pi goes silent (teensy/mirror_relay/relay.cpp on shim_teensy/)
RELAY := ../../../teensy/mirror_relay
build/test_relay_link: test_relay_link.cpp $(RELAY)/relay.cpp $(RELAY)/ci_dev.h $(RELAY)/relay.h ../relay_proto.h ../mirror_desc.h $(wildcard shim_teensy/*.h) check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -Wno-unused-function -Wno-missing-field-initializers -Ishim_teensy -o $@ $<
# the Teensy relay's program for its bootloader (teensy_hex.h, docs/teensy-flash.md)
build/test_teensy_hex: test_teensy_hex.cpp ../teensy_hex.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# the write itself (teensy_flash.cpp) on a fake Circle (shim_tf/), copied so its quoted includes find the shim first
build/test_teensy_flash: test_teensy_flash.cpp ../teensy_flash.cpp ../teensy_flash.h ../teensy_hex.h ../fsweb.h $(wildcard shim_tf/*.h) $(wildcard shim_tf/circle/*.h) $(wildcard shim_tf/circle/*/*.h) $(CORE)/lib/sha256.cpp check.h
	@mkdir -p build/tf_src
	cp ../teensy_flash.cpp build/tf_src/
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all -Ishim_tf -I.. -I$(CORE) -DTEENSY_FLASH_TEST -o $@ test_teensy_flash.cpp build/tf_src/teensy_flash.cpp $(CORE)/lib/sha256.cpp
# usb=mirror's descriptor and per-block helpers (mirror_desc.h) with the Overbridge block layout (ob_block.h)
build/test_mirror_desc: test_mirror_desc.cpp ../mirror_desc.h ../ob_block.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# the real ob_usb.cpp on a fake Circle (shim_ob/); copied, so its quoted includes find the shim's neighbours before the real ones
build/test_ob_usb: test_ob_usb.cpp ../ob_usb.cpp ../ob_usb.h ../ep_halt.h ../ob_follow.cpp ../ob_follow.h ../a4_in.cpp ../a4_in.h ../drift_src.h ../ob_block.h $(CORE)/device/digitakt.cpp $(CORE)/device/a4.cpp $(CORE)/device/a4.h $(CORE)/device/device.h $(CORE)/device/audio.h $(wildcard shim_ob/*.h) $(wildcard shim_ob/circle/*.h) $(wildcard shim_ob/circle/usb/*.h) check.h
	@mkdir -p build/ob_src
	cp ../ob_usb.cpp ../ob_usb.h ../ob_follow.cpp ../ob_follow.h build/ob_src/
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all -Ibuild/ob_src -Ishim_ob -I.. -I../../../core -o $@ test_ob_usb.cpp build/ob_src/ob_usb.cpp build/ob_src/ob_follow.cpp ../a4_in.cpp $(CORE)/device/digitakt.cpp $(CORE)/device/a4.cpp -DOB_USB_TEST
# usb=mirror's box side: the same, built with CIRCLE_GADGET_MIRROR and RASPPI=4 (the xHC's Reset Endpoint), against the
# recording gadget of shim_ob/sidecar_gadget.h
build/test_ob_mirror: test_ob_mirror.cpp ../mirror_desc.h ../ob_usb.cpp ../ob_usb.h ../ep_halt.h ../ob_follow.cpp ../ob_follow.h ../a4_in.cpp ../a4_in.h ../drift_src.h ../ob_block.h $(CORE)/device/digitakt.cpp $(CORE)/device/a4.cpp $(CORE)/device/a4.h $(CORE)/device/device.h $(CORE)/device/audio.h $(wildcard shim_ob/*.h) $(wildcard shim_ob/circle/*.h) $(wildcard shim_ob/circle/usb/*.h) check.h
	@mkdir -p build/ob_mirror_src
	cp ../ob_usb.cpp ../ob_usb.h ../ob_follow.cpp ../ob_follow.h build/ob_mirror_src/
	$(CXX) -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all -Ibuild/ob_mirror_src -Ishim_ob -I.. -I../../../core -o $@ test_ob_mirror.cpp build/ob_mirror_src/ob_usb.cpp build/ob_mirror_src/ob_follow.cpp ../a4_in.cpp $(CORE)/device/digitakt.cpp $(CORE)/device/a4.cpp -DOB_USB_TEST -DCIRCLE_GADGET_MIRROR -DRASPPI=4
# usb=mirror's forwarded request and the box going away (mirror_ctl.h), as sidecar_gadget.cpp drives them
build/test_mirror_ctl: test_mirror_ctl.cpp ../mirror_ctl.h ../mirror_desc.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# the Overbridge block's layout and parser (ob_block.h)
build/test_ob_block: test_ob_block.cpp ../ob_block.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# the USB touch screen's descriptor parser and contact tracker (pi/circle/hid_digitizer.h, circle-touch.patch)
build/test_hid_digitizer: test_hid_digitizer.cpp ../../circle/hid_digitizer.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# when a halted HID report endpoint is escalated to a device re-enumeration (pi/circle/hid_reenum.h,
# circle-hid-reenum2.patch): the timeline measured on the real panel, replayed
build/test_hid_reenum: test_hid_reenum.cpp ../../circle/hid_reenum.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# the DWC2 gadget's bus suspend and resume (pi/circle/gadget_wake.h, circle-gadget-wake.patch)
build/test_gadget_wake: test_gadget_wake.cpp ../../circle/gadget_wake.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# a USB reset's TX FIFO flush at IRQ level (pi/circle/gadget_flush.h, circle-gadget-reset.patch)
build/test_gadget_flush: test_gadget_flush.cpp ../../circle/gadget_flush.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $<
# the web file browser (fsweb.cpp) on a temp folder
build/test_fsweb: test_fsweb.cpp ../fsweb.cpp ../fsweb.h $(CORE)/lib/sha256.cpp check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -DFSWEB_HOST -o $@ $< ../fsweb.cpp $(CORE)/lib/sha256.cpp
# the generic engine's Pi side: bridge.cpp and the audio return over the generic core (core/generic)
GENERIC_CORE := $(addprefix $(CORE)/,generic/generic.cpp screen/screen.cpp screen/panel.cpp pistatus/pistatus.cpp clock/clock.cpp proc/proc.cpp device/device.cpp device/sidecar_dir.cpp device/a4.cpp \
                device/digitakt.cpp store/store.cpp msamp/cardq.cpp hooks.cpp ui/canvas.cpp lib/sha256.cpp \
                host/platform_host.cpp browse/browse.cpp devmidi/devmidi.cpp) \
                $(wildcard $(CORE)/fmt/*.cpp) $(wildcard $(CORE)/kv/*.cpp) $(wildcard $(CORE)/locks/*.cpp) $(CORE)/route/route.cpp $(CORE)/dsp/dsp.cpp $(CORE)/noteroute/noteroute.cpp                 $(CORE)/bulk/bulk.cpp $(wildcard $(CORE)/bundle/*.cpp) $(CORE)/code/loader.cpp $(CORE)/code/code.cpp $(CORE)/webmods/webmods.cpp $(wildcard $(CORE)/pidisplay/*.cpp)
GENERIC_CORE += $(addprefix $(CORE)/,usbaout/usbaout.cpp msamp/sfz.cpp msamp/elmulti.cpp wavetable/tables.cpp samples/samples.cpp)   # S8b, S8f
GENERIC_CORE += $(CORE)/recstream/recstream.cpp   # S8g
build/test_generic_pi: test_generic_pi.cpp ../bridge.cpp ../audio_return.cpp ../audio_return.h ../bridge.h $(GENERIC_CORE) check.h
	@mkdir -p build
	$(CXX) -std=c++17 -O1 -g -Wall -Wextra -Wno-unused-parameter -DCORE_UI_TOOLS=1 -I$(CORE)/host -I$(CORE) -I.. \
	  -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $< ../bridge.cpp ../audio_return.cpp $(GENERIC_CORE)
# the voice graphs' Pi wiring through bridge.cpp (S8f): the pools, each box's realtime, USB-A out
build/test_voice_pi: test_voice_pi.cpp ../bridge.cpp ../audio_return.cpp ../audio_return.h ../bridge.h $(GENERIC_CORE) check.h
	@mkdir -p build
	$(CXX) -std=c++17 -O1 -g -Wall -Wextra -Wno-unused-parameter -DCORE_UI_TOOLS=1 -I$(CORE)/host -I$(CORE) -I.. \
	  -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $< ../bridge.cpp ../audio_return.cpp $(GENERIC_CORE)
# the Pi display through bridge.cpp (S8k): the panel and touch source taken over, touches, the pairing popup, the address
build/test_pidisplay_pi: test_pidisplay_pi.cpp ../bridge.cpp ../audio_return.cpp ../audio_return.h ../bridge.h $(GENERIC_CORE) check.h
	@mkdir -p build
	$(CXX) -std=c++17 -O1 -g -Wall -Wextra -Wno-unused-parameter -DCORE_UI_TOOLS=1 -I$(CORE)/host -I$(CORE) -I.. 	  -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $< ../bridge.cpp ../audio_return.cpp $(GENERIC_CORE)
# an A4's mod over link=tcp: the emulator's stream (emu_proto) through MidiIn into the generic core, the answers as 'M'
build/test_a4_tcp: test_a4_tcp.cpp ../emu_proto.cpp ../emu_proto.h ../midi_in.cpp ../midi_in.h $(GENERIC_CORE) check.h
	@mkdir -p build
	$(CXX) -std=c++17 -O1 -g -Wall -Wextra -Wno-unused-parameter -DCORE_UI_TOOLS=1 -I$(CORE)/host -I$(CORE) -I.. 	  -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $< ../emu_proto.cpp ../midi_in.cpp $(GENERIC_CORE)
# the power supply's state (power_state.cpp): get_throttled and the Pi 5's max_current to the warning and /status
build/test_power_state: test_power_state.cpp ../power_state.cpp ../power_state.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $< ../power_state.cpp
# the Wi-Fi settings (wifi_conf.cpp) on a temp folder
build/test_wifi_conf: test_wifi_conf.cpp ../wifi_conf.cpp ../wifi_conf.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $< ../wifi_conf.cpp
# the Rytm MIDI bridge (midibridge.h, usbmidi_merge.h: header only), with the core's SHA-256 (its HMAC)
build/test_midibridge: test_midibridge.cpp ../midibridge.h ../usbmidi_merge.h ../usbmidi_pack.h $(CORE)/lib/sha256.cpp check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $< $(CORE)/lib/sha256.cpp
# the pairing code (paircode.cpp) on a temp folder, with the core's SHA-256
build/test_paircode: test_paircode.cpp ../paircode.cpp ../paircode.h ../wifi_conf.cpp ../wifi_conf.h $(CORE)/lib/sha256.cpp check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $< ../paircode.cpp ../wifi_conf.cpp $(CORE)/lib/sha256.cpp
# the storage layer (docs/STORAGE.md): the volumes' state machine and rules, the bench on a simulated drive and a temp folder
build/test_stor_vol: test_stor_vol.cpp ../stor_vol.cpp ../stor_vol.h ../stor_out.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $< ../stor_vol.cpp
build/test_stor_bench: test_stor_bench.cpp ../stor_bench.cpp ../stor_bench.h ../stor_vol.cpp ../stor_vol.h ../stor_out.h check.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ $< ../stor_bench.cpp ../stor_vol.cpp
# FatFs on file images (test_stor_fatfs.cpp): Circle's addon/fatfs sources (CIRCLE_BUILD: pi/circle/build, or the main
# checkout's from a worktree), copied into build/fatfs-{fat,exfat} with the host's changes (no lock, f_mkfs, no clock,
# LFN on the stack); exfat: the STOR_EXFAT switch's two (pi/engine/build.sh: FF_FS_EXFAT 1, FF_LBA64 1).
# make fatfs-mac: the same against images macOS makes (hdiutil: MBR / GPT x FAT32 / exFAT), removed after
CIRCLE_BUILD ?= $(firstword $(wildcard ../../circle/build/circle) $(shell git -C ../../.. worktree list --porcelain 2>/dev/null | sed -n '1s/^worktree //p')/pi/circle/build/circle)
FATFS_SRC ?= $(if $(filter %/circle,$(CIRCLE_BUILD)),$(CIRCLE_BUILD),$(CIRCLE_BUILD)/circle)/addon/fatfs
FATFS_HOST := -e 's/^\#define FF_FS_REENTRANT.*/\#define FF_FS_REENTRANT 0/' -e 's/^\#define FF_USE_MKFS.*/\#define FF_USE_MKFS 1/' \
	      -e 's/^\#define FF_FS_NORTC.*/\#define FF_FS_NORTC 1/' -e 's/^\#define FF_USE_LFN.*/\#define FF_USE_LFN 1/'
STOR_EXFAT_SED := -e 's/^\#define FF_FS_EXFAT.*/\#define FF_FS_EXFAT 1/' -e 's/^\#define FF_LBA64.*/\#define FF_LBA64 1/'
build/fatfs-%/ff.h: $(FATFS_SRC)/ff.c $(FATFS_SRC)/ffconf.h
	@test -f $(FATFS_SRC)/ff.c || { echo "fatfs: no $(FATFS_SRC) (CIRCLE_BUILD=.../pi/circle/build)"; exit 1; }
	@mkdir -p $(dir $@)
	cp $(FATFS_SRC)/ff.c $(FATFS_SRC)/ff.h $(FATFS_SRC)/diskio.h $(FATFS_SRC)/ffunicode.c $(dir $@)
	sed $(FATFS_HOST) $(if $(filter exfat,$*),$(STOR_EXFAT_SED),) $(FATFS_SRC)/ffconf.h > $(dir $@)ffconf.h
FATFS_DEPS = test_stor_fatfs.cpp ../stor_vol.cpp ../stor_vol.h check.h
# the USB MIDI host's IN requests (test_midi_rxqueue.cpp, pi/circle/circle-midi-rxqueue.patch): Circle's usbmidihost.cpp with
# the engine's patch stack (pi/engine/build.sh's order), copied into build/umh and patched there; built for the xHCI
# (RASPPI 4: both buffers in flight, no pause after a zero-length packet) and the DWHCI (RASPPI 3: Circle's behaviour)
UMH_PATCHES := ../../circle/spike2/circle-xhci-urbqueue.patch $(addprefix ../../circle/,circle-midi-async.patch circle-xhci-dropurbs.patch \
	       circle-midi-reset.patch circle-midi-reset2.patch circle-usb-urb-free.patch circle-midi-async512.patch circle-midi-rxqueue.patch \
	       circle-midi-usbdevice.patch)
build/umh/.patched: $(UMH_PATCHES)
	@test -f $(DWC_ROOT)/lib/usb/usbmidihost.cpp || { echo "test_midi_rxqueue: no Circle at $(DWC_ROOT) (CIRCLE_BUILD=.../pi/circle/build)"; exit 1; }
	@rm -rf build/umh && mkdir -p build/umh/lib/usb
	@cp -R $(DWC_ROOT)/include build/umh/ && cp $(DWC_ROOT)/lib/usb/usbmidihost.cpp $(DWC_ROOT)/lib/usb/xhciendpoint.cpp $(DWC_ROOT)/lib/usb/usbmidi.cpp \
	  $(DWC_ROOT)/lib/usb/usbrequest.cpp build/umh/lib/usb/
	@# a patch already in the checkout (pi/circle/build.sh puts spike2's into pi/circle/build/circle) is not applied again
	@cd build/umh && for p in $(UMH_PATCHES); do patch -s -f -R -p1 --dry-run < ../../$$p >/dev/null 2>&1 || patch -s -p1 < ../../$$p || exit 1; done
	@touch $@
UMH_CXX = $(CXX) -std=c++17 -O1 -g -Wall -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all -fno-exceptions -fno-rtti \
	  -DAARCH=64 -Ibuild/umh/include -I.
build/test_midi_rxqueue: test_midi_rxqueue.cpp build/umh/.patched check.h
	$(UMH_CXX) -DRASPPI=4 -o $@ $< build/umh/lib/usb/usbmidihost.cpp
	$(UMH_CXX) -DRASPPI=3 -o $@_dwhci $< build/umh/lib/usb/usbmidihost.cpp
	./$@_dwhci
build/test_stor_fatfs: build/fatfs-fat/ff.h $(FATFS_DEPS)
	cc -O1 -g -w -c -o build/fatfs-fat/ff.o build/fatfs-fat/ff.c && cc -O1 -g -w -c -o build/fatfs-fat/ffunicode.o build/fatfs-fat/ffunicode.c
	$(CXX) $(CXXFLAGS) -Ibuild/fatfs-fat -o $@ test_stor_fatfs.cpp ../stor_vol.cpp build/fatfs-fat/ff.o build/fatfs-fat/ffunicode.o
# the Pi's FF_USE_LFN 3 (ff_memalloc: dir_clear's 32 KB zero-fill buffer) instead of the host's 1
build/fatfs-lfn3/ff.h: $(FATFS_SRC)/ff.c $(FATFS_SRC)/ffconf.h
	@mkdir -p $(dir $@)
	cp $(FATFS_SRC)/ff.c $(FATFS_SRC)/ff.h $(FATFS_SRC)/diskio.h $(FATFS_SRC)/ffunicode.c $(dir $@)
	sed $(FATFS_HOST) -e 's/^\#define FF_USE_LFN.*/\#define FF_USE_LFN 3/' $(FATFS_SRC)/ffconf.h > $(dir $@)ffconf.h
build/test_stor_fatfs_lfn3: build/fatfs-lfn3/ff.h $(FATFS_DEPS)
	cc -O1 -g -w -c -o build/fatfs-lfn3/ff.o build/fatfs-lfn3/ff.c && cc -O1 -g -w -c -o build/fatfs-lfn3/ffunicode.o build/fatfs-lfn3/ffunicode.c
	$(CXX) $(CXXFLAGS) -Ibuild/fatfs-lfn3 -o $@ test_stor_fatfs.cpp ../stor_vol.cpp build/fatfs-lfn3/ff.o build/fatfs-lfn3/ffunicode.o
build/test_stor_fatfs_exfat: build/fatfs-exfat/ff.h $(FATFS_DEPS)
	cc -O1 -g -w -c -o build/fatfs-exfat/ff.o build/fatfs-exfat/ff.c && cc -O1 -g -w -c -o build/fatfs-exfat/ffunicode.o build/fatfs-exfat/ffunicode.c
	$(CXX) $(CXXFLAGS) -Ibuild/fatfs-exfat -o $@ test_stor_fatfs.cpp ../stor_vol.cpp build/fatfs-exfat/ff.o build/fatfs-exfat/ffunicode.o
MACIMG := build/macimg
fatfs-mac: build/test_stor_fatfs build/test_stor_fatfs_exfat
	@rm -rf $(MACIMG); mkdir -p $(MACIMG)
	hdiutil create -quiet -size 64m -fs "MS-DOS FAT32" -layout MBRSPUD -volname SIDECAR -o $(MACIMG)/fat32-mbr.dmg
	hdiutil create -quiet -size 64m -fs "MS-DOS FAT32" -layout GPTSPUD -volname SIDECAR -o $(MACIMG)/fat32-gpt.dmg
	hdiutil create -quiet -size 64m -fs ExFAT -layout MBRSPUD -volname SIDECAR -o $(MACIMG)/exfat-mbr.dmg
	hdiutil create -quiet -size 64m -fs ExFAT -layout GPTSPUD -volname SIDECAR -o $(MACIMG)/exfat-gpt.dmg
	./build/test_stor_fatfs $(MACIMG) && ./build/test_stor_fatfs_exfat $(MACIMG); s=$$?; rm -rf $(MACIMG); exit $$s
# the DWC2 gadget's EP0 and endpoint cancel (test_gadget_ep0.cpp): Circle's dwusbgadgetendpoint*.cpp with the Pi 4
# gadget patch stack (pi/engine/build.sh's order, up to circle-gadget-twobox.patch), copied into build/dwc and patched
# there, on a fake register file (shim_dwc/)
DWC_ROOT := $(if $(filter %/circle,$(CIRCLE_BUILD)),$(CIRCLE_BUILD),$(CIRCLE_BUILD)/circle)
DWC_PATCHES := $(addprefix ../../circle/,circle-gadget.patch circle-gadget-wake.patch circle-gadget-reset.patch \
	       circle-gadget-mirror.patch circle-gadget-softconnect.patch circle-gadget-stray.patch circle-gadget-twobox.patch)
build/dwc/.patched: $(DWC_PATCHES) ../../circle/gadget_wake.h ../../circle/gadget_flush.h
	@test -f $(DWC_ROOT)/lib/usb/gadget/dwusbgadgetendpoint0.cpp || { echo "test_gadget_ep0: no Circle at $(DWC_ROOT) (CIRCLE_BUILD=.../pi/circle/build)"; exit 1; }
	@rm -rf build/dwc && mkdir -p build/dwc/lib/usb
	@cp -R $(DWC_ROOT)/include build/dwc/ && cp -R $(DWC_ROOT)/lib/usb/gadget build/dwc/lib/usb/
	@cp ../../circle/gadget_wake.h build/dwc/include/circle/usb/gadget/gadgetwake.h
	@cp ../../circle/gadget_flush.h build/dwc/include/circle/usb/gadget/gadgetflush.h
	@cd build/dwc && for p in $(DWC_PATCHES); do patch -s -p1 < ../../$$p || exit 1; done
	$(if $(HOST_ARM),,@sed -i 's/asm volatile ("mrs %0, cntpct_el0" : "=r" (m_nIsoLateStamp));/m_nIsoLateStamp = 0;/' build/dwc/lib/usb/gadget/dwusbgadgetendpoint.cpp)
	@touch $@
build/test_gadget_ep0: test_gadget_ep0.cpp ../mirror_ep.h build/dwc/.patched $(wildcard shim_dwc/*.h shim_dwc/circle/*.h shim_dwc/circle/usb/*.h shim_dwc/circle/usb/gadget/*.h) check.h
	$(CXX) -std=c++17 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all \
	  -Ishim_dwc -Ibuild/dwc/include -I. -I.. -o $@ $< build/dwc/lib/usb/gadget/dwusbgadgetendpoint.cpp \
	  build/dwc/lib/usb/gadget/dwusbgadgetendpoint0.cpp
clean:
	rm -rf build
