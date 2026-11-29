# Pi display

A display attached to the Pi is a third screen target for the boxes' drawing service (port plan step S8k, decided
2026-11-28). It shows the same 128x64 pages a client draws for a box's screen, scaled up, with one Pi-wide stack that
clients of both boxes push onto. There are no LVGL pages any more (the old `pi/ui` tree went with the strip-down in
4c4c805); the driver below is a minimal one taken from it (3a8bf7d).

**State:** host-tested only. No unit run has used it and no panel was at hand, so the display is **off unless cmdline
`pidisplay=1`**. QEMU has no display either.

## What it shows

- **Top of the stack:** the top client's frame (`core/screen`'s `Client::draw`), text items drawn with the CC0 small font
  (`ui::preview`), scaled by the largest whole number that leaves room for the soft-key bar: 6 on 800x480, 8 on
  1024x600, 10 on 1280x720. Only the 8x8 tiles that changed go to the panel.
- **Empty stack:** an idle frame (SIDECAR, NO PAGE OPEN, the box in each slot as `1 RYTM  2 A4`, the network's address,
  the engine version).
- **Soft-key bar:** CLOSE LEFT UP DOWN RIGHT NO YES. A touch on a key sends that key, down and up, to the top client
  only, in the codes of that entry's box (`pidisplay::box_keys`: the slot's panel, `core/screen/panel.h`; a Pi-wide
  client gets the Rytm's; these six are the same codes on the Rytm and the A4). CLOSE closes the top entry. A
  touch on the page itself does nothing. No encoders.
- **Pi-wide popups:** the pairing code (`bridge::pair_popup`) draws over whatever is on top, as on the boxes' screens. Any
  touch ends it and goes no further. The pairing code's retries (a second apart while a box refuses it, or with no box
  at all) neither extend it nor bring it back after a touch; a new code or a new ask after it was taken off does.

## The stack

The rules are the box stacks' (the S8h screen stack design, section 2), held on the Pi because no box owns this screen
(`core/pidisplay/pidisplay.h`):

- Every request goes on top; a client already on the stack moves to the top. At most 8 entries.
- A covered entry keeps its state and gets no draw or key calls.
- Close removes an entry wherever it is. Closing the top shows the one below again with a whole frame.
- Callbacks as S8h's Pi side gives them: `opened (true)` when an entry is new, then `shown (true)`; the covered top
  `shown (false)`; a top shown again `shown (true)`; `opened (false)` when an entry leaves.
- Any client may open itself (S8h Q3); opening from the box is recommended.
- Per box (S2's slots): when a box leaves its slot, or another box takes it, that slot's pages are closed on the display
  (its clients answer to that box's keys and link); the Pi's own pages stay. Slot 0 is named while a Rytm is there (its
  stream or its USB MIDI as the host link), slot 1 by the box that said hello (`bridge::rytm_present`, core/device).
- An entry is (slot, client). As S8h decided, a client uses one `Client` struct per slot or target (a client for both
  boxes, or for a box and this display, registers two), so its callbacks know which one is meant.

**Opening a page here** (decided 2026-11-28): a box mod asks for it from the box, with the Pi display flag on S8h's
ops: `51 01 19 <id> 01` opens client `<id>` (registered with `core/screen`) on the Pi display, `51 01 1A <id> 01` closes it
there; the box's own stack is left alone (sidecar-core `sc_screen_pi_display (id, open)`). The entry's slot is the box the
message came from. `core/screen::set_pi_display` hands these to `core/pidisplay` (bridge.cpp). A Pi client's own 5A still
opens on its box's screen only.

## Driver (`pi/engine/pi_display.cpp`)

- **Frame buffer:** the firmware's, 16 bits, on the DSI display when the firmware reports one (`dsi=0`: display 0), else
  HDMI. The control core writes rows straight into it with a cache clean per row.
- **Touch:** a USB touch screen (Circle's HID digitizer driver with `circle-touch*.patch`) has priority over the DSI
  display's firmware touch buffer (the official 7" display; `dsitouch_inv=1|2|3` flips it). Bound at plug-and-play.
- **Calibration:** `touchcal=x0,x1,y0,y1,swap` (`core/pidisplay/touch_cal.h`); without it the USB descriptor's logical
  range, else 12/15-bit auto. There is no calibration page.
- **Left out** from the old driver: LVGL, the boot splash, themes, EDID, pinch, the screensaver, mouse, and the Pi 5
  (`addon/rp1dsi`, portrait panels; their patches are not on this line).

## Tests

`make -C core test`: `test_pidisplay` (layouts, pixels, the stack rules, keys, popups; screenshots in
`core/build/pidisplay_*.ppm`) and `test_touch_cal`.

The box screens' stack (S8h, one screen a box slot) has its QEMU gate: `tools/emu/s8h_screen_gate.py KERNEL OUT --pair
rytm-a4|a4-rytm|rytm-rytm2 --emu <sidecar-emu>`. It boots with `scrtest=1` (cmdline; QEMU gates only), which registers a test
Pi client, SCRTEST, on each slot (`bridge::screen_test`: a block on the left half for slot 0, the right half for slot 1;
keys counted in `/status` `boxes[].screen.testKeys`). It judges each box's 58 list, 1B panel, 18 and 1C answers on its own
link, the client's frame on top of each box (by its pixels), keys to the right client, a box page over it (19 7F), the
pairing popup on both screens and the second box leaving and coming back.

## Gaps

- No hardware: neither panel nor touch has run on this line. The Circle side compiles and links into the kernel.
- No Pi 5 display.
