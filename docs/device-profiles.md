# Device profiles: porting the Sidecar to another box

The Sidecar was built for the Analog Rytm MKII. This layer gives every assumption about the box it serves one home, a
`device::Profile`, and lets the box pick its profile at a hello. It is a place to plug a port into, not official support
for other boxes. The Rytm is the default: it never says hello here and nothing changes for it.

The code: `core/device/device.h` (start there), `core/device/device.cpp`, the test `core/tests/test_device.cpp` with a
minimal second box, and a worked example: `core/device/digitakt.*` here and the mod in the separate `sidecar-digitakt` repository.

## How it works

```
your firmware mod --- USB MIDI SysEx ---> host_sysex (core/host_link.cpp)
                                            |  a hello 4F picks the profile
                                            |  your messages become the engine's 04 / 03 / 11
                                            v
                                          the voices, P1..P16, render
```

- In: from an accepted hello on, only your trig, params and note-off messages get in. Anything else from your box is
  dropped, so it cannot reach a Rytm-only path.
- Out: what the engine sends goes through your profile's `out_allow`, which by default lets nothing through. A box with
  a small CPU is not loaded with the Rytm's pages, pool tables and label lists.
- Back: the Rytm's own hello (0x35) returns to the Rytm. A box with `kRemoteUi` says hello to the pages with 0x36.

## What a device must send

All bytes after `F0` are 7-bit. `<value>` is 0..127, `<fraction>` is in 1/128 steps.

**1. Hello**, always with the Sidecar's identity, when your USB port comes up and every few seconds after that:

```
F0 7D 52 54 4F 01 <id hi> <id lo> 01 [name bytes] F7
```

`id` is 14 bits: `1` the Rytm, `2` the Digitakt mk1, `3` the Analog Four MKII, `0x3F00` and up for private experiments. Ask for a number when a
port is public. The Sidecar answers once per hello:

```
F0 7D 52 54 4F 01 <id hi> <id lo> <status> F7       status: 1 accepted, 0 no such profile, 2 another protocol,
                                                            3 the Sidecar restarts into your state folder: hello again
                                                            4 a Rytm has the Sidecar now: go on saying hello
```

Reading the answer is optional. A repeated hello changes nothing and costs the Sidecar one short message, and it finds
your box again when the Sidecar boots after it. A hello that changes the profile silences every voice once.

**2. Trig**, in the block it plays, with the values it plays with:

```
F0 <head 3 bytes> <cmd_trig> <track> <note> <velocity> { <value> <fraction> } x params F7
```

**3. Params**, when they change:

```
F0 <head 3 bytes> <cmd_params> <track> { <value> <fraction> } x params F7
```

**4. Note-off** (optional; for a machine that holds):

```
F0 <head 3 bytes> <cmd_note_off> <track> F7
```

Keep `head` as `7D 52 54` unless you have a reason. The Pi's MIDI pass-through keeps exactly that head away from the
computer's port, and it tells the Pi's note adapter that a mod is reporting. A message of the wrong length, or with a
track at or past `voices`, is dropped and counted (`device::dropped()`).

## How to pace them

This is what keeps the box's UI alive. The Rytm side has run these rules since before 0.2.0, and they are in the worked
example:

1. **Latest value wins.** One pending snapshot per track, overwritten by every change. No queue of changes: values that
   were never sent are dropped on purpose.
2. **Cap the rate.** At most one params message per track every 16 audio blocks of 32 frames (10.7 ms, about 94/s).
3. **Trigs go at once** and carry the current values, ahead of any params.
4. **Never wait in an interrupt.** Enter the OS's sender only when it cannot block; otherwise leave the message pending
   for the next try, and coalescing keeps it current. Find out whether your OS's sender may be entered from the render
   at all. On the Digitakt the example sends from a task the render wakes.
5. **No answer per message.** The Sidecar does not acknowledge reports. Repeat the current values slowly (the example
   does so every 0.5 s) so a lost message repairs itself.

For modulation faster or deeper than this, use the Sidecar's own LFOs (`core/lfo.h`) instead of sending more.

## What to implement, step by step

1. **Pick the machine.** `Profile::machine` is the voice byte's machine flag (`core/machines.h`). Read that machine's
   parameters: `sim/protocol.py` for the stock machines, `core/md/md.h` for MD.
2. **Write the table.** A `device::Profile`, in a file of your own under `core/device/`. Fill in: `id`, `name`, your USB
   ids, `tracks`, `voices`, `params`, `head`, the three commands, `machine`, `sound_tag` (0 unless the machine reads
   one), `map` and `fixed`. `map[k]` is the parameter of yours that becomes P(k + 1), or -1 for `fixed[k]`.
3. **If your mod reports like the Rytm**, list those commands in `in_allow`: they pass as they are, with the machine in each voice
   byte, and `map` and `fixed` are not used. The Digitakt does this, so one track can play PLAITS and the next JUNO.
   **Add a `translate` function only if neither can say it**, for example a different byte layout.
4. **Register it.** Add it to the list in `device.cpp` for a built-in box, or call `device::add()` from a test.
5. **Test it on the Mac**, without any hardware, as `core/tests/test_device.cpp` does: `make -C core engines`, then
   `make -C core build/test_device && core/build/test_device`.
6. **Write the mod.** Report a track's final parameters (after locks and LFOs) and its trigs, paced as above.
7. **Rehearse it in an emulator** before anything goes on a real unit. Keep a stock OS file at hand to recover.
8. **Pick a bracket and fill in the audio row** (see "Brackets" and "Audio"). With an audio row and your USB id in the profile, the
   Pi's Overbridge driver claims the box; no driver change for a box whose stream has the same shape.

## What is behind the profile, and what is not yet

| Assumption | Where it is now |
|---|---|
| Message ids of trig, params, note-off; SysEx identity | the profile |
| Track, voice and parameter counts | the profile (`voices` <= `kVoices` = 8, `params` <= 16) |
| Parameter layout | the profile's `map` / `fixed`, `in_allow` for the engine's own, or `translate` |
| What the engine may send to the box | the profile's `out_allow` |
| USB vendor and product id | the profile; the Pi's Overbridge driver claims a box by them (`device::by_usb`) |
| Channels each way, block sizes, a stereo mix or per-voice returns, return and stem channels | the profile's `audio`, an `out::Device` row |
| Which of the box's pages reach which of the Sidecar's stages | the profile's `controls` |
| Remote UI pages | off for a box unless `kRemoteUi`: the Rytm, the A4 and the Digitakt ("Remote UI on a box"). A page that needs a feature the box lacks is hidden (`extra_for_box`) |
| Kits, patterns, project names, send FX reports | Rytm only: a box's messages cannot reach them. The `Feature` bits only declare them so far |
| User slots | a box that reports the U1..U5 flags plays them (the A4, the Digitakt); the web's User machines tab fills them, in the box's own folder, and so does the USER SLOTS page on a box with `kRemoteUi` (docs/user-machines-pi.md). A box whose profile lets 19 in and 1A, 1D out gets a slot's labels too (the Digitakt: 19 what 0 only, the names and defaults of 1A, 1D's generations); enum names, presets and assigning (1B, 1C) stay the Rytm's, and the Digitakt's profile does not let 1E in |
| `kVoices`, `kBlock`, P1..P16 inside the engine | stay the engine's: a profile fits a box into them |
| The word "Rytm" in UI strings, and the engine's message builders | unchanged |
| Device -> host channels of the driver's consumers | 12 (the recorder, the sampler, the stems, the Sidecar's USB-C): a box with another count is refused until they follow |

## Brackets

What a box can do differs a lot, and a port should say so rather than fake it. A profile names its bracket and picks its options from
the tables; a box that fits one needs no new code.

| | `kBracketFull` | `kBracketMix` |
|---|---|---|
| Example | Analog Rytm MKII | Digitakt mk1 |
| `audio.ret` | `kPerVoice`: each voice on its own channel | `kStereoMix`: all voices on one stereo pair |
| What shapes a voice | the box's own filter, amp, sends and master FX | nothing of the box: the Sidecar's stages |
| `controls` | none | the box's pages, mapped onto those stages |
| The OUT route (TRK / PRE / POST) | per voice | none: every voice POST |
| Remote UI | yes | by `features`: the Digitakt has it |
| Kits, send FX reports | yes | no (`features`) |

### Controls

`Controls` lists what each value of the box's controls report does:

```
F0 7D 52 54 50 <track> { <value> <fraction> } x Controls::n F7
```

The targets are `device::Control`: `kCtlFreq`, `kCtlReso`, `kCtlType`, `kCtlFltEnv`, `kCtlFltA/D/S/R`, `kCtlAmpA/H/D`, `kCtlVol`, `kCtlPan`.
`type` turns the box's filter type values into `kFltOff`, `kFltLp`, `kFltHp` or `kFltBell`. Pace it with the params report (same cap per
track, in turns), and before a trig when a value changed, so a lock is in place when the note starts.

The stages behind them (`core/device/strip.h`), on the control core:

- **Filter:** the voice's INSERT slot A, FILTER or EQ, its knobs held as p-locks, so turning a knob writes nothing to the card. Slot A belongs
  to the strip on such a box. An open low-pass with no envelope turns the slot off, so a default sound costs nothing.
- **Amp:** OUT LEV and PAN of the voice in the mix.
- **Envelopes:** at the control rate (1 ms, then the stages' 3 ms smoothing), so an approximation of the box's. No attack passes the voice's
  transient untouched. The times' curve (1 ms .. 10 s) is ours, not measured from a box. No gate is reported, so an amp HOLD of 127 holds
  until the next trig, and the filter's release runs from a note-off.

The Digitakt's table is in `core/device/digitakt.cpp`: FILTER page 1 and AMP's ATK HOLD DEC VOL PAN. OVER, DEL, REV, BASE, WDTH, SRR and ROUT reach
nothing. TYPE OFF, LP and HP are what they say, EQ_1..EQ_5 are one bell (our EQ has one width).

## Audio

The driver is `pi/engine/ob_usb.cpp`, its log prefix `rytmob` for every box. It opens alt 3 on interfaces 1 and 2, with interrupt IN 0x83 and OUT 0x03,
and each direction's block is `32 + 7 x channels x 4` bytes. It refuses a descriptor that does not match the row. OUT goes out block for block with IN, so
the sizes do not matter to the pacing: the box's stream is the clock.

| | Rytm MKII | Digitakt mk1 | Analog Four MKII |
|---|---|---|---|
| USB id, OVERBRIDGE mode | 1935:0b48 | 1935:0b2c | 1935:0b47 |
| Rate, frames a block | 48 kHz, 7 | the same | the same |
| Box -> host | 12 channels, 368 B | 12 channels, 368 B: MAIN L R, tracks 1..8, INPUT L R | **8 channels, 256 B**: MAIN L R, tracks 1..4, INPUT L R; the driver widens it to the 12-channel layout |
| Host -> box | 12 channels, 368 B | **2 channels, 88 B**: MAIN L R | **6 channels, 200 B**: MAIN L R, tracks 1..4 |
| Feedback | none: interrupt transfers, the device's IN paces | the same | the same |
| OUT -> IN loop (`loop_frames`, LIVE IN's latency) | 289 frames | 0: no way back | 197 frames, 4.1 ms, measured on a unit, through the analog voice |
| The voices back | each on its channel, through the track | one stereo mix on the main output | each on its channel, through the voice's analog filters and amp |
| Own voices in box -> host | yes, on the stems and MAIN | **no**: USB return is not in IN's MAIN | yes, on the voice's channel |

**The A4's insert points** [read in OS 1.56, 0x400febf0]: host channels 2..5 join each voice's noise word on the way to the DAC, x a gain that follows the voice's amp from 0.25 up, so they reach the analog voice as its noise does, and its amp must be open: a track that plays. Channels 0 / 1 join the effects' return x USB TO MAIN's gain. An A4's USB id claims nothing by itself (`audio_by_hello`): a stock A4 beside a Rytm stays out of the Rytm's way. Its hello picks `/.a4`, the one restart follows, and from that boot on the driver claims it. Before that the engine hears its hellos and nothing else (`pi/engine/hello_gate.h`), and sends it nothing. `note_out`: the sequencer's notes on an A4 voice also go to it as MIDI, channel = voice, so its amp opens, and the mod's report of that very note is dropped. `chords`: a track's chord, mono or poly, reaches the engine as one 04 a note, because the A4's sequencer puts a whole chord in one event and its keys and MIDI give a note a block [measured in the emulator, OS 1.56, against the unit's one trig a step on a mod that read one slot]. Different notes on a voice, each within `kChordMs` of the last, are a chord: the first is the trig it always was on the voice's machine, each further one sums into the voice's channel (`inst::chord_on`: instances for PLAITS, JUNO, DAISYSP and user machines that declare them; `poly::chord_add` for 6-OP FM), and 0x11 lets all of them go. MD and mono user machines have no second note. A seq track, the arpeggiator and a live MIDI binding keep their own notes. All of a chord enters one analog voice, the voice of its track's number. `trk10`: the profile's trim on the voices' own channels, +18 dB for the A4 (`stereo=trim:trk:DB10` changes it live, until the box changes), because that gain rests low; 0 for the Rytm and the Digitakt, whose path stays bit for bit. A trim up goes before the voice's limit: one knee toward full scale instead of the -12 dBFS cut (`Output::Own`, `pi/engine/output.cpp`). At +12 dB the ceiling is where it was (0.25 x 3.98), the voice just reaches it softly; at +18 dB a peak past full scale goes through that knee.

Eight voices do not fit two channels: 8 x 4 bytes x 48 kHz needs 256 B a packet, and the endpoint takes 88. So on a Digitakt the voices have one
stereo pair. They are never in the Digitakt's filters, FX or track levels, a track's mute stops its trigs but not a tail, and what comes back over USB
has no Sidecar in it, so the sequencer's latency click and `stereo=measure` have no way back, and `loop_frames` is 0. The computer's OUT 3..12 on the
USB-C port go nowhere. The -12 dBFS ceiling of the mix is the Rytm's safety stage, and it has not been judged for a Digitakt.

A Digitakt in USB MIDI mode (1935:000d) or USB AUDIO/MIDI (1935:102c) stays with Circle's own drivers: MIDI, and no stream. A box's audio row follows its USB id, and a
state folder follows its hello, so a stock Digitakt gets the stereo mix and whatever folder the card last chose.

**Sources for the Digitakt's stream.** [Overwitch](https://github.com/dagargo/overwitch) by David García Goñi (GPL-3.0-or-later): its device table and
engine, read for facts only; no code of it is here. [The community Digitakt port](https://github.com/soejrd/digitakt-sidecar)'s measurements on a real unit (descriptors, 88 B OUT, host channels 0 / 1 on MAIN L / R,
47,999.5 frames/s, 4 minutes without a gap). The firmware itself in an emulator, for the descriptor bytes, 2 channels and the FILTER and AMP values.

## State folders

A box with `state_dir` set (`/.dt` for the Digitakt) keeps its projects, settings and pools there, and the Rytm keeps
its own in `/.rytm`, so they never mix. Shared content stays shared: `/Samples`, `/Plugins`, `/JUNO`, `/DX7` and the rest of
the card's top level. The engine's own code keeps saying `/.rytm/...`. Every file call passes through one path function per
port (`full` in `pi/engine/platform_pi.cpp`, `host_path` in `core/host/platform_host.cpp`), and those call
`device::state_path`, which swaps the folder. With the Rytm it returns the same pointer after one test.

The Pi's own files are in `/.sidecar` whatever the box (decided 2026-11-21): the network, the pairing, the screen and CPU
clock, the black box, the update and web app, and the indexes of the shared libraries (the card index, `library/`,
`dx7.bin`: one index of `/Samples`, `/JUNO`, `/DX7` for every box). See `core/device/sidecar_dir.h`; a card from an older
build has them in `/.rytm` and the first boot moves them. A box's folder holds only that box's state.

**Each slot has its own folder, from the moment a box holds it** (two slots, no restart; see "Several devices"). Each file
call is in the folder of the slot in hand (`device::Scope`), or of the card request's (`device::CardScope`). A slot whose box
left keeps that box's folder until the next box takes it, so writes still queued for the box that left land in its own folder.
An older card's `/.rytm/device` (the last box, from before two slots) is left as it is and never read.

A box without `state_dir` shares `/.rytm`. A box sends no project name unless it can, so it stays on the project its folder
last had: `_default` on a new folder.

A bundle exported on one device can be imported on another: their contents have the same format. Nothing checks that today.

## Several devices

Two boxes on one Pi at once, each in its own slot (`device::g_links[0..1]`), any two box types in either order, the same type
twice from port step S6 (decided 2026-11-21 and 2026-11-28; the generic engine: port plan step S4).

- **Slots by attach order.** The first box to attach holds slot 0, the second slot 1; no file stores a slot number. A box
  attaches by its hello (4F on either transport; a Rytm's 35) or, on the Pi, by its USB enumeration (`device::usb_attach` from
  the Overbridge driver, taken by the control core at its next idle pass): the same box type is the same slot both ways.
- **The presumed Rytm.** At boot slot 0 is presumed the Rytm's (a lone stock Rytm says nothing first): her first message, or
  her USB, confirms it; a box's hello or USB before that takes slot 0 instead.
- **Folders by box type and UID.** A slot's box keeps its state in its type's folder (`/.rytm`, `/.a4`, `/.dt`), in its UID's
  folder there once its DeviceUID is known ("Two boxes of one type" below).
- **Leaving.** A box that leaves (its USB device gone, its transport's MIDI gone, another box's hello on its transport) frees
  its slot: the slot's services are reset (`core/generic` `slot_left`: the slot's step clock, note routes, audio route points
  and processor slots), the other box stays where it is. Until the next idle pass the slot is no other box's (`leaving`), and
  for `slothold=` ms after (default 5000) it is kept for its box: a box knocked off the bus for a moment comes back to its own
  slot and route. Another box meanwhile is answered 4 (wait) and its USB gets no slot.
- **Transports.** Transport 0 is the host link (USB-C, or the emulator's TCP link), transport 1 the other box's USB MIDI
  (`pi/engine/link1.h`: on a hub, or through the Teensy relay). A transport goes to no slot until its box's hello or 35; its
  messages meanwhile are counted (`generic.unrouted`), and only a real hello is answered.
- **The base.** `device::g_base`, the slot the single-instance services serve, is slot 0 while it is held, else the slot
  that is.
- **usb=mirror.** The box that came first takes the first route (USB-C, or the relay with `mirrorfirst=relay`) and keeps it;
  `mirror=` is retired.
- **/status** `slots`: each slot's box, folder, stream, base, `presumed`, `leaving`, `kept`, the transport carrying it, and the
  box's `uid` and `label`.
- **MIDI clock per box** (#48, decided 2026-11-26; port step S6). Each transport's realtime messages (F8 FA FB FC F2: the host
  link's and link1's) are taken as the box's that transport carries (`bridge::transport_slot`, `cores.cpp` RealtimeIn) and
  counted in `/status` `realtime`. The Pi-wide waits hold while any box plays (the storage bench's refusal; a box that stops or
  leaves clears its own, `bridge::on_slot_left`). The step clock (`core/clock`) is fed by each box's own reports, not by MIDI
  clock, and a box's clock goes to the computer as it came, with its MIDI on its own route (S4). The recorder's and the
  bundles' Pi waits come with their Pi wiring (S8g, S8n follow-ups); the voice line's sampler is not on this line, and its
  USB-A clock-out rule is `core/usbaout`'s (S8b).
- **The console's box selector** (design point 8, decided 2026-11-21). Console commands run for the base box as they always
  did; `box=S:<command>` runs one inside another box's slot (`device::box_prefix`, `bridge::box_command`): S is a slot (`0`,
  `1`) or a box type by its folder's name (`rytm`, `a4`, `dt`), which names the same box whatever its attach order. A selector
  naming no box attached now is logged and does nothing. The web's `/cmd` judges such a line by the command it carries
  (`web_cmd.h`).

## Two boxes of one type

Two Rytms (or two A4s, two Digitakts) on one Pi, design decided 2026-11-26, on the generic line from port step S6 (#49, #50).
A box is its type **and its DeviceUID**: the stock firmware's 32-bit unit ID, the answer to the Elektron MIDI RPC `0x03`
(answer `0x83`) and to the USB vendor request Overbridge sends (`0xC0`, bRequest 0, 8 bytes). Nothing is written to the box.
The USB serial cannot tell two units apart: every Elektron box says `000000000001`.

- **Identity.** `Link::uid` (0: not known) beside `held`. A slot is box (p, uid)'s when the holder is p and the UIDs match
  (`device::slot_of_box`); a holder whose UID was not known (the presumed Rytm, a box by its hello) takes the first known UID
  while it is the one box of its type. A box whose UID is not known, with a box of its type already here, waits (status 4).
- **Where the UID comes from.** On the Pi, `ObReadUid` (`pi/engine/ob_usb.cpp`) sends the vendor request when the box's
  stream enumerates, before `usb_attach`, and passes the UID to it. When that gives nothing, the core asks the MIDI RPC on the
  box's own transport every 500 ms for 2 s (`device::ask_uid`; the answer is taken first in `core::gen::sysex_link`), never
  while its stream is frozen and never while `usbmidi=os` is on (`device::g_frozen`, set by the kernel).
- **Folders.** A box's state is in `<type folder>/<uid>/` (`/.rytm/3fa2c001/`, `/.a4/...`, `/.dt/...`; 8 lowercase hex
  digits). `<type folder>/last` (format `boxlast`) names the UID attached last: a box whose UID is not known, alone of its
  type, uses that folder, and the presumed Rytm reads it at boot. A card no UID was ever read for keeps using the type folder
  itself, as before. The control core reaches the card's own paths there through `device::RawPath`.
- **Migration** (format `boxlayout` v1 -> v2, done on the card). The first box of a type to attach with a known UID inherits
  the type folder's old layout: every entry that is not a UID folder, `last` or a Pi-wide name (`fmt::old_layout_entry`,
  `sidecar_dir::pi_wide`) is renamed into its UID folder (FAT: a rename, nothing copied). A marker `.moving` is written first
  and removed last; a boot that finds it finishes the move. Nothing is overwritten or deleted. On the Pi the move runs on the
  card core (`cardq::kFnReq`), after the card requests queued before it. **An older build on a migrated card** sees an empty
  `/.rytm` (as with the `/.sidecar` move): say so in the release notes.
- **Names.** Each UID folder has `name.txt` (format `boxname`), default the type and the UID's last 4 hex digits (`Rytm 3fa2`);
  one this build cannot read is left as it is and the default used. `/status` `slots` rows carry `uid` and `label`; the console
  (and the web's `/cmd`) renames a box with `box=<S>:name=<text>`.
- **MIDI to its box.** Circle's USB MIDI device names its USB device (`pi/circle/circle-midi-usbdevice.patch`), so
  `CObUsb::SetMidiDevices` matches each transport to the stream of the same USB device, not by strings, and tells the core
  (`device::set_midi_slot`): a hello or a Rytm's 35 on that transport is that slot's box.
- **The console's selector** also takes `rytm2` (the second of a type) and a box's UID (8 hex digits, or the last 4).

Named gaps of this part:

- **Byte order (step 0, 2026-11-26, #50):** the units answer the vendor request with `00 00 00 01` and then the UID MSB first,
  and that UID is the MIDI RPC 0x03 answer. This was read from Overbridge's and Transfer's own records of the bench Rytm, A4
  and Digitone, not by a run of ours. `ObReadUid` reads bytes 4..7 big-endian. The emulator's `usb-rytm` sends its `uid`
  property as 8 big-endian bytes, so the folder is the property's low 32 bits; its leading word is 0, not 1 (nothing reads it).
- **The page** has no box list on the generic line yet (the status page showing both boxes is port step S8): naming a box is
  the console's and `/cmd`'s for now.
- **Two A4s, two Digitakts:** covered by the same code, not run.
- **Two Rytms on the computer:** the mirror and the relay forward the UID request to their own box; not run with two units.

## Remote UI on a box

A box with a 128 x 64 screen of the Rytm's layout (byte = page + 8 x column) can show the pages. List `kRemoteUi` in `features`, `Profile::screen` for its voice names and the bottom bar's words, and these commands, with the 0x30 family's version byte 1 after the command:

- `out_allow`: 36 37 38 39 3A 3C. The box gets the frame's rectangles and commit, keepalive, catch mask, splash and close. No 3D, 3E, 3F or 34: the engine draws the text into the frame for a box (`wire_ready`, `preview()`), because its text routine is the Rytm's.
- `in_allow`: 30 31 32: opened or closed, a key in the Rytm's codes, a turn. A box that runs the screen stack says its own table with 1B SCRKEYS instead (companion-a4 0.4: 2, the A4's codes and 11 encoders); the Pi's clients then get its codes and can name them through `core/screen/panel.h` (S8 gap 1, 2026-11-29).
- 0x36 is the box's hello to the pages: `<uptime hi> <uptime lo> <caps>`, uptime in 50 ms ticks, caps bit 0 understood 36. The engine reads it as a 35. Not 35: that asks for `/.rytm`, and an older engine would restart on it. Send it only after the 4F answer said accepted (status 1).

The rules are the Rytm's (`mods/0026-remote-ui` in sidecar-mods): the box draws the last committed frame while the page is open, and 1 s with no message from the host gives its own screen back. An open is the user's alone. So the engine asks a box for no open: `remote_show_page` with the page closed stays quiet there. SCOPE, its sources and the meters take `screen->names` too, each voice on IN 2 + the voice; a name `-` is a channel the box does not fill, skipped. The status page shows `voices` voices by `screen->names`, and voice pages join the ring once a voice has reported. On the A4 the pages shown are SIDECAR, SYSTEM, the voices, REC, SCOPE, USER SLOTS (`kUserSlots`, where the platform has the user machines: LEFT on SIDECAR), the MENU, LFO and WEB UI; POOL, SAMPLE, AUTO, CHOP, SEQ, SONG, POLY, INSERT, MASTER, ARP, PROJECT and KEYS need features it lacks. SCOPE's source list still names the Rytm's tracks. The Digitakt shows the same set, its voices named T1..T8 (`kDigitaktScreen`), with the bottom bar's words "UP + YES: PAGES"; its mod sends the keys in the Rytm's codes and leaves on its stock page keys, as the A4's does.

## What the page is told

`/status` has `boxes`, one row for every Elektron box on the USB-A ports (`pi/engine/box_list.h`), and always the box this boot serves, `on` 0 while it is unplugged.
A row: `key`, `id` (the profile's), `n` (first, second of that type), `name`, `role`, `on`; with a profile also `tracks`, `voices`,
`params`, `feat` (the `Feature` bits) and `state`. Roles: `host` served, `waiting` its mod said hello while another box is in use, `listening` no hello heard, `spare`
known and not used, `other` no profile. So two Rytms, or two A4s and a Rytm, are separate rows with separate keys, and the page counts them.

The key is the type and Circle's `umidiN`: it tells two plugged-in boxes apart and may change when one is replugged or the Pi restarts. Two boxes of a type served
at once also need their own state folders, keyed by something that stays with the box, such as its USB serial number; Circle's MIDI device does not carry that yet.
The engine serves one box and one state folder per type today.
With two A4s one is heard for a hello, the other waits for it to go.

The page (`pi/engine/www/index.html`) shows the row of boxes, puts the served box's name in its text and hides what `feat` rules out (`data-needs`, `data-lacks`).

## Rules that do not change

With a Rytm the layer adds one pointer test and one compare per incoming SysEx, on the control core, and nothing on the
audio path. Project formats do not change. A change to this layer must keep it that way.

Code in this repository is GPL-2.0-or-later. Do not put firmware images or anything derived from them in a repository.
