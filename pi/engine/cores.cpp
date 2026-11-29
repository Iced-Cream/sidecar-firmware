// pi/engine/cores.cpp - cores.h. Nothing renders: cores 1 and 2 start and sleep; core 3 runs the control loop - the
// Rytm's MIDI bytes into the host link's router (core/generic: the hello, the clock, the screen, STORE, the card browse), the USB-A MIDI devices (core/devmidi), the console's
// commands, the generic tick (the remote screen), the pairing code's popup and the card's idle saves. The audio
// return's processor slots run on core 0 in the OUT fill (audio_return.h).
#include "cores.h"
#include "crumb.h"

#include <circle/logger.h>
#include <circle/synchronize.h>
#include <circle/util.h>

#include "bridge.h"
#include "devfwd.h"
#include "idlewait.h"
#include "link1.h"
#include "midi_in.h"
#include "paircode_pi.h"
#include "shared.h"
#include "stor_pi.h"

static const char From[] = "cores";

static inline u64 Ticks (void)
{
	u64 t;
	asm volatile ("isb; mrs %0, cntpct_el0" : "=r" (t) :: "memory");
	return t;
}
static inline u64 TickRate (void)
{
	u64 f;
	asm volatile ("mrs %0, cntfrq_el0" : "=r" (f));
	return f;
}

static volatile u64 s_nBusy[4];
static volatile u64 s_nSleep[4];
static volatile unsigned s_nWakes[4];
static volatile boolean s_bIdleWfe = TRUE;
static volatile unsigned s_nMaxPass, s_nMidiBytes, s_nNotes;
static u64 s_nLastTake;
static unsigned s_nTarget = 96;			// the links' FIFO target: kept for /status (no FIFO is filled here)
static volatile boolean s_bTargetFixed = FALSE;
static volatile boolean s_bPoll;

// The SysEx messages from the Rytm that took core 3 over 1 ms
static volatile unsigned s_SlowSx[CEngineCores::kSlowSx][4], s_nSlowSx;
unsigned CEngineCores::SlowSysex (TSlowSx *p)
{
	unsigned n = s_nSlowSx, k = n < kSlowSx ? n : kSlowSx;
	for (unsigned i = 0; i < k; i++)
	{
		const volatile unsigned *r = s_SlowSx[(n - k + i) % kSlowSx];
		p[i].cmd = r[0], p[i].arg = r[1], p[i].len = r[2], p[i].us = r[3];
	}
	return k;
}

static void FromRytm (const u8 *pData, int nLength)
{
	u64 t0 = Ticks ();
	bridge::sysex (pData, nLength);
	unsigned nUs = (unsigned) ((Ticks () - t0) * 1000000 / TickRate ());
	if (nUs > 1000)
	{
		volatile unsigned *r = s_SlowSx[s_nSlowSx % CEngineCores::kSlowSx];
		r[0] = nLength > 4 ? pData[4] : 0, r[1] = nLength > 5 ? pData[5] : 0, r[2] = (unsigned) nLength, r[3] = nUs;
		s_nSlowSx++;
	}
}
// The Rytm's channel messages: counted for the stats line (nothing in this engine plays them)
static void OnChannel (u8 s, u8 a, u8 b)
{
	if ((s & 0xF0) == 0x90 && b) s_nNotes++;
}
// A box's realtime bytes, transport t's (0 the host link's g_MidiIn, 1 the second box's, link1.h), each on the clock of the box it
// belongs to (S6, #48, decided 2026-11-26): the slot transport t carries now (bridge::transport_slot), then the storage bench's
// wait, which holds while any box plays (a box that stops or leaves clears its own: bridge::on_slot_left). Counted per
// transport for /status "realtime" (CK1: whether a box's clock reaches the Pi at all). Then (S8f) onto that slot's MIDI clock
// (core/clock Clock::realtime, the voice graphs' CLFO) and through S8b's USB-A rule 3 (bridge::box_realtime): what goes to
// the USB-A devices is queued for core 0's USB-A loop (UsbaRealtime, kernel.cpp DevMidiSend). The step clock (core/clock's
// 2C / 2D) is fed by each box's own reports (S8a), and a box's clock to the computer goes out with its MIDI (kernel.cpp, the
// routes of S4 #40)
static volatile CEngineCores::TRealtime s_Rt[2] = {{0, 0, 0, 0, 0, -1}, {0, 0, 0, 0, 0, -1}};
CEngineCores::TRealtime CEngineCores::Realtime (unsigned nTransport)
{
	TRealtime r = {0, 0, 0, 0, 0, -1};
	if (nTransport < 2)
	{
		const volatile TRealtime &v = s_Rt[nTransport];
		r.nClock = v.nClock, r.nStart = v.nStart, r.nStop = v.nStop, r.nSongPos = v.nSongPos, r.nNoSlot = v.nNoSlot;
		r.nSlot = v.nSlot;
	}
	return r;
}
static volatile unsigned s_nUsbaRtLost;	// realtime bytes for the USB-A devices lost: a full g_UsbaRealtime
static void UsbaRealtime (uint8_t s)
{
	if (!g_UsbaRealtime.push (s)) s_nUsbaRtLost++;
}
static void RealtimeIn (int nTransport, uint8_t s, uint16_t nSpp)
{
	const int nSlot = bridge::transport_slot (nTransport);
	if (nTransport >= 0 && nTransport < 2)
	{
		volatile CEngineCores::TRealtime &r = s_Rt[nTransport];
		if (nSlot < 0) r.nNoSlot++;
		else if (s == 0xF8) r.nClock++;
		else if (s == 0xFA || s == 0xFB) r.nStart++;
		else if (s == 0xFC) r.nStop++;
		else if (s == 0xF2) r.nSongPos++;
		r.nSlot = nSlot;
	}
	if (nSlot < 0) return;
	stor_pi::Transport (nSlot, s);
	bridge::box_realtime (nSlot, s, nSpp);
}
static void OnRealtime (uint8_t s, uint16_t spp) { RealtimeIn (0, s, spp); }
static MidiIn s_Midi (FromRytm, OnChannel, OnRealtime);
// The USB-A MIDI devices (core/devmidi.h): their messages from g_KeysIn (source, status, data; F4 a plug or unplug, its
// name in g_KeyNames), and what goes on to each box (S8b, devfwd.h): core/devmidi calls box slot n's forward, which
// queues one USB MIDI event packet to the transport carrying that slot now - transport 0 (the host link) into
// g_KeysToRytm (core 0's merge sends them between whole messages), transport 1 (the second box) into link1::Key (link1's
// Send, the same way). A full queue drops it; a slot no transport carries gets nothing (both counted per slot)
static volatile CEngineCores::TDevFwd s_DevFwd[devfwd::kTransports] = {{0, 0, 0, -1}, {0, 0, 0, -1}};
CEngineCores::TDevFwd CEngineCores::DevFwd (unsigned nSlot)
{
	TDevFwd r = {0, 0, 0, -1};
	if (nSlot < devfwd::kTransports)
	{
		const volatile TDevFwd &v = s_DevFwd[nSlot];
		r.nQueued = v.nQueued, r.nFull = v.nFull, r.nNoTransport = v.nNoTransport, r.nTransport = v.nTransport;
	}
	return r;
}
static void DevToSlot (int nSlot, u8 s, u8 a, u8 b)
{
	volatile CEngineCores::TDevFwd &c = s_DevFwd[nSlot];
	const int t = devfwd::transport_of (nSlot, bridge::transport_slot);
	c.nTransport = t;
	if (t < 0) { c.nNoTransport++; return; }
	const u32 w = devfwd::packet (s, a, b);
	const bool ok = t == 0 ? g_KeysToRytm.push (w) : link1::Key (w);
	if (ok) c.nQueued++;
	else c.nFull++;
}
static void DevToSlot0 (u8 s, u8 a, u8 b) { DevToSlot (0, s, a, b); }
static void DevToSlot1 (u8 s, u8 a, u8 b) { DevToSlot (1, s, a, b); }
static void DevIn (u32 w)
{
	int src = (int) (w >> 24);
	u8 s = (u8) (w >> 16), a = (u8) (w >> 8), b = (u8) w;
	if (s == 0xF4) bridge::devmidi_plugged (src, a != 0, src < 4 ? g_KeyNames[src] : "");
	else bridge::devmidi (src, s, a, b);
}

static volatile CEngineCores::TStall s_Stall;
CEngineCores::TStall CEngineCores::Stall (void)
{
	TStall s;
	for (unsigned i = 0; i < sizeof s / sizeof (unsigned); i++) ((unsigned *) &s)[i] = ((volatile unsigned *) &s_Stall)[i];
	return s;
}
const char *CEngineCores::StallStep (void) { return ""; }
boolean CEngineCores::WaitPolled (void) { return s_bPoll; }
unsigned CEngineCores::Gaps (TGap *) { return 0; }

static inline void Wfe (unsigned nCore)
{
	u64 t = Ticks ();
	asm volatile ("wfe");
	s_nSleep[nCore] += Ticks () - t;
	s_nWakes[nCore]++;
}
void CEngineCores::Sleep (void)
{
	u64 t = Ticks ();
	idlewait::nap ([] { asm volatile ("sevl"); }, [] { asm volatile ("wfe"); });
	s_nSleep[0] += Ticks () - t;
	s_nWakes[0]++;
}
void CEngineCores::SetIdleWfe (boolean bOn) { s_bIdleWfe = bOn; }
boolean CEngineCores::IdleWfe (void) { return s_bIdleWfe; }

void CEngineCores::EventStream (void)
{
	u64 nKctl;
	asm volatile ("mrs %0, cntkctl_el1" : "=r" (nKctl));
	nKctl = (nKctl & ~(u64) 0xF0) | (12 << 4) | (1 << 2);	// an event every 8192 ticks (152 us), EVNTEN
	asm volatile ("msr cntkctl_el1, %0; isb" : : "r" (nKctl));
}

static unsigned ClampTarget (unsigned n) { return n < 24 ? 24 : n > 1024 ? 1024 : n; }
void CEngineCores::Configure (unsigned nFifoTarget)
{
	s_nTarget = ClampTarget (nFifoTarget);
	if (s_nLastTake == 0) s_nLastTake = Ticks ();
}
unsigned CEngineCores::FifoTarget (void) { return s_nTarget; }
void CEngineCores::LinkFifoTarget (unsigned n) { if (!s_bTargetFixed) s_nTarget = ClampTarget (n); }
void CEngineCores::FixFifoTarget (void) { s_bTargetFixed = TRUE; }

void CEngineCores::Run (unsigned nCore)
{
	if (nCore == 1 || nCore == 2) Worker (nCore);
	else if (nCore == 3) Control ();
}

// Cores 1 and 2: nothing to render in this engine. They sleep in wfe (woken by the other cores' events, at once
// asleep again), so a processor slot that needs a core of its own can be given one later.
void CEngineCores::Worker (unsigned nCore)
{
	CLogger::Get ()->Write (From, LogNotice, "core %u up: idle (the generic engine renders no voices)", nCore);
	for (;;)
	{
		crumb::BeatEnter (nCore, 201);
		Wfe (nCore);
	}
}

void CEngineCores::Control (void)
{
	EventStream ();		// the wfe below never sleeps longer than 152 us
	CLogger::Get ()->Write (From, LogNotice, "core 3 up: control (the host link's generic services)");
	bridge::devmidi_set_forward (0, DevToSlot0);	// every box slot its own forward (S8b): two boxes hear the same stream
	bridge::devmidi_set_forward (1, DevToSlot1);
	bridge::usba_realtime_out (UsbaRealtime);	// S8b rule 3's bytes, before the first box_realtime (this loop's)
	u64 nPrevT0 = 0;
	unsigned nSec[6] = {};
	for (;;)
	{
		u64 t0 = Ticks ();
		crumb::Beat (3);
		crumb::Enter (100);
		{	// the longest gap between two passes, blamed on the last pass's sections (midi, -, cmds, tick, -, idle)
			unsigned nGap = nPrevT0 ? (unsigned) ((t0 - nPrevT0) * 1000000 / TickRate ()) : 0;
			if (nGap > 2000) s_Stall.gaps_over_2ms++;
			if (nGap > s_Stall.gap_us)
			{
				s_Stall.gap_us = nGap;
				for (unsigned i = 0; i < 6; i++) s_Stall.sec_us[i] = nSec[i];
			}
			nPrevT0 = t0;
			for (unsigned i = 0; i < 6; i++) nSec[i] = 0;
		}
		u64 tS = t0;
		auto Mark = [&] (unsigned i) { u64 t = Ticks (); nSec[i] = (unsigned) ((t - tS) * 1000000 / TickRate ()); tS = t; crumb::Enter (101 + i); };
		boolean bWorked = FALSE;
		u8 b;
		while (g_MidiIn.pop (&b))
		{
			s_Midi.Feed (b);
			s_nMidiBytes++;
			bWorked = TRUE;
		}
		link1::Poll (RealtimeIn);	// the second box's messages, as its slot's (link1.h); its clock as its own box's
		Mark (0);
		u32 nKey;
		while (g_KeysIn.pop (&nKey))
		{
			DevIn (nKey);
			bWorked = TRUE;
		}
		while (g_UsbCNotes.pop (&nKey))		// the computer's notes per USB-C port, to that box's note routes (S8l)
		{
			bridge::usbc_note ((int) (nKey >> 24), (u8) (nKey >> 16), (u8) (nKey >> 8), (u8) nKey);
			bWorked = TRUE;
		}
		Mark (1);
		TCmd Cmd;
		while (g_Cmds.pop (&Cmd))
		{
			Command (Cmd.text);
			bWorked = TRUE;
		}
		Mark (2);
		if (g_bRytmGone) { g_bRytmGone = false; bridge::rytm_gone (); }
		if (g_bRytmResync) { g_bRytmResync = false; bridge::rytm_resync (); }
		bridge::tick ();
		// the pairing code on the Rytm's screen when it was asked for (paircode_pi.h): the screen is this core's
		char PairLine[24];
		static uint32_t s_nHellos = 0;			// a new hello (a connect): the code on the Rytm again
		if (bridge::rytm_hellos () != s_nHellos)
		{
			s_nHellos = bridge::rytm_hellos ();
			paircode_pi::RytmHello ();
		}
		if (paircode_pi::TakeHide ()) bridge::pair_popup_end ();
		if (paircode_pi::TakeShow (PairLine, sizeof PairLine))
		{
			if (bridge::pair_popup (PairLine)) paircode_pi::ShowDone ();
			else if (bridge::rytm_greeted ()) paircode_pi::ShowFailed ();
			memset (PairLine, 0, sizeof PairLine);
		}
		Mark (3);
		Mark (4);
		if (bridge::idle_save ()) bWorked = TRUE;
		Mark (5);
		if (bWorked)
		{
			u64 dt = Ticks () - t0;
			s_nBusy[3] += dt;
			unsigned nUs = (unsigned) (dt * 1000000 / TickRate ());
			if (nUs > s_nMaxPass) s_nMaxPass = nUs;
		}
		else if (s_bPoll) for (u64 u = Ticks (); Ticks () - u < TickRate () / 20000;) {}
		else Wfe (3);			// woken by a MIDI byte or a command (sev), or the event stream
	}
}

// The console's ':' commands, run here (the core's services are this core's)
void CEngineCores::Command (const char *p)
{
	CLogger *L = CLogger::Get ();
	if (bridge::box_command (p, [] (void *c, const char *q) { static_cast<CEngineCores *> (c)->Command (q); }, this))	// box=S:<command>: in that box's slot
		return;
	char Out[480];			// the longest: route's points, dsp? (the library)
	if (bridge::generic_command (p, Out, sizeof Out)) L->Write (From, LogNotice, "%s", Out);
	else if (strncmp (p, "fifo=", 5) == 0)
	{
		Configure (atoi (p + 5));
		s_bTargetFixed = TRUE;
		L->Write (From, LogNotice, "fifo target %u frames (the TCP link's pacing)", s_nTarget);
	}
	else if (strncmp (p, "ctlwait=", 8) == 0)
	{
		s_bPoll = strcmp (p + 8, "poll") == 0;
		L->Write (From, LogNotice, "control loop waits by %s", s_bPoll ? "polling" : "wfe");
	}
	else if (strncmp (p, "idlewfe=", 8) == 0)
	{
		s_bIdleWfe = p[8] != '0';
		L->Write (From, LogNotice, "idle wfe %s", s_bIdleWfe ? "on" : "off");
	}
	else L->Write (From, LogWarning, "unknown command \"%s\" (gen, clock, kv, route, proc, dsp, dsp?, code, samples, rui, rui=on|off, usba, usba=thru|off, browse, fifo=, ctlwait=, idlewfe=)", p);
}

void CEngineCores::TakeStats (TStats *s)
{
	memset (s, 0, sizeof *s);
	u64 now = Ticks ();
	s->nTicks = now > s_nLastTake ? now - s_nLastTake : 1;
	s_nLastTake = now;
	for (int c = 0; c < 4; c++)
	{
		s->nBusy[c] = s_nBusy[c], s_nBusy[c] = 0;
		s->nSleep[c] = s_nSleep[c], s_nSleep[c] = 0;
		s->nWakes[c] = s_nWakes[c], s_nWakes[c] = 0;
	}
	s->nMaxPassUs = s_nMaxPass; s_nMaxPass = 0;
	s->nMidiBytes = s_nMidiBytes; s_nMidiBytes = 0;
	s->nSysEx = s_Midi.SysExCount ();
	s->nNotes = s_nNotes; s_nNotes = 0;
}
