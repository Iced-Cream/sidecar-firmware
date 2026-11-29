// pi/engine/midibridge_pi.h - the Rytm MIDI bridge's Pi side (the portable part and the rules: midibridge.h, the merge:
// usbmidi_merge.h; docs/pi-engine.md "Rytm MIDI bridge", docs/HARDWARE-TESTING.md): TCP port 7330, its two tasks (the
// listener with the challenge, the relay), the hooks in the USB MIDI paths, /status, the web page's GET /midibridge and
// POST /midibridge/set, and the console's `midibridge` commands.
//
// Everything runs on core 0: the tasks, the web and console (Circle's cooperative tasks, never preempting each other),
// CObUsbTransport::Poll (core 0's loop) and FromRytm (the USB MIDI interrupt, on core 0). The control core (3) is not
// involved and nothing here touches FatFs.
#ifndef _pi_engine_midibridge_pi_h
#define _pi_engine_midibridge_pi_h

#include <circle/net/netsubsystem.h>
#include <circle/string.h>
#include <circle/types.h>

#include "midibridge.h"

namespace midibridge_pi {

void Start (CNetSubSystem *pNet);			// the kernel, once, with a network: the two tasks (port 7330)
// S8 (Q4, decided 2026-11-28): the bridge serves one box at a time, by transport (0 the host link, 1 link1 / the relay),
// chosen by midibridge=box:<word> (midibridge.h BoxPick) and followed as boxes come and go. Retarget: core 0's loop, each
// pass, with which transports have a MIDI device now: a switch waits for a half-sent SysEx to finish on the last box, then
// drops what was queued for it and turns both directions to the new box.
void Retarget (boolean bHostLink, boolean bLink1);
int Slot (void);					// the slot served now, -1 none (/status "boxes")
// the USB MIDI interrupt (CKernel::MIDIPacketHandler transport 0, HelloPacketHandler transport 1): one event packet's MIDI
// bytes, copied to a connected client while that transport is the one served
void FromBox (unsigned nTransport, const u8 *pMidi, unsigned nLength);
inline void FromRytm (const u8 *pMidi, unsigned nLength) { FromBox (0, pMidi, nLength); }
// CObUsbTransport::Poll (usbmidi_merge.h, transport 0) and link1::Send (transport 1): the client's queue for that
// transport's box (0: not the one served), its pace, and the failed sends
midibridge::ToRytm *QueueFor (unsigned nTransport);
midibridge::Pacer *Pace (void);
void SetRytmFail (unsigned n);
void Link1Failed (void);				// a send of the bridge's bytes to link1's box failed (its queue was flushed)
void Status (CString *pOut);				// /status's ",\"midibridge\":{...}" (never the token or the address)
// GET /midibridge (paired, same-origin): the state, the client's address, and the token while on; the JSON's length
int WebJson (char *pOut, unsigned nSize);
// POST /midibridge/set: on=, os=, data= 0|1 (0: not given). 0: done, else the refusal's text
const char *WebSet (const char *pOn, const char *pOs, const char *pData, const char *pBox = 0);	// box=: a box word or auto
// `midibridge`, `midibridge=on|off`, `midibridge=os:on|off`, `midibridge=data:on|off`, `midibridge=box:<rytm|a4|dt|UID|auto>`
bool Command (const char *p);
void PairingReset (void);				// every device unpaired (pair=revoke, POST /pair/revoke): closed, off

}

#endif
