// pi/engine/tests/test_voice_pi.cpp - the voice graphs' Pi wiring (S8f, after S6), bridge.cpp's portable part: each box's
// sample pool begun by bridge::begin; each box's realtime bytes (bridge::box_realtime, from cores.cpp RealtimeIn) onto its
// own slot's MIDI clock and through S8b's rule 3 to the USB-A realtime out; MIDIOUT's channel path (usbaout's ChannelFn)
// ending in devmidi's out queue, which kernel.cpp's DevMidiSend drains; /status "samples" / "usbaOut" and the console.
#include <string.h>
#include <vector>

#include "check.h"
#include "bridge.h"
#include "clock/clock.h"
#include "devmidi/devmidi.h"
#include "platform.h"
#include "samples/samples.h"
#include "usbaout/usbaout.h"

namespace core { void host_fake_time(bool on, uint64_t us); }

static void out_fn(const uint8_t*, int) {}
static uint64_t g_us = 1000000;
static std::vector<uint8_t> g_rt;

int main() {
  core::host_fake_time(true, g_us);
  bridge::begin(out_fn);
  bridge::usba_realtime_out([](uint8_t st) { g_rt.push_back(st); });

  // both pools begun, 96 MB each
  CHECK(core::samples::ready(0) && core::samples::ready(1));
  CHECK(core::samples::stats(0).bytes_total == 96u << 20 && core::samples::stats(1).bytes_total == 96u << 20);

  // box 1 plays: its MIDI clock runs on slot 1's Clock, slot 0's stays stopped; no USB-A sender, so nothing goes out
  bridge::box_realtime(1, 0xFA, 0);
  for (int k = 0; k < 4; ++k) g_us += 20833, core::host_fake_time(true, g_us), bridge::box_realtime(1, 0xF8, 0);
  float t = 0;
  CHECK(core::clock::slot(1).position(core::now_us(), &t) && t >= 3.0f && t < 5.0f);
  CHECK(!core::clock::slot(0).position(core::now_us(), &t));
  CHECK(g_rt.empty() && core::usbaout::stats().held_none == 5);

  // box 0 plays on its own clock, not box 1's
  bridge::box_realtime(0, 0xFA, 0);
  for (int k = 0; k < 3; ++k) g_us += 10000, core::host_fake_time(true, g_us), bridge::box_realtime(0, 0xF8, 0);
  CHECK(core::clock::slot(0).position(core::now_us(), &t) && t < 3.0f);
  CHECK(core::clock::slot(0).tick_us() < 15000.0f && core::clock::slot(1).tick_us() > 15000.0f);

  // box 1's MIDIOUT registers (DST not OFF): box 1's clock reaches USB-A, box 0's does not, F2 never does
  core::usbaout::set_sender(1, 2, true);
  bridge::box_realtime(1, 0xF8, 0);
  bridge::box_realtime(0, 0xF8, 0);
  bridge::box_realtime(1, 0xF2, 16);
  CHECK(g_rt.size() == 1 && g_rt[0] == 0xF8);
  CHECK(core::usbaout::stats().clock[1] == 1 && core::usbaout::stats().clock[0] == 0);

  // its notes: usbaout's ChannelFn is devmidi::out (bridge::begin), so a channel message is a USB MIDI event packet in the
  // out queue: CIN 9, dst 0 (every device) in the cable nibble, the bytes above
  uint32_t w;
  CHECK(!core::devmidi::take_out(&w));
  CHECK(core::usbaout::channel(1, 0, 0x91, 60, 100));
  CHECK(core::usbaout::channel(1, 2, 0x81, 60, 0));
  CHECK(core::devmidi::take_out(&w) && w == (0x9u | 0u << 4 | 0x91u << 8 | 60u << 16 | 100u << 24));
  CHECK(core::devmidi::take_out(&w) && w == (0x8u | 2u << 4 | 0x81u << 8 | 60u << 16));
  CHECK(!core::devmidi::take_out(&w));
  CHECK(core::usbaout::stats().channel[1] == 2 && core::devmidi::stats().out == 2);

  // both boxes send: no clock from either (a device follows one clock); channel messages from both still merge
  core::usbaout::set_sender(0, 0, true);
  bridge::box_realtime(1, 0xF8, 0);
  bridge::box_realtime(0, 0xF8, 0);
  CHECK(g_rt.size() == 1 && core::usbaout::sole_box() == -1 && core::usbaout::stats().held_both == 2);
  CHECK(core::usbaout::channel(0, 0, 0xB0, 7, 64) && core::devmidi::take_out(&w));
  bridge::box_realtime(5, 0xF8, 0);    // no such slot: nothing
  bridge::box_realtime(-1, 0xF8, 0);
  CHECK(core::usbaout::stats().held_both == 2);

  // box 1 leaves: box 0 alone sends, its clock goes out again (no start made up)
  core::usbaout::gone(1);
  bridge::box_realtime(0, 0xF8, 0);
  CHECK(g_rt.size() == 2 && g_rt[1] == 0xF8 && core::usbaout::sole_box() == 0);

  // /status and the console
  char js[640], out[480];
  int n = bridge::voice_json(js, sizeof js);
  CHECK(n > 0 && strstr(js, "\"samples\":[{\"box\":0,\"ready\":true,") && strstr(js, ",{\"box\":1,\"ready\":true,") &&
        strstr(js, "\"bytesTotal\":100663296}") && strstr(js, "\"usbaOut\":{\"senders\":1,\"sole\":0,\"channel\":[1,2],\"clock\":[1,1],"));
  CHECK(bridge::voice_json(js, 60) == 0);   // no room: nothing half written counted
  CHECK(bridge::generic_command("samples", out, sizeof out) && strstr(out, "samples: box 0 ready, project 00000000, 0 listed 0 loaded, 0/96 MB") &&
        strstr(out, " | samples: box 1 ready"));
  CHECK(bridge::generic_command("usba", out, sizeof out) && strstr(out, "; out: senders 001 sole 0, channel 1/2 clock 1/1"));

  // the card pass: an idle pool is no request (core 0's card_pass moves on)
  CHECK(bridge::card_service(8) == 0);

  printf("test_voice_pi: ok\n");
  return 0;
}
