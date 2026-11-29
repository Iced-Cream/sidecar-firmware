// pi/engine/link1.h - the second box's USB MIDI: link 1 of core/device/device.h (docs/device-profiles.md "Several devices").
// One Elektron box on USB that is not the host link (the Rytm's, link 0) gets its own queues: its bytes to the control core,
// where each whole SysEx is handled as link 1's (core::engine_sysex_link), and the engine's replies to link 1 back to it as
// records, sent from core 0's loop. Nothing here touches link 0's queues (g_MidiIn / g_MidiOut), so a Rytm alone runs as it did.
//
//   core 0, USB IRQ   Packet         the box's MIDI bytes -> g_Link1In
//   core 0, loop      Send           g_Link1Out's records -> the box's MIDI OUT, packed as USB MIDI event packets;
//                                    before them the USB-A devices' messages for this box (Key, S8b), between whole messages
//   core 0, loop      SetDevice      the box came (its CUSBMIDIDevice) or went (0)
//   control core      Poll           g_Link1In -> whole SysEx -> engine_sysex_link(1, ...); the sender handed to
//                                    core::device::set_out(1, ...) while a device is there
#ifndef _link1_h
#define _link1_h
#include <stdint.h>

#include "spsc.h"
#include "records.h"
#include "sysex_asm.h"

class CUSBMIDIDevice;

namespace link1 {

const unsigned kInBytes = 4096, kOutBytes = 8192;
extern Spsc<uint8_t, kInBytes> g_In;
extern Spsc<uint8_t, kOutBytes> g_Out;

struct TStats {
	unsigned nInLost;	// its bytes lost: g_In full
	unsigned nOutFull;	// engine bytes for it lost: g_Out full, or a record > 4096
	unsigned nSent, nSendFail;	// SysEx sent to it; failed sends (the message dropped)
	unsigned nSysEx, nBadSysEx;	// whole SysEx handed to the engine; pieces dropped (too long, broken)
	unsigned nRealtime;	// its realtime messages (F8 FA FB FC F2) handed on (Poll's pRealtime)
	unsigned nKeys, nKeysLost;	// the USB-A devices' messages handed to a transfer to it (S8b, devfwd.h); lost: a failed
					// transfer, or no box (core 0's loop)
	unsigned nKeysFull;	// lost before that: the queue was full (the control core's)
	unsigned nEngineStalls;	// an engine SysEx left open with no next piece for devfwd::OpenSysEx::kStall Polls
};
const TStats &Stats (void);

void Packet (unsigned nCable, uint8_t *pPacket, unsigned nLength);
void SetDevice (CUSBMIDIDevice *pDevice);
CUSBMIDIDevice *Device (void);
void Send (void);
// the control core: the box's whole SysEx to the engine as transport 1's; its realtime messages (F8 FA FB FC, F2 with its
// position in 16ths) to pRealtime (1, status, spp), 0: none (S6, #48: the Pi-wide jobs on the clock of the box they belong to)
typedef void TRealtime (int nTransport, uint8_t uchStatus, uint16_t usSpp);
void Poll (TRealtime *pRealtime = 0);
void ToBox (const uint8_t *pData, int nLength);	// core::device::set_out(1, ...): records into g_Out
// S8b: the USB-A devices' MIDI for the box on this transport (core/devmidi's forward of its slot, devfwd.h), one USB MIDI
// event packet word each; the control core pushes, core 0's loop (Send) sends them between whole messages, first.
const unsigned kKeys = 512;			// as g_KeysToRytm
bool Key (uint32_t w);				// false: the queue is full (dropped, counted)

// usb=mirror through a Teensy relay (teensy_target.cpp, docs/teensy-mirror.md): the box's USB MIDI to and from the relay's
// computer, beside the engine. Event packets (4 bytes, cable + CIN first), as on the wire.
typedef void TTap (const uint8_t *pEventPacket);
void SetTap (TTap *pTap);			// each packet the box sends, also to pTap (0: none); core 0, task or loop
void Tap (const uint8_t *pEventPacket);		// xHCI IRQ: the box's packet handler (kernel.cpp), before anything else
const unsigned kFromComputerPackets = 2048;	// as the Rytm's (sidecar_gadget.h MIDIQueue, teensy_target.h RytmQueue)
bool FromComputer (const uint8_t *pEventPacket);	// xHCI IRQ: one packet for the box; false: the queue is full (dropped)
unsigned FromComputerRoom (void);		// packets that fit now
// usbmidi=os: on the relay (core 0's loop): the computer's packets lost on the way (a failed send, no box), whether any
// still wait or a SysEx of its is part way out, and dropping all of what waits (the count)
unsigned ComputerLost (void);
bool ComputerBusy (void);
unsigned CutFromComputer (void);

}  // namespace link1

#endif
