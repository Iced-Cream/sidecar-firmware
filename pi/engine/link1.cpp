// pi/engine/link1.cpp - see link1.h.
#include "link1.h"

#include <circle/timer.h>
#include <circle/usb/usbmidi.h>
#include <circle/util.h>

#include "bridge.h"
#include "device/device.h"
#include "devfwd.h"
#include "midibridge_pi.h"
#include "usbmidi_pack.h"

namespace link1 {

Spsc<uint8_t, kInBytes> g_In;
Spsc<uint8_t, kOutBytes> g_Out;

static RecordReader<Spsc<uint8_t, kOutBytes>> s_Reader (&g_Out);
static CUSBMIDIDevice *volatile s_pDevice;	// core 0 writes, the control core reads (Poll: its sender while there)
static TStats s_Stats;
static SysExAsm<4096> s_Asm;			// the control core's
static RealtimeAsm s_Rt;			// the control core's: the box's clock (S6, #48)
static TTap *volatile s_pTap;
static Spsc<uint32_t, kFromComputerPackets> s_FromComputer;	// xHCI IRQ -> core 0's loop (Send), whole event packets
static boolean s_bComputerSysEx;		// the computer's SysEx is part way out: the engine's records wait
static Spsc<uint32_t, kKeys> s_Keys;		// control core -> core 0's loop: the USB-A devices' messages (S8b)
static devfwd::OpenSysEx s_EngineOpen;		// core 0's loop: an engine SysEx sent in pieces is half out: the keys wait
static unsigned s_nLastKeys;			// the transfer in flight holds this many keys' packets (lost if it fails)
static boolean s_bKeysTurnUsed;			// the last transfer was the keys': the computer's and the engine's go next
static boolean s_bLastBridge;			// the transfer in flight holds the MIDI bridge's bytes (S8)
static const unsigned kTxBytesBridge = 512;	// a transfer at most (kTxBytes below: the async send's buffer)

// The MIDI bridge's client's bytes for this box while the bridge serves it (S8, midibridge_pi.h): one transfer of whole
// packets, paced as on the host link (midibridge::kRate). A failed send drops the rest (a broken SysEx is not finished
// with a hole in it), as usbmidi_merge.h does. True: a transfer went.
static boolean SendBridge (CUSBMIDIDevice *p, midibridge::ToRytm *q)
{
	static uint8_t s_Bridge[4 * ((midibridge::kPollBytes + 2) / 3) + 4];
	midibridge::Pacer *pPace = midibridge_pi::Pace ();
	unsigned nBudget = pPace->avail (CTimer::GetClockTicks ());
	if (nBudget > midibridge::kPollBytes) nBudget = midibridge::kPollBytes;
	const uint64_t nBefore = q->stats ().sent;
	unsigned n = q->take (s_Bridge, sizeof s_Bridge < kTxBytesBridge ? sizeof s_Bridge : kTxBytesBridge, nBudget);
	pPace->spend ((unsigned) (q->stats ().sent - nBefore));
	if (n == 0) return FALSE;
	if (!p->SendEventPacketsAsync (s_Bridge, n))
	{
		s_Stats.nSendFail++;
		q->flush (false);
		midibridge_pi::Link1Failed ();
		return TRUE;
	}
	s_bLastBridge = TRUE;
	return TRUE;
}

bool Key (uint32_t w)
{
	if (s_Keys.push (w)) return true;
	s_Stats.nKeysFull++;
	return false;
}

const TStats &Stats (void) { return s_Stats; }
CUSBMIDIDevice *Device (void) { return s_pDevice; }

void Packet (unsigned nCable, uint8_t *pPacket, unsigned nLength)
{
	for (unsigned i = 0; i < nLength; i++)
		if (!g_In.push (pPacket[i])) s_Stats.nInLost++;
	asm volatile ("dsb sy; sev");
}

void SetTap (TTap *pTap) { s_pTap = pTap; }

void Tap (const uint8_t *pEventPacket)
{
	TTap *p = s_pTap;
	if (p != 0) p (pEventPacket);
}

bool FromComputer (const uint8_t *pEventPacket)
{
	uint32_t w;
	memcpy (&w, pEventPacket, 4);
	return s_FromComputer.push (w);
}

unsigned FromComputerRoom (void) { return kFromComputerPackets - s_FromComputer.size (); }

// usbmidi=os: for a box on the Teensy relay (teensy_target.cpp): the computer's packets lost on the way, what still waits,
// and a cut. The counter and the flag move in core 0's loop (Send); CutFromComputer is called there too (MirrorPoll)
static volatile unsigned s_nComputerLost;
static boolean s_bLastComputer;			// the transfer in flight holds the computer's packets
unsigned ComputerLost (void) { return s_nComputerLost; }
bool ComputerBusy (void) { return s_FromComputer.size () != 0 || s_bComputerSysEx; }
unsigned CutFromComputer (void)
{
	uint32_t w;
	unsigned n = 0;
	while (s_FromComputer.pop (&w)) n++;
	s_bComputerSysEx = FALSE;
	return n;
}

void SetDevice (CUSBMIDIDevice *pDevice)
{
	s_pDevice = pDevice;
	asm volatile ("dsb sy; sev");
}

// One record at a time, one transfer in flight (circle-midi-async.patch): the box never holds core 0's loop. Each transfer
// is at most kTxBytes, the async send's TxBufferSize: a longer one is refused and lost (an A4 OS upgrade through the mirror
// stopped at offset 0, T358, when link1 sent more than the 64 bytes it took then). 512 bytes (circle-midi-async512.patch,
// 128 event packets, one high-speed bulk packet): at 64 an A4 OS image through the relay ran at 28.5 KiB/s (RF2).
// A record is sent in kTxBytes pieces, one per call.
static const unsigned kTxBytes = 512;

void Send (void)
{
	static uint8_t s_Packets[4 * ((4096 + 2) / 3)];
	static unsigned s_nRec, s_nRecOff;		// the engine's record being sent: its packets' bytes, how far
	CUSBMIDIDevice *p = s_pDevice;
	if (p == 0)
	{
		s_Reader.Drain ();			// no box: the engine's records for it go nowhere (whole)
		uint32_t w;
		while (s_FromComputer.pop (&w)) s_nComputerLost++;	// nor the relay's computer's packets (lost: counted)
		while (s_Keys.pop (&w)) s_Stats.nKeysLost++;		// nor the USB-A devices' (no box to play them)
		s_bComputerSysEx = FALSE;
		s_EngineOpen.reset ();
		s_nLastKeys = 0;
		s_bKeysTurnUsed = FALSE;
		s_nRec = s_nRecOff = 0;
		midibridge::ToRytm *q = midibridge_pi::QueueFor (1);
		if (q != 0 && q->pending ()) q->flush (false);	// the bridge's for it too (until it serves another box)
		s_bLastBridge = FALSE;
		return;
	}
	unsigned nState = p->GetSendState ();
	if (nState == 1) return;			// the last transfer still in flight
	if (nState == 2)				// it failed: that message is lost (counted), the next goes
	{
		s_Stats.nSendFail++;
		if (s_bLastComputer) s_nComputerLost++;	// the computer's packets in it (usbmidi=os: aborts an upgrade)
		s_Stats.nKeysLost += s_nLastKeys;	// the keys' in it
		if (s_bLastBridge)			// the bridge's: the rest of a SysEx would go with a hole in it
		{
			midibridge::ToRytm *q = midibridge_pi::QueueFor (1);
			if (q != 0) q->flush (false);
			midibridge_pi::Link1Failed ();
		}
	}
	s_bLastComputer = FALSE;
	s_bLastBridge = FALSE;
	s_nLastKeys = 0;
	// the rest of an engine record first: nothing lands inside it
	if (s_nRecOff < s_nRec)
	{
		unsigned n = s_nRec - s_nRecOff < kTxBytes ? s_nRec - s_nRecOff : kTxBytes;
		if (p->SendEventPacketsAsync (s_Packets + s_nRecOff, n))
		{
			s_nRecOff += n;
			if (s_nRecOff == s_nRec) s_Stats.nSent++;
		}
		else
		{
			s_Stats.nSendFail++;
			s_nRec = s_nRecOff = 0;		// the rest dropped: the box sees a cut SysEx, the next record goes
			s_EngineOpen.reset ();		// (and the keys may go: that SysEx is over for the box)
		}
		return;
	}
	// the MIDI bridge's SysEx half sent (S8): its rest before anything else, so nothing lands inside it
	midibridge::ToRytm *pBridge = midibridge_pi::QueueFor (1);
	if (pBridge != 0 && pBridge->open () && SendBridge (p, pBridge)) return;
	static uint32_t s_Batch[kTxBytes / 4];
	unsigned nBatch = 0;
	uint32_t w;
	// the USB-A devices' messages first (S8b), as on the host link (usbmidi_merge.h, 1 the keys): between whole messages,
	// so never while the computer's SysEx or a piece-by-piece engine SysEx is part way out. One transfer a Send (not the
	// host link's blocking sends), so the keys take turns with the rest: a controller streaming CCs never holds back the
	// engine's replies or the computer's MIDI for more than one transfer
	if (!s_bComputerSysEx && !s_EngineOpen.open && !s_bKeysTurnUsed)
	{
		while (nBatch < kTxBytes / 4 && s_Keys.pop (&w)) s_Batch[nBatch++] = w;
		if (nBatch != 0)
		{
			if (!p->SendEventPacketsAsync ((const uint8_t *) s_Batch, nBatch * 4)) s_Stats.nSendFail++, s_Stats.nKeysLost += nBatch;
			else s_Stats.nKeys += nBatch, s_nLastKeys = nBatch;
			s_bKeysTurnUsed = TRUE;
			return;
		}
	}
	s_bKeysTurnUsed = FALSE;		// whatever goes now (or nothing), the keys may go in the next Send
	// the computer's next (a relay's or the USB-C mirror's, up to 16 packets a transfer); while its SysEx is part way
	// out, the engine's records wait so they never land inside it
	while (nBatch < kTxBytes / 4 && s_FromComputer.pop (&w))
	{
		s_Batch[nBatch++] = w;
		unsigned cin = w & 0x0F;
		s_bComputerSysEx = cin == 0x4 || (s_bComputerSysEx && cin != 0x5 && cin != 0x6 && cin != 0x7);
	}
	if (nBatch != 0)
	{
		if (!p->SendEventPacketsAsync ((const uint8_t *) s_Batch, nBatch * 4)) s_Stats.nSendFail++, s_nComputerLost++;
		else s_bLastComputer = TRUE;
		return;
	}
	if (s_bComputerSysEx) return;
	int nLen;
	const uint8_t *pRec = s_Reader.Next (&nLen);
	if (pRec == 0)
	{
		s_EngineOpen.quiet ();			// a half-sent engine SysEx whose next piece never came: the keys go again
		s_Stats.nEngineStalls = s_EngineOpen.stalls;
		// last, the MIDI bridge's (S8), between whole messages of the Sidecar's own
		if (pBridge != 0 && !s_EngineOpen.open && pBridge->pending ()) SendBridge (p, pBridge);
		return;
	}
	int n = usbmidi_pack_sysex (pRec, nLen, s_Packets);
	if (n == 0) n = usbmidi_pack_piece (pRec, nLen, s_Packets);
	if (n == 0) return;				// (the engine sends whole SysEx, or pieces of one)
	s_EngineOpen.record (pRec, nLen);
	s_nRec = (unsigned) n;
	s_nRecOff = 0;
	unsigned k = s_nRec < kTxBytes ? s_nRec : kTxBytes;
	if (p->SendEventPacketsAsync (s_Packets, k))
	{
		s_nRecOff = k;
		if (s_nRecOff == s_nRec) s_Stats.nSent++;
	}
	else
	{
		s_Stats.nSendFail++;
		s_nRec = s_nRecOff = 0;			// lost whole (as before)
		s_EngineOpen.reset ();
	}
}

void ToBox (const uint8_t *pData, int nLength)
{
	if (nLength <= 0) return;
	if (nLength > 4096 || g_Out.size () + 2 + nLength > kOutBytes)
	{
		s_Stats.nOutFull += (unsigned) nLength;
		return;
	}
	g_Out.push ((uint8_t) nLength);
	g_Out.push ((uint8_t) (nLength >> 8));
	for (int i = 0; i < nLength; i++) g_Out.push (pData[i]);
}

void Poll (TRealtime *pRealtime)
{
	static boolean s_bUp;
	boolean bUp = s_pDevice != 0;
	if (bUp != s_bUp)
	{
		s_bUp = bUp;
		core::device::set_out (1, bUp ? ToBox : nullptr);
	}
	uint8_t b;
	while (g_In.pop (&b))
	{
		if (s_Rt.feed (b))
		{
			s_Stats.nRealtime++;
			if (pRealtime != 0) pRealtime (1, s_Rt.status (), s_Rt.spp ());	// transport 1's: its box's clock
		}
		unsigned n = s_Asm.feed (b);
		if (n == 0) continue;
		s_Stats.nSysEx++;
		bridge::sysex_link (1, s_Asm.data (), (int) n);
	}
	s_Stats.nBadSysEx = s_Asm.bad ();
}

}  // namespace link1
