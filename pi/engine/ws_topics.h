// pi/engine/ws_topics.h - the /ws topics' payloads that are not /status (docs/web-ws.md "Topics"): "clock@S" (a box
// slot's clock) and "log" (the console log's tail). "box@S" and "boxes" are bridge.cpp's (the /status "boxes" entry).
// Portable, header only (tests/test_ws.cpp).
#ifndef _ws_topics_h
#define _ws_topics_h

#include "ws_session.h"

namespace wstopics {

// clock@S: {"tracks":N,"transport":0 stop 1 play 2 pause,"pattern":N,"bpm10":tempo x 10,"ticks":N} - the slot's own
// clock (core/clock), as /status "boxes"[S].clock; a slot with no box: {"tracks":0,...} as the clock reads then
inline size_t clock (int tracks, int transport, int pattern, int bpm10, unsigned long ticks, char *pOut, size_t max)
{
	wsproto::Writer w (pOut, max);
	auto num = [&] (int v) { if (v < 0) { w.s ("-"); v = -v; } w.u ((uint32_t) v); };
	w.s ("{\"tracks\":"); num (tracks);
	w.s (",\"transport\":"); num (transport);
	w.s (",\"pattern\":"); num (pattern);
	w.s (",\"bpm10\":"); num (bpm10);
	w.s (",\"ticks\":").u ((uint32_t) ticks).s ("}");
	return w.ok ? w.n : 0;
}

// {"from":N,"to":M,"text":"..."}: the log's bytes from..to (CLogTee::ReadSince's positions), escaped; "gap": bytes
// before from were lost (the ring overwrote them, or the client asked for more than one push holds)
inline size_t log (unsigned long long from, unsigned long long to, bool gap, const char *text, size_t n, char *pOut, size_t max)
{
	wsproto::Writer w (pOut, max);
	char b[24];
	auto num = [&] (unsigned long long v) { int k = 23; b[k] = 0; do { b[--k] = (char) ('0' + v % 10); v /= 10; } while (v); w.s (b + k); };
	w.s ("{\"from\":"); num (from);
	w.s (",\"to\":"); num (to);
	w.s (",\"gap\":").s (gap ? "true" : "false").s (",\"text\":\"");
	static const char kHex[] = "0123456789abcdef";
	for (size_t k = 0; k < n && w.ok; k++)
	{
		unsigned char c = (unsigned char) text[k];
		char e[7];
		if (c == '"' || c == '\\') { e[0] = '\\'; e[1] = (char) c; e[2] = 0; }
		else if (c == '\n') { e[0] = '\\'; e[1] = 'n'; e[2] = 0; }
		else if (c < 0x20 || c == 0x7f) { e[0] = '\\'; e[1] = 'u'; e[2] = '0'; e[3] = '0'; e[4] = kHex[c >> 4]; e[5] = kHex[c & 15]; e[6] = 0; }
		else if (c >= 0x80) { e[0] = '?'; e[1] = 0; }	// the log is ASCII; anything else must not break the UTF-8 frame
		else { e[0] = (char) c; e[1] = 0; }
		w.s (e);
	}
	w.s ("\"}");
	return w.ok ? w.n : 0;
}

}	// namespace wstopics

#endif
