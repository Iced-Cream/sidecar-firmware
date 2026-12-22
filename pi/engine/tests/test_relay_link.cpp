// pi/engine/tests/test_relay_link.cpp - the Teensy relay leaves its computer when the Pi goes silent (link_watch in
// teensy/mirror_relay/relay.cpp, docs/teensy-mirror.md): make build/test_relay_link
//
// The firmware's own relay.cpp, on a made-up USB driver (the ci_ functions below) and a clock of the test's. What this
// cannot show: that the controller reports the Pi's polls as NAKs, and what a dead hub does to the wire.
#include "../../../teensy/mirror_relay/relay.cpp"
#include "check.h"

#include <sys/mman.h>
#include <vector>

uint32_t g_millis = 1000;
extern "C" { volatile uint8_t usb_configuration; }

// ---- the driver: what relay.cpp asks of ci_dev.cpp ----
static uint32_t Naks[2];
static bool OnBus[2];
static unsigned Shows;			// times USB2 went onto the bus
static std::vector<Event> Sent;		// events queued to the Pi
static ci_td *EvTd[2];
static bool Stalled;
static int Idx (ci_dev *d) { return d == &P; }

void ci_init (ci_dev *d, uintptr_t base, ci_qh *qh) { memset (d, 0, sizeof *d); d->base = base; d->qh = qh; }
void ci_run (ci_dev *d, bool on) { if (d == &P && on && !OnBus[1]) Shows++; OnBus[Idx (d)] = on; }
void ci_isr (ci_dev *) {}
bool ci_high_speed (ci_dev *) { return true; }
void ci_ep_open (ci_dev *d, uint8_t a, uint8_t type, uint16_t mps, ci_done_fn done) { d->ep[a & 7][a >> 7] = {done, mps, type, 1}; }
void ci_ep_close_all (ci_dev *d) { for (unsigned n = 1; n < 8; n++) d->ep[n][0].open = d->ep[n][1].open = 0; }
void ci_queue (ci_dev *d, uint8_t a, ci_td *t, void *buf, uint32_t)
{
	if (d != &L || a != kEvEp) return;
	Event e;
	memcpy (&e, buf, sizeof e);
	Sent.push_back (e);
	EvTd[t->param] = t;
}
uint32_t ci_queued (ci_dev *, uint8_t) { return 1; }
void ci_sof_irq (ci_dev *, bool) {}
void ci_ep_flush (ci_dev *, uint8_t) {}
bool ci_nak_take (ci_dev *d, uint8_t a) { uint32_t b = ci_nak_bit (a); bool n = Naks[Idx (d)] & b; Naks[Idx (d)] &= ~b; return n; }
uint32_t ci_naks_take (ci_dev *d) { uint32_t n = Naks[Idx (d)]; Naks[Idx (d)] = 0; return n; }
void ci_stall (ci_dev *, uint8_t, bool) {}
bool ci_stalled (ci_dev *, uint8_t) { return false; }
void ci_reset_toggle (ci_dev *, uint8_t) {}
void ci_ep0_reply (ci_dev *, const void *, uint32_t, uint16_t) {}
void ci_ep0_status_in (ci_dev *) {}
static void (*Rx) (ci_dev *, uint32_t);
void ci_ep0_recv (ci_dev *, void *, uint32_t, void (*cb) (ci_dev *, uint32_t)) { Rx = cb; }
void ci_ep0_stall (ci_dev *) { Stalled = true; }
void ci_set_address (ci_dev *, uint8_t) {}

// ---- the Pi ----
static void Ask (uint8_t type, uint8_t req, uint16_t v, const std::vector<uint8_t> &data = {})
{
	const uint8_t s[8] = {type, req, (uint8_t) v, (uint8_t) (v >> 8), 0, 0, (uint8_t) data.size (), (uint8_t) (data.size () >> 8)};
	Stalled = false;
	L.traffic++;
	l_setup_fn (&L, s);
	if (!data.empty ()) { memcpy (l_ep0, data.data (), data.size ()); Rx (&L, (uint32_t) data.size ()); }
	CHECK (!Stalled);
}
enum Poll { kNothing, kEvents, kOther };	// what the Pi's controller polls meanwhile
static void Run (uint32_t ms, Poll how)
{
	for (; ms; ms--)
	{
		g_millis++;
		if (how == kEvents)
		{
			Naks[0] |= ci_nak_bit (kEvEp);
			for (auto &t : EvTd) if (t) { ci_td *x = t; t = 0; L.traffic++; ev_done (&L, kEvEp, x, 16, 0); }
		}
		if (how == kOther) Naks[0] |= ci_nak_bit (kAudioToPiEp);
		relay_poll ();
	}
}
static unsigned Count (uint8_t type, uint8_t a) { unsigned n = 0; for (auto &e : Sent) n += e.type == type && e.a == a; return n; }

static std::vector<uint8_t> Dev () { std::vector<uint8_t> d (18); d[0] = 18, d[1] = 1, d[7] = 64; return d; }
static std::vector<uint8_t> Cfg ()
{
	std::vector<uint8_t> c;
	auto D = [&] (std::initializer_list<int> b) { for (int x : b) c.push_back ((uint8_t) x); };
	D ({9, 2, 0, 0, 3, 1, 0, 0xC0, 0});
	D ({9, 4, 0, 0, 0, 0xFF, 0, 0, 0});
	D ({9, 4, 1, 0, 0, 0xFF, 0, 0, 0});
	D ({9, 4, 1, 1, 1, 0xFF, 0, 0, 0});
	D ({7, 5, 0x83, 3, 0, 1, 1});
	D ({9, 4, 2, 0, 0, 0xFF, 0, 0, 0});
	D ({9, 4, 2, 1, 1, 0xFF, 0, 0, 0});
	D ({7, 5, 0x03, 3, 0, 1, 1});
	c[2] = (uint8_t) c.size ();
	return c;
}
static void Show ()
{
	Ask (0x40, kReqConnect, 0);
	Ask (0x40, kReqSetDevice, 0, Dev ());
	Ask (0x40, kReqSetConfig, 0, Cfg ());
	Ask (0x40, kReqConnect, 1);
	Run (400, kEvents);
	CHECK (OnBus[1]);
	const uint8_t set[8] = {0, 9, 1, 0, 0, 0, 0, 0};
	p_setup (&P, set);
	CHECK (relay_shown ());
}
static void Lose () { Run (kLinkSilentMs + 5, kNothing); CHECK (!OnBus[1] && !shown && link_lost); }

int main ()
{
	// the one register relay.cpp names by its address
	CHECK (mmap ((void *) 0x400D8000, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED);
	static_assert (sizeof (Stats) <= sizeof l_ep0 && sizeof (Stats) <= 576, "Stats fits the answer here and the Pi's buffer");

	relay_begin ();
	Run (10000, kNothing);			// no link yet: nothing to leave
	CHECK (st.link_silent == 0 && !OnBus[1]);
	Ask (0x00, 9, 1);
	Run (10000, kNothing);			// linked, no box shown
	CHECK (st.link_silent == 0);

	// a box shown while the Pi only polls stays shown, whichever pipe it polls
	Show ();
	Run (60000, kEvents);
	Run (60000, kOther);
	CHECK (OnBus[1] && st.link_silent == 0);
	for (int i = 0; i < 20; i++) { Run (kLinkSilentMs - 100, kNothing); Ask (0xC0, kReqStats, 0); }	// or only asks
	CHECK (OnBus[1] && st.link_silent == 0);

	// silence just short of the limit, then past it
	Run (kLinkSilentMs - 5, kNothing);
	CHECK (OnBus[1]);
	Sent.clear ();
	Run (10, kNothing);
	CHECK (!OnBus[1] && !relay_shown () && !relay_link_up () && st.link_silent == 1 && st.shown == 0);
	Run (60000, kNothing);
	CHECK (!OnBus[1] && st.link_silent == 1);	// once

	// the Pi back without a reset of the link: told that its computer went, then the box is shown again, once
	unsigned shows = Shows;
	Run (kLinkBackMs - 100, kEvents);
	CHECK (!OnBus[1] && Count (kEvBus, kBusOff) == 1);
	Run (200, kEvents);
	CHECK (OnBus[1] && Shows == shows + 1 && st.link_back == 1);
	Run (5000, kEvents);
	CHECK (Shows == shows + 1 && Count (kEvHello, kVersion >> 8) == 1);

	// a link that comes and goes, or one whose events nobody takes, does not bring the box back
	Lose ();
	for (int i = 0; i < 20; i++) { Run (kLinkBackMs - 100, kEvents); Run (kLinkPollGapMs + 50, kNothing); }
	Run (10000, kOther);
	CHECK (!OnBus[1]);

	// the Pi's own word goes first: 0 while lost, and the box stays off
	Ask (0x40, kReqConnect, 0);
	Run (10000, kEvents);
	CHECK (!OnBus[1] && !link_lost);

	// a new upload while lost, and a show: once, by the Pi
	Show ();
	Lose ();
	shows = Shows;
	Ask (0x40, kReqSetDevice, 0, Dev ());
	Run (5000, kEvents);
	CHECK (!OnBus[1]);			// half uploaded: not shown
	Show ();
	CHECK (Shows == shows + 1);

	// a reset of the link while lost: the box is forgotten, as before
	Lose ();
	l_reset (&L);
	Ask (0x00, 9, 1);
	Run (10000, kEvents);
	CHECK (!OnBus[1] && !link_lost && !have_dev);

	// silence between the Pi's "show" and the bus
	Show ();
	Ask (0x40, kReqConnect, 1);		// off, and due 300 ms later
	CHECK (connect_due && !OnBus[1]);
	g_millis += 100;
	Run (100, kNothing);
	CHECK (!OnBus[1]);
	Run (kLinkSilentMs, kNothing);
	CHECK (!OnBus[1] && link_lost);

	// the clock's wrap
	Show ();
	g_millis = 0xFFFFFF00u;
	Run (5000, kEvents);
	CHECK (OnBus[1] && !link_lost);
	g_millis = 0xFFFFFF00u;
	Run (1, kEvents);
	Lose ();
	Run (kLinkBackMs + 400, kEvents);
	CHECK (OnBus[1]);
	puts ("relay link watch OK");
}
