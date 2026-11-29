// pi/engine/ws_session.h - one /ws connection's protocol (docs/web-ws.md): the hello, the requests (auth, sub, unsub,
// cmd, ping) and their replies, the pushes of the subscribed topics, and the flow control that keeps a slow client
// from piling data up on the Pi. Topics are one per Pi ("status", "log", "boxes") or one per box slot ("box@0",
// "clock@1": port plan S8i, every per-box topic for both slots alike). Portable, header only, no allocation: the frames are ws_frame.h's, the device is
// behind Host's callbacks (web_ws.cpp on the Pi, tests/test_ws.cpp on the Mac).
//
// Flow control: every push carries a seq; the client acks the highest seq it has handled ({"type":"ack","seq":N}).
// At most kWindow pushes are unacked at a time; while the window is full nothing is built or sent, and when it opens
// the topic's newest state goes out - older states are never queued (coalesced, counted in Stats). So a client that
// stalls costs the Pi nothing but the open socket, and Circle's TCP queue (which MSG_DONTWAIT never refuses) holds at
// most kWindow pushes per client. Replies to requests are not windowed: the rate limit bounds them.
#ifndef _ws_session_h
#define _ws_session_h

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ws_json.h"

namespace wsproto {

static const unsigned kProto = 2;		// the protocol's version: a client refuses a major it does not know (2: the
						// generic engine's topics, per box; the voice line's 1 had levels, seq, voices...)
static const unsigned kSlots = 2;		// box slots (core/device/device.h kLinks): a per-box topic has one instance each
static const unsigned kWindow = 4;		// unacked pushes per connection
static const unsigned kMinMs = 250;		// the status topic's fastest push interval a client can ask for
static const unsigned kDefaultMs = 1000;	// ... and the one it gets without asking (the old page polls /status at 1 s)
static const unsigned kMaxMs = 10000;		// the slowest of any topic
static const unsigned kMaxMsg = 4096;		// the longest message a client may send (ws_frame.h's Parser size)
static const unsigned kTokenMax = 64;		// a pairing session token (paircode.h: kTokenHex)
static const unsigned kCmdMax = 200;		// a console command, as /cmd's (web.cpp)
static const unsigned kBurst = 20;		// requests at once; then one per kRefillMs
static const unsigned kRefillMs = 50;		// (20 requests a second, sustained)
static const unsigned kMaxBad = 10;		// malformed messages before the connection is closed (1008)
static const unsigned kMaxAuthFail = 5;		// wrong tokens before the connection is closed (1008)
static const unsigned kSoonMs = 40;		// a command was taken (here, by /cmd or by another browser): the status goes
static const unsigned kSoonAgainMs = 250;	// out this soon, and once more this much later (a change the engine applies a
						// little after the command); each only if it changed, as any push

// The topics (docs/web-ws.md "Topics"). A build serves the ones its Host's mask names (the hello lists them). A
// per-box topic is named "<topic>@<slot>" on the wire ("clock@1"); its bare name in a sub means every slot.
// New topics go at the end (before kTopics), with their name, rate and kPerBox entry.
enum Topic { kStatus, kLog, kBoxList, kBox, kClock, kMods, kTopics };
static const char *const kTopicName[kTopics] = {"status", "log", "boxes", "box", "clock", "mods"};
static const bool kPerBox[kTopics] = {false, false, false, true, true, true};
struct Rate { unsigned min, def, gap; };	// ms: the fastest a client may ask, the default, the longest silence for an unchanged topic
static const Rate kRate[kTopics] = {
	{kMinMs, kDefaultMs, kMaxMs},	// status: /status, one per Pi
	{250, 500, 10000},		// log: the console log's new bytes (as GET /log), one per Pi
	{250, 1000, 10000},		// boxes: which box holds each slot (pushed when it changed)
	{250, 1000, 10000},		// box@S: that slot's /status "boxes" entry (pushed when it changed)
	{33, 100, 1000},		// clock@S: that slot's clock (transport, pattern, tempo, ticks)
	{250, 1000, 10000},		// mods@S: the web bundles that slot's mods shipped (core/webmods, S8j; pushed when it changed)
};
// Names the protocol reserves for later topics: a sub to one of them is answered as "later", not "unknown", so a
// client can tell a newer server from a typo. None now ("mods", reserved by S8i, is served since S8j); null ends it.
static const char *const kLater[] = {0};

struct Host
{
	void *param;
	// one text message to the client; false: the connection failed (the session stops sending)
	bool (*send) (void *param, const char *p, size_t n);
	// the pairing gate's check of a session token (paircode.h's Gate::check)
	bool (*token_ok) (void *param, const char *tok);
	// a topic's payload (a JSON value, "{...}") into pOut, at most max bytes; its length, 0 if it does not fit. box: the
	// slot for a per-box topic (0..kSlots-1), -1 for a topic that is one per Pi
	size_t (*build) (void *param, Topic t, int box, char *pOut, size_t max);
	// a console command, as POST /cmd runs it (its refusals included); 0 = taken, else why it was refused. box: the
	// request's payload.box (the device runs it as "box=<box>:<c>"), -1 when it named none
	const char *(*command) (void *param, const char *c, int box);
	const char *version;			// the firmware's, for the hello ("0.4.2")
	// false while the connection's send queue is too full for a push (the client stopped reading although it acks):
	// the push waits, as when the window is full. 0: always room
	bool (*can_push) (void *param);
	unsigned topics;			// the topics served: bit (1 << Topic); 0 = status only
	// how many commands the device has taken so far (any connection, /cmd included): a change pushes the status
	// soon (kSoonMs) instead of at the next interval, so a page shows its own click at once. 0: only the interval
	unsigned (*changes) (void *param);
	// may this connection see topic t (box: its slot, -1 one per Pi)? false: a sub to it is answered under "denied" and
	// nothing is pushed. 0: every topic. The connection's scope (S8j: a mod's page sees only its own box) is the device's
	bool (*allow) (void *param, Topic t, int box);
};

struct Stats
{
	uint32_t requests = 0, pushes = 0, coalesced = 0, unchanged = 0, bad = 0, refused = 0;
};

// A message being written into a fixed buffer; ok false once anything did not fit
struct Writer
{
	char *p;
	size_t n, max;
	bool ok;
	Writer (char *b, size_t m) : p (b), n (0), max (m), ok (m > 0) { if (ok) p[0] = 0; }
	Writer &s (const char *t)
	{
		size_t k = strlen (t);
		if (!ok || n + k >= max) { ok = false; return *this; }
		memcpy (p + n, t, k);
		n += k;
		p[n] = 0;
		return *this;
	}
	Writer &u (uint32_t v)
	{
		char b[12];
		int i = 11;
		b[i] = 0;
		do { b[--i] = (char) ('0' + v % 10); v /= 10; } while (v);
		return s (b + i);
	}
	Writer &str (const char *t)		// a JSON string, quoted and escaped
	{
		char e[256];
		wsjson::escape (t ? t : "", e, sizeof e);
		return s ("\"").s (e).s ("\"");
	}
};

class Session
{
public:
	// pOut: the buffer every outgoing message is written into (a status push needs the status's size + 80)
	Session (const Host &h, char *pOut, size_t nOut) : m_Host (h), m_pOut (pOut), m_nOut (nOut)
	{
		memset (m_Tok, 0, sizeof m_Tok);
		for (unsigned t = 0; t < kTopics; t++)
			for (unsigned b = 0; b < kSlots; b++)
			{ m_Sub[t][b] = false; m_Ms[t][b] = kRate[t].def; m_At[t][b] = 0; m_Sent[t][b] = 0; m_Hash[t][b] = 0; m_bSent[t][b] = false; }
	}
	~Session () { wipe (); }

	// the connection is up: the hello
	void open (uint32_t now)
	{
		m_Bucket = kBurst;
		m_RefillAt = now;
		Writer w (m_pOut, m_nOut);
		w.s ("{\"type\":\"hello\",\"payload\":{\"proto\":").u (kProto).s (",\"server\":\"sidecar\",\"version\":")
		 .str (m_Host.version).s (",\"topics\":[");
		unsigned k = 0;
		char Name[24];
		for (unsigned t = 0; t < kTopics; t++)		// every instance: "status", "box@0", "box@1"...
			if (served ((Topic) t))
				for (unsigned b = 0; b < (kPerBox[t] ? kSlots : 1); b++) w.s (k++ ? "," : "").str (name ((Topic) t, kPerBox[t] ? (int) b : -1, Name));
		w.s ("],\"later\":[");
		k = 0;
		for (unsigned t = 0; t < kTopics; t++) if (!served ((Topic) t)) w.s (k++ ? "," : "").str (kTopicName[t]);
		for (unsigned i = 0; i < sizeof kLater / sizeof kLater[0] && kLater[i]; i++) w.s (k++ ? "," : "").str (kLater[i]);
		w.s ("],\"slots\":").u (kSlots).s (",\"perBox\":[");
		k = 0;
		for (unsigned t = 0; t < kTopics; t++) if (served ((Topic) t) && kPerBox[t]) w.s (k++ ? "," : "").str (kTopicName[t]);
		w.s ("],\"caps\":[\"auth\",\"sub\",\"unsub\",\"cmd\",\"ping\",\"ack\"],\"auth\":\"token\",\"window\":").u (kWindow)
		 .s (",\"maxMsg\":").u (kMaxMsg).s (",\"minMs\":").u (kMinMs).s (",\"maxMs\":").u (kMaxMs).s (",\"rates\":{");
		k = 0;
		for (unsigned t = 0; t < kTopics; t++)		// per topic (its bare name, for every slot): [fastest, default] in ms
			if (served ((Topic) t)) w.s (k++ ? "," : "").str (kTopicName[t]).s (":[").u (kRate[t].min).s (",").u (kRate[t].def).s ("]");
		w.s ("}}}");
		out (w);
	}

	// One whole text message from the client; 0, or the close code the connection must end with
	uint16_t message (const char *p, size_t n, uint32_t now)
	{
		if (m_bDead) return 1011;
		m_Stats.requests++;
		if (!wsjson::valid_object (p, n)) return bad (0, 400, "not a JSON object");
		char Type[16];
		wsjson::Span sp;
		if (!wsjson::find (p, n, "type", &sp) || !wsjson::str (sp, Type, sizeof Type)) return bad (0, 400, "no type");
		if (strcmp (Type, "ack") == 0)			// not a request: no id, no reply, not rate-limited
		{
			uint32_t seq;
			if (!wsjson::find (p, n, "seq", &sp) || !wsjson::u32 (sp, &seq)) return bad (0, 400, "ack: no seq");
			if (seq > m_Seq) return bad (0, 400, "ack: a seq not sent yet");
			if (seq > m_Acked) m_Acked = seq;
			return 0;
		}
		uint32_t id;
		if (!wsjson::find (p, n, "id", &sp) || !wsjson::u32 (sp, &id)) return bad (0, 400, "a request needs an id");
		refill (now);
		if (m_Bucket == 0) { m_Stats.refused++; error (id, 429, "too many requests"); return 0; }
		m_Bucket--;
		if (strcmp (Type, "ping") == 0)
		{
			Writer w (m_pOut, m_nOut);
			w.s ("{\"type\":\"reply\",\"id\":").u (id).s (",\"ok\":true,\"payload\":{\"t\":").u (now).s ("}}");
			out (w);
			return 0;
		}
		if (strcmp (Type, "auth") == 0) return auth (p, n, id);
		if (strcmp (Type, "sub") == 0 || strcmp (Type, "unsub") == 0) return sub (p, n, id, Type[0] == 's');
		if (strcmp (Type, "cmd") == 0) return cmd (p, n, id);
		return bad (id, 404, "unknown type");
	}

	// Pushes whatever is due (call it every few ms)
	void tick (uint32_t now)
	{
		if (m_bDead) return;
		if (m_Host.changes)
		{
			unsigned c = m_Host.changes (m_Host.param);
			if (!m_bChangesKnown) { m_bChangesKnown = true; m_nChanges = c; }
			else if (c != m_nChanges) { m_nChanges = c; m_nSoon = 2; m_SoonAt = now + kSoonMs; }
		}
		for (unsigned t = 0; t < kTopics; t++)
			for (unsigned b = 0; b < (kPerBox[t] ? kSlots : 1); b++)
			{
				bool bSoon = t == kStatus && m_nSoon != 0 && (int32_t) (now - m_SoonAt) >= 0;
				if (!m_Sub[t][b] || (!bSoon && m_bSent[t][b] && now - m_At[t][b] < m_Ms[t][b])) continue;
				if (m_Seq - m_Acked >= kWindow || (m_Host.can_push && !m_Host.can_push (m_Host.param)))	// the newest goes out once the client acks
				{
					if (!m_bWaiting) { m_bWaiting = true; m_Stats.coalesced++; }
					return;
				}
				m_bWaiting = false;
				push ((Topic) t, kPerBox[t] ? (int) b : -1, now);
				if (bSoon && --m_nSoon != 0) m_SoonAt = now + kSoonAgainMs;
			}
	}

	// A control frame from the client (a ping, which costs a pong): charged to the request bucket like a request;
	// false when it is empty - the caller drops the pong and closes on repeats (a flood would fill the send queue)
	bool control (uint32_t now)
	{
		refill (now);
		if (m_Bucket == 0) { m_Stats.refused++; return false; }
		m_Bucket--;
		return true;
	}

	bool authed () const { return m_bAuthed; }
	bool subscribed (Topic t, int box = -1) const { return m_Sub[t][box < 0 ? 0 : box]; }
	unsigned interval (Topic t, int box = -1) const { return m_Ms[t][box < 0 ? 0 : box]; }

	// "<topic>" or "<topic>@<slot>" into pOut (at least 24 bytes); pOut
	static const char *name (Topic t, int box, char *pOut)
	{
		strcpy (pOut, kTopicName[t]);
		if (box >= 0) { size_t n = strlen (pOut); pOut[n] = '@'; pOut[n + 1] = (char) ('0' + box); pOut[n + 2] = 0; }
		return pOut;
	}
	// A wire name: its topic, and *pBox the slot named after '@' (-1: none, the bare name); -1 for an unknown topic, a
	// slot out of range or an '@' on a topic that is one per Pi
	static int parse (const char *p, int *pBox)
	{
		*pBox = -1;
		const char *at = strchr (p, '@');
		size_t n = at ? (size_t) (at - p) : strlen (p);
		for (unsigned t = 0; t < kTopics; t++)
		{
			if (strlen (kTopicName[t]) != n || strncmp (p, kTopicName[t], n) != 0) continue;
			if (at == 0) return (int) t;
			if (!kPerBox[t] || at[1] < '0' || at[1] >= (char) ('0' + kSlots) || at[2] != 0) return -1;
			*pBox = at[1] - '0';
			return (int) t;
		}
		return -1;
	}
	uint32_t seq () const { return m_Seq; }
	uint32_t acked () const { return m_Acked; }
	bool dead () const { return m_bDead; }
	const Stats &stats () const { return m_Stats; }

private:
	void out (const Writer &w)
	{
		if (m_bDead) return;
		if (!w.ok) { m_bDead = true; return; }		// the buffer is too small for an answer: a bug, end it
		if (!m_Host.send (m_Host.param, w.p, w.n)) m_bDead = true;
	}
	void error (uint32_t id, unsigned code, const char *msg)
	{
		Writer w (m_pOut, m_nOut);
		if (id) w.s ("{\"type\":\"reply\",\"id\":").u (id).s (",\"ok\":false,\"error\":{\"code\":");
		else w.s ("{\"type\":\"error\",\"error\":{\"code\":");
		w.u (code).s (",\"msg\":").str (msg);
		if (code == 401) w.s (",\"pair\":true");
		w.s ("}}");
		out (w);
	}
	uint16_t bad (uint32_t id, unsigned code, const char *msg)
	{
		m_Stats.bad++;
		error (id, code, msg);
		return m_Stats.bad >= kMaxBad ? 1008 : 0;
	}
	void ok (uint32_t id, const char *payload)
	{
		Writer w (m_pOut, m_nOut);
		w.s ("{\"type\":\"reply\",\"id\":").u (id).s (",\"ok\":true,\"payload\":").s (payload).s ("}");
		out (w);
	}
	void refill (uint32_t now)
	{
		uint32_t n = (now - m_RefillAt) / kRefillMs;
		if (n == 0) return;
		m_RefillAt += n * kRefillMs;
		m_Bucket = m_Bucket + n > kBurst ? kBurst : m_Bucket + n;
	}
	void wipe () { memset (m_Tok, 0, sizeof m_Tok); m_bAuthed = false; }

	uint16_t auth (const char *p, size_t n, uint32_t id)
	{
		wsjson::Span sp;
		char Tok[kTokenMax + 2];
		bool bGot = wsjson::find (p, n, "payload.token", &sp) && wsjson::str (sp, Tok, sizeof Tok);
		if (bGot && m_Host.token_ok (m_Host.param, Tok))
		{
			memcpy (m_Tok, Tok, sizeof m_Tok);
			memset (Tok, 0, sizeof Tok);
			m_bAuthed = true;
			ok (id, "{\"paired\":true}");
			return 0;
		}
		memset (Tok, 0, sizeof Tok);
		wipe ();
		m_Stats.refused++;
		error (id, 401, "not paired: pair this browser first (the code is on the Rytm's screen)");
		return ++m_nAuthFail >= kMaxAuthFail ? 1008 : 0;
	}

	uint16_t sub (const char *p, size_t n, uint32_t id, bool bOn)
	{
		wsjson::Span sp, el;
		bool bList = wsjson::find (p, n, "payload.topics", &sp);
		if (bList && sp.p[0] != '[') return bad (id, 400, "topics: not an array");
		uint32_t ask = 0, ms = 0, msFirst = 0;		// ask 0: each topic's default; else clamped to each topic's range
		wsjson::Span sm;
		if (bOn && wsjson::find (p, n, "payload.ms", &sm) && !wsjson::u32 (sm, &ask)) return bad (id, 400, "ms: not an unsigned integer");
		if (bOn && !bList) return bad (id, 400, "sub: no topics");
		Writer ans (m_Ans, sizeof m_Ans), unk (m_Unk, sizeof m_Unk), lat (m_Lat, sizeof m_Lat), den (m_Den, sizeof m_Den);
		ans.s ("{\"topics\":[");
		size_t pos = 0;
		unsigned nOn = 0, nUnk = 0, nLat = 0, nDen = 0;
		while (bList && wsjson::next_elem (sp, &pos, &el))
		{
			char Name[24], One[24];
			if (!wsjson::str (el, Name, sizeof Name)) return bad (id, 400, "topics: not strings");
			int box;
			int t = parse (Name, &box);
			if (t < 0 || !served ((Topic) t))
			{
				if (t >= 0 || later (Name)) lat.s (nLat++ ? "," : "").str (Name);
				else unk.s (nUnk++ ? "," : "").str (Name);
				continue;
			}
			// a per-box topic's bare name: every slot; else the one named (or the topic's only instance)
			const int b0 = !kPerBox[t] ? -1 : box >= 0 ? box : 0, b1 = !kPerBox[t] ? -1 : box >= 0 ? box : (int) kSlots - 1;
			for (int b = b0; b <= b1; b++)
			{
				const unsigned i = b < 0 ? 0 : (unsigned) b;
				name ((Topic) t, b, One);
				if (bOn && m_Host.allow && !m_Host.allow (m_Host.param, (Topic) t, b)) { den.s (nDen++ ? "," : "").str (One); continue; }
				const Rate &r = kRate[t];
				ms = ask == 0 ? r.def : ask < r.min ? r.min : ask > kMaxMs ? kMaxMs : ask;
				if (nOn == 0) msFirst = ms;
				if (bOn && (!m_Sub[t][i] || m_Ms[t][i] != ms)) { m_bSent[t][i] = false; m_Hash[t][i] = 0; }	// send it now
				m_Sub[t][i] = bOn;
				if (bOn) m_Ms[t][i] = ms;
				ans.s (nOn++ ? "," : "").str (One);
			}
		}
		if (!bOn && !bList) for (unsigned t = 0; t < kTopics; t++) for (unsigned b = 0; b < kSlots; b++) m_Sub[t][b] = false;	// unsub with no list: all
		ans.s ("],\"later\":[").s (m_Lat).s ("],\"unknown\":[").s (m_Unk).s ("]");
		if (bOn) ans.s (",\"denied\":[").s (m_Den).s ("]");
		if (bOn && nOn) ans.s (",\"ms\":").u (msFirst);	// (the first topic's; each topic's range is in the hello)
		ans.s ("}");
		if (!ans.ok || !unk.ok || !lat.ok || !den.ok) return bad (id, 400, "topics: too many");
		ok (id, m_Ans);
		return 0;
	}

	uint16_t cmd (const char *p, size_t n, uint32_t id)
	{
		// the token is checked again: a session unpaired meanwhile (forget, revoke, a reboot of the gate) ends here
		if (!m_bAuthed || !m_Host.token_ok (m_Host.param, m_Tok))
		{
			wipe ();
			m_Stats.refused++;
			error (id, 401, "not paired: pair this browser first (the code is on the Rytm's screen)");
			return 0;
		}
		wsjson::Span sp;
		char Cmd[kCmdMax];
		if (!wsjson::find (p, n, "payload.c", &sp) || !wsjson::str (sp, Cmd, sizeof Cmd) || Cmd[0] == 0)
			return bad (id, 400, "cmd: no c (or longer than 199 bytes)");
		int box = -1;					// payload.box: the slot the command is for (the console's box=S:)
		if (wsjson::find (p, n, "payload.box", &sp))
		{
			uint32_t b;
			if (!wsjson::u32 (sp, &b) || b >= kSlots) { memset (Cmd, 0, sizeof Cmd); return bad (id, 400, "box: not a slot (0 or 1)"); }
			if (strncmp (Cmd, "box=", 4) == 0) { memset (Cmd, 0, sizeof Cmd); return bad (id, 400, "box: given twice (payload.box and box= in c)"); }
			box = (int) b;
		}
		const char *pWhy = m_Host.command (m_Host.param, Cmd, box);
		memset (Cmd, 0, sizeof Cmd);			// it may have been wifi=join with its key
		if (pWhy != 0) { m_Stats.refused++; error (id, 403, pWhy); return 0; }
		ok (id, "{}");
		return 0;
	}

	void push (Topic t, int box, uint32_t now)
	{
		const unsigned i = box < 0 ? 0 : (unsigned) box;
		char Name[24];
		Writer w (m_pOut, m_nOut);
		w.s ("{\"type\":\"pub\",\"topic\":").str (name (t, box, Name));
		if (box >= 0) w.s (",\"box\":").u ((uint32_t) box);
		w.s (",\"seq\":").u (m_Seq + 1).s (",\"payload\":");
		size_t nHead = w.n;
		size_t nBody = w.ok ? m_Host.build (m_Host.param, t, box, m_pOut + nHead, m_nOut > nHead + 2 ? m_nOut - nHead - 2 : 0) : 0;
		m_At[t][i] = now;
		if (nBody == 0) { error (0, 500, "a topic too large for the buffer (unsubscribed)"); m_Sub[t][i] = false; return; }
		w.n = nHead + nBody;
		uint32_t h = 2166136261u;			// FNV-1a of the body: unchanged -> nothing sent
		for (size_t k = nHead; k < w.n; k++) h = (h ^ (uint8_t) m_pOut[k]) * 16777619u;
		if (m_bSent[t][i] && h == m_Hash[t][i] && now - m_Sent[t][i] < kRate[t].gap) { m_Stats.unchanged++; return; }
		w.s ("}");
		m_Hash[t][i] = h;
		m_bSent[t][i] = true;
		m_Sent[t][i] = now;
		m_Seq++;
		m_Stats.pushes++;
		out (w);
	}

	bool served (Topic t) const { return t == kStatus || (m_Host.topics & (1u << t)) != 0; }
	static int topic (const char *p) { for (unsigned t = 0; t < kTopics; t++) if (strcmp (p, kTopicName[t]) == 0) return (int) t; return -1; }
	static bool later (const char *p) { for (unsigned i = 0; i < sizeof kLater / sizeof kLater[0] && kLater[i]; i++) if (strcmp (p, kLater[i]) == 0) return true; return false; }

	Host m_Host;
	char *m_pOut;
	size_t m_nOut;
	char m_Tok[kTokenMax + 2];
	bool m_bAuthed = false, m_bDead = false, m_bWaiting = false;
	unsigned m_nAuthFail = 0;
	uint32_t m_Seq = 0, m_Acked = 0;
	uint32_t m_Bucket = kBurst, m_RefillAt = 0;
	bool m_Sub[kTopics][kSlots];			// [topic][slot]; a topic that is one per Pi uses [t][0]
	unsigned m_Ms[kTopics][kSlots];
	uint32_t m_At[kTopics][kSlots], m_Sent[kTopics][kSlots], m_Hash[kTopics][kSlots];
	bool m_bSent[kTopics][kSlots];
	bool m_bChangesKnown = false;			// m_nChanges read once (the first tick): earlier commands are not news
	unsigned m_nChanges = 0, m_nSoon = 0;		// the device's command count; soon pushes still to go
	uint32_t m_SoonAt = 0;
	char m_Ans[512], m_Unk[256], m_Lat[256], m_Den[256];
	Stats m_Stats;
};

}	// namespace wsproto

#endif
