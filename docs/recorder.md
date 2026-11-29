# The recorder as a client mod: block inputs and the card-stream import (port step S8g)

Decided 2026-11-28 (scope section 8): the multitrack recorder is no longer a Pi feature. It is a client mod plus a
shipped blob (S8e code shipping, S8f voice graphs). The engine gives it two things, per box:

1. **The box's incoming channels as block inputs.** A block in a box's processor slot reads that box's Overbridge IN in
   `proc::Block::in` (shipped code: `scx_io.in`), in the engine's 12-channel frame. This was already true per box since
   S8d; S8g adds which channels carry the box's own audio: `route::in_mask(box)` (shipped code: `scx_in_mask()`). The
   Rytm gives 0xFFF (MAIN, 8 stems, AUDIO IN); the A4 0xC3F (MAIN 0-1, tracks 2-5, INPUT 10-11). MAIN is in the mask: a
   route point may not take it as a source, but a block reads it.
2. **A card-stream import** (`core/recstream`). The block opens a stream, hands it frames from `process()`, and closes it.
   The card core writes each stream as one WAV in the box's own folder: `/.rytm/rec/<name>.wav` through
   `device::state_path` under `CardScope(box)`, so a Rytm's go to `/.rytm/rec/`, an A4's to `/.a4/rec/`.

No host-link op is added: the client mod steers its block with PARAM / TRIG (S8f), and the block opens and closes its
streams. That follows S8f's MIDIOUT rule: placing the block is the mod's ask.

## Streams

- Each box has `kStreams` (8) streams. A stream is 1 or 2 channels, 16 or 24 bit, at 48 kHz. The header is 512 bytes
  (`core/rec/rec_wav.h`, taken back from 3a8bf7d), so the data starts on a sector. While the take records, the sizes hold a
  placeholder; the close patches the real ones.
- A name is 1..32 characters of A-Z a-z 0-9 _ -, with at most one `/` for a take folder (`TAKE07/BD`). A name already on
  the card gets `_2` .. `_99`.
- **Multitrack:** streams opened in the same `process()` call and fed the same frames start on the same frame. They stay
  the same length, whatever the card does.
- **Keeping time:** each stream has a ring in the box's memory (`recstream::begin(box, mem, bytes)`, the board's memory,
  as `samples::begin`). When the ring is full, `write()` takes what fits and owes the rest as silence. The silence goes in
  ahead of the next frames once there is room; anything still owed at the close is written at the end. No frame leaves the
  file's time line: lost frames are replaced by silence and counted as `lost`.
- **Ends:**
  - the block's `scx_rec_close`;
  - the block's slot freed or placed again (core/dsp FREE, the box's HELLO or `slot_gone`). `proc::serial` tells a
    re-placed block from the old one, since core/dsp builds both at the same address. The card side waits `kGraceMs`
    (50 ms) before finishing;
  - the 4 GB WAV limit;
  - a card error: the stream is failed, and the header is patched to what was written.
- **Threads:**
  - open / write / close / state run on the box's render side, inside a slot's `process()`;
  - `card_poll` runs on the card core: one file opened, one write of at most 64 KB, or one stream finished per call.
- **Render side:** no allocation, no lock, no log.
- **Current block:** `proc::current()` tells an import which box and slot it is in. `run()` sets it around each
  `process()`. Both boxes' render sides run one after the other on core 0 (`aret::Fill`); moving them to two cores needs
  one current block per core.

## Shipped-code imports (scx.h, ABI 1 unchanged)

`scx_rec_open(name, channels, bits)`, `scx_rec_write(h, planes, frames)`, `scx_rec_close(h)`, `scx_rec_state(h)`
(`SCX_REC_*`), `scx_in_mask()`. These exports are new. A blob built before them does not import them, so `SCX_ABI` stays 1.
Called outside `process()`, they refuse.

## Tests

`core/tests/test_recstream.cpp` (`make -C core test`) checks the preconditions first:

- box 1 is an A4 whose files map to `/.a4`;
- each box's mask is correct.

Then it checks:

- **Block inputs:** a block in each box's slot reads its own box's IN and mask.
- **Both boxes at once:** both record a two-file take (MAIN stereo 24-bit and one stem mono 16-bit) at the same time. The
  WAVs are read back sample-exact from `/.rytm/rec/TAKE1/` and `/.a4/rec/TAKE1/`, and neither folder has the other box's
  files.
- **Full ring:** a 4 KB ring with no card core fills. Both files of the take still have every frame, the lost frames are
  silence, and the last frame is in time.
- **Name clash:** the same names a second time get `_2`.
- **Ends:** FREE ends the streams after the grace; freed and placed again in the same slot ends them too.
- **Handles:** another slot's handle, another box's handle and a reused handle are refused (`kGone`).
- **Refusals:** names, channels, bits, and no free stream.
- **Closed before opening:** a stream closed before its file opened still leaves a header-only WAV.
- **Card errors:** a file that cannot be made, and a short write (failed, with the header patched).

## Not done here (after S6)

- **Pi wiring:**
  - `recstream::begin` per box with board memory;
  - `recstream::card_poll` in the card core's loop beside `samples::card_poll`;
  - `/status` and console lines (`recstream::stream`, `stats`).
- **QEMU gate:** write a WAV from each box (needs the wiring above).
- **Client mod and blob:** the client mod (sidecar-main or its own) and its recorder blob in sidecar-core. The blob's
  import calls run only on aarch64; the host test drives the same imports from a test block.
- **Takes listing:** a host-link listing of a box's takes for its client mod. Its op numbers are picked with the client
  mod.
- **Power cut:** repair of a file a power cut left open. Its header keeps the placeholder sizes, and most readers read
  such a file to its end.
