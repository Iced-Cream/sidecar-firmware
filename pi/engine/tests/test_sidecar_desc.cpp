// pi/engine/tests/test_sidecar_desc.cpp - sidecar_desc.h: the Sidecar device's configuration descriptor. Without the
// USB-C network the bytes are exactly 0.4.2's (sidecar_gadget.cpp's BuildConfig, captured from it before the move, both
// channel builds); with it, the whole composite device is walked: lengths, interface numbers and alternates, the
// interface associations, every endpoint address once per direction, and the NCM function's class descriptors.
#include <cstdio>
#include <cstring>

#include "check.h"
#include "sidecar_desc.h"
#include "device/usbpair.h"

using namespace sidecar_desc;

static const unsigned char kGolden12[318] = {
	9, 2, 62, 1, 5, 1, 0, 128, 250, 8, 11, 0, 3, 1, 0, 32, 4, 9, 4, 0, 0, 0, 1, 1,
	32, 0, 9, 36, 1, 0, 2, 8, 75, 0, 0, 8, 36, 10, 16, 1, 5, 0, 0, 17, 36, 2, 1, 1,
	1, 0, 16, 12, 0, 0, 0, 0, 16, 0, 0, 0, 12, 36, 3, 2, 1, 3, 0, 1, 16, 0, 0, 0,
	17, 36, 2, 3, 1, 2, 0, 16, 12, 0, 0, 0, 0, 32, 0, 0, 0, 12, 36, 3, 4, 1, 1, 0,
	3, 16, 0, 0, 0, 9, 4, 1, 0, 0, 1, 2, 32, 0, 9, 4, 1, 1, 2, 1, 2, 32, 0, 16,
	36, 1, 1, 0, 1, 1, 0, 0, 0, 12, 0, 0, 0, 0, 16, 6, 36, 2, 1, 3, 24, 7, 5, 1,
	5, 212, 1, 2, 8, 37, 1, 0, 0, 0, 0, 0, 7, 5, 130, 17, 4, 0, 4, 9, 4, 2, 0, 0,
	1, 2, 32, 0, 9, 4, 2, 1, 1, 1, 2, 32, 0, 16, 36, 1, 4, 0, 1, 1, 0, 0, 0, 12,
	0, 0, 0, 0, 32, 6, 36, 2, 1, 3, 24, 7, 5, 131, 5, 212, 1, 2, 8, 37, 1, 0, 0, 0,
	0, 0, 8, 11, 3, 2, 1, 3, 0, 5, 9, 4, 3, 0, 0, 1, 1, 0, 0, 9, 36, 1, 0, 1,
	9, 0, 1, 4, 9, 4, 4, 0, 2, 1, 3, 0, 0, 7, 36, 1, 0, 1, 65, 0, 6, 36, 2, 1,
	1, 5, 6, 36, 2, 2, 2, 0, 9, 36, 3, 1, 3, 1, 2, 1, 5, 9, 36, 3, 2, 4, 1, 1,
	1, 0, 9, 5, 4, 2, 0, 2, 0, 0, 0, 5, 37, 1, 1, 1, 9, 5, 133, 2, 0, 2, 0, 0,
	0, 5, 37, 1, 1, 3
};
static const unsigned char kGolden20[318] = {
	9, 2, 62, 1, 5, 1, 0, 128, 250, 8, 11, 0, 3, 1, 0, 32, 4, 9, 4, 0, 0, 0, 1, 1,
	32, 0, 9, 36, 1, 0, 2, 8, 75, 0, 0, 8, 36, 10, 16, 1, 5, 0, 0, 17, 36, 2, 1, 1,
	1, 0, 16, 12, 0, 0, 0, 0, 16, 0, 0, 0, 12, 36, 3, 2, 1, 3, 0, 1, 16, 0, 0, 0,
	17, 36, 2, 3, 1, 2, 0, 16, 20, 0, 0, 0, 0, 32, 0, 0, 0, 12, 36, 3, 4, 1, 1, 0,
	3, 16, 0, 0, 0, 9, 4, 1, 0, 0, 1, 2, 32, 0, 9, 4, 1, 1, 2, 1, 2, 32, 0, 16,
	36, 1, 1, 0, 1, 1, 0, 0, 0, 12, 0, 0, 0, 0, 16, 6, 36, 2, 1, 3, 24, 7, 5, 1,
	5, 212, 1, 2, 8, 37, 1, 0, 0, 0, 0, 0, 7, 5, 130, 17, 4, 0, 4, 9, 4, 2, 0, 0,
	1, 2, 32, 0, 9, 4, 2, 1, 1, 1, 2, 32, 0, 16, 36, 1, 4, 0, 1, 1, 0, 0, 0, 20,
	0, 0, 0, 0, 32, 6, 36, 2, 1, 3, 24, 7, 5, 131, 5, 12, 3, 2, 8, 37, 1, 0, 0, 0,
	0, 0, 8, 11, 3, 2, 1, 3, 0, 5, 9, 4, 3, 0, 0, 1, 1, 0, 0, 9, 36, 1, 0, 1,
	9, 0, 1, 4, 9, 4, 4, 0, 2, 1, 3, 0, 0, 7, 36, 1, 0, 1, 65, 0, 6, 36, 2, 1,
	1, 5, 6, 36, 2, 2, 2, 0, 9, 36, 3, 1, 3, 1, 2, 1, 5, 9, 36, 3, 2, 4, 1, 1,
	1, 0, 9, 5, 4, 2, 0, 2, 0, 0, 0, 5, 37, 1, 1, 1, 9, 5, 133, 2, 0, 2, 0, 0,
	0, 5, 37, 1, 1, 3
};

// uac2lr=1, 12 in, no network: 364 bytes (the T195 layout, as built before S8c)
static const unsigned char kGolden12Stereo[364] = {
	9, 2, 108, 1, 5, 1, 0, 128, 250, 8, 11, 0, 3, 1, 0, 32, 4, 9, 4, 0, 0, 0, 1, 1,
	32, 0, 9, 36, 1, 0, 2, 8, 75, 0, 0, 8, 36, 10, 16, 1, 5, 0, 0, 17, 36, 2, 1, 1,
	1, 0, 16, 12, 3, 0, 0, 0, 16, 0, 0, 0, 12, 36, 3, 2, 1, 3, 0, 1, 16, 0, 0, 0,
	17, 36, 2, 3, 3, 6, 0, 16, 12, 3, 0, 0, 0, 32, 0, 0, 0, 12, 36, 3, 4, 1, 1, 0,
	3, 16, 0, 0, 0, 9, 4, 1, 0, 0, 1, 2, 32, 0, 9, 4, 1, 1, 2, 1, 2, 32, 0, 16,
	36, 1, 1, 0, 1, 1, 0, 0, 0, 12, 3, 0, 0, 0, 16, 6, 36, 2, 1, 3, 24, 7, 5, 1,
	5, 212, 1, 2, 8, 37, 1, 0, 0, 0, 0, 0, 7, 5, 130, 17, 4, 0, 4, 9, 4, 2, 0, 0,
	1, 2, 32, 0, 9, 4, 2, 1, 1, 1, 2, 32, 0, 16, 36, 1, 4, 0, 1, 1, 0, 0, 0, 12,
	3, 0, 0, 0, 32, 6, 36, 2, 1, 3, 24, 7, 5, 131, 5, 212, 1, 2, 8, 37, 1, 0, 0, 0,
	0, 0, 9, 4, 2, 2, 1, 1, 2, 32, 0, 16, 36, 1, 4, 0, 1, 1, 0, 0, 0, 2, 3, 0,
	0, 0, 32, 6, 36, 2, 1, 3, 24, 7, 5, 131, 5, 78, 0, 2, 8, 37, 1, 0, 0, 0, 0, 0,
	8, 11, 3, 2, 1, 3, 0, 5, 9, 4, 3, 0, 0, 1, 1, 0, 0, 9, 36, 1, 0, 1, 9, 0,
	1, 4, 9, 4, 4, 0, 2, 1, 3, 0, 0, 7, 36, 1, 0, 1, 65, 0, 6, 36, 2, 1, 1, 5,
	6, 36, 2, 2, 2, 0, 9, 36, 3, 1, 3, 1, 2, 1, 5, 9, 36, 3, 2, 4, 1, 1, 1, 0,
	9, 5, 4, 2, 0, 2, 0, 0, 0, 5, 37, 1, 1, 1, 9, 5, 133, 2, 0, 2, 0, 0, 0, 5,
	37, 1, 1, 3
};

struct Walk
{
	unsigned ifaces, alts, eps, iads, repeats;
	bool ep_in[16], ep_out[16];
	unsigned in_iface[16], out_iface[16], iface_alts[16];
	bool ok;
};

// every descriptor's length inside the block; the interfaces (number, alternate) and endpoints counted
static Walk walk (const unsigned char *p, unsigned n)
{
	Walk w;
	memset (&w, 0, sizeof w);
	w.ok = true;
	unsigned i = 0, cur = 99;
	while (i < n)
	{
		unsigned len = p[i];
		if (len < 2 || i + len > n) { w.ok = false; break; }
		unsigned type = p[i + 1];
		if (type == 4)
		{
			CHECK (len == 9);
			cur = p[i + 2];
			CHECK (cur < 16);
			if (p[i + 3] == 0) w.ifaces++;
			else w.alts++;
			w.iface_alts[cur]++;
		}
		else if (type == 5)
		{
			CHECK (len == 7 || len == 9);
			unsigned a = p[i + 2] & 15;
			bool in = p[i + 2] & 0x80;
			CHECK (a != 0 && cur != 99);
			// an address appears once per direction across the device; alternates of one interface may repeat one
			// (uac2lr's IN alt 2: the same endpoint with short packets)
			unsigned &owner = in ? w.in_iface[a] : w.out_iface[a];
			if (in ? w.ep_in[a] : w.ep_out[a]) { CHECK (owner == cur); w.repeats++; }
			else { (in ? w.ep_in[a] : w.ep_out[a]) = true; owner = cur; w.eps++; }
		}
		else if (type == 11) w.iads++;
		i += len;
	}
	return w;
}

// ---- two boxes (S8c) --------------------------------------------------------------------------------------------

// every string index a descriptor names (iFunction, iInterface, iTerminal, iChannelNames, iJack): answered
static void strings_answered (const unsigned char *p, unsigned n, const Names &r)
{
	auto need = [&] (unsigned i)
	{
		if (i && !string_text (i, r)) fprintf (stderr, "string %u not answered\n", i);
		CHECK (i == 0 || string_text (i, r) != nullptr);
	};
	unsigned cls = 0, sub = 0;				// the current interface's class and subclass
	for (unsigned i = 9; i < n; i += p[i])
	{
		const unsigned char *d = p + i;
		const bool audio = cls == 1 && sub != 3, ms = cls == 1 && sub == 3;
		if (d[1] == 11) need (d[7]);
		else if (d[1] == 4) { need (d[8]); cls = d[5]; sub = d[6]; }
		else if (audio && d[1] == 0x24 && d[0] == 17 && d[2] == 0x02)	// UAC2 IT: channel names from iChannelNames, each
		{
			for (unsigned c = 0; c < d[8]; c++) need (d[13] + c);
		}
		else if (audio && d[1] == 0x24 && d[0] == 16 && d[2] == 0x01)	// UAC2 AS general
		{
			for (unsigned c = 0; c < d[10]; c++) need (d[15] + c);
		}
		else if (ms && d[1] == 0x24 && d[0] == 6 && d[2] == 0x02 && d[3] == 0x01) need (d[5]);	// MIDI IN jack, embedded
		else if (ms && d[1] == 0x24 && d[0] == 9 && d[2] == 0x03 && d[3] == 0x01) need (d[8]);	// MIDI OUT jack, embedded
	}
}

static void two_boxes (void)
{
	using namespace core::usbpair;
	const Box R1 = {kRytm, 0x3fa2c001}, R2 = {kRytm, 0x00113f2a}, A1 = {kA4, 0x9f003fa2}, A2 = {kA4, 0x01},
		  D1 = {kDigitakt, 0xc0ffee01}, D2 = {kDigitakt, 0x02};
	const Box pairs[][2] = {{R1, A1}, {R1, D1}, {A1, D1}, {R1, R2}, {A1, A2}, {D1, D2}};
	unsigned nLargest = 0;
	for (const auto &bx : pairs)
		for (int net = 0; net < 2; net++)
			for (int st = 0; st < 2; st++)
			{
				// canonical order: the same bytes for both attach orders
				unsigned char b[kCap], c[kCap];
				Offsets o, oc;
				Pair p = make (bx[0], bx[1]), q = make (bx[1], bx[0]);
				const Func f[2] = {func_for (p.box[0].type), func_for (p.box[1].type)};
				const Func g[2] = {func_for (q.box[0].type), func_for (q.box[1].type)};
				unsigned n = build_funcs (b, sizeof b, f, 2, net, &o, st);
				CHECK (n && build_funcs (c, sizeof c, g, 2, net, &oc, st) == n && memcmp (b, c, n) == 0);
				CHECK (n <= kCap && b[2] == (n & 0xFF) && b[3] == (n >> 8));
				if (n > nLargest) nLargest = n;

				// the walk: interfaces 0..7 (0..9 with the network), contiguous, each with an alternate 0
				const unsigned nIf = net ? 10 : 8;
				CHECK (b[4] == nIf && o.ifaces == nIf && o.net_iface == kNetIface2);
				Walk w = walk (b + 9, n - 9);
				CHECK (w.ok && w.ifaces == nIf);
				for (unsigned k = 0; k < nIf; k++) CHECK (w.iface_alts[k] >= 1);
				CHECK (w.iface_alts[nIf] == 0);
				CHECK (w.iface_alts[1] == 2 && w.iface_alts[2] == (st ? 3u : 2u));
				CHECK (w.iface_alts[6] == 2 && w.iface_alts[7] == (st ? 3u : 2u));
				CHECK (w.repeats == (st ? 2u : 0u));
				// endpoints: box 1 01/82/83, MIDI 04/85, box 2 02/84/81, network 86/87/07; at most 7 IN numbers
				CHECK (w.ep_out[1] && w.ep_in[2] && w.ep_in[3] && w.ep_out[4] && w.ep_in[5]);
				CHECK (w.ep_out[2] && w.ep_in[4] && w.ep_in[1]);
				unsigned nIn = 0;
				for (unsigned a = 1; a < 16; a++) nIn += w.ep_in[a];
				CHECK (nIn == (net ? 7u : 5u) && nIn <= 7);
				CHECK (w.eps == (net ? 11u : 8u));
				CHECK (b[o.out + 2] == 0x01 && b[o.fb + 2] == 0x82 && b[o.in + 2] == 0x83);
				CHECK (b[o.fn2.out + 2] == 0x02 && b[o.fn2.fb + 2] == 0x84 && b[o.fn2.in + 2] == 0x81);
				CHECK (b[o.midi_out + 2] == 0x04 && b[o.midi_in + 2] == 0x85);
				CHECK ((unsigned) (b[o.out + 4] + 256 * b[o.out + 5]) == f[0].nMaxOut);
				CHECK ((unsigned) (b[o.fn2.in + 4] + 256 * b[o.fn2.in + 5]) == f[1].nMaxIn);
				if (net) CHECK (b[o.net.notify + 2] == 0x86 && b[o.net.in + 2] == 0x87 && b[o.net.out + 2] == 0x07);

				// every interface inside exactly one IAD: audio 0..2, MIDI 3..4, audio 5..7, network 8..9
				unsigned nIads = 0, cover[16] = {0};
				unsigned char seen[256] = {0};
				int cur = -1;
				for (unsigned i = 9; i < n; i += b[i])
				{
					const unsigned char *d = b + i;
					if (d[1] == 11)
					{
						nIads++;
						for (unsigned k = d[2]; k < (unsigned) d[2] + d[3]; k++) cover[k]++;
					}
					else if (d[1] == 4) cur = d[2];
					// AC entity IDs (clock 0A, IT 02, OT 03): unique across the device
					else if (d[1] == 0x24 && (cur == 0 || cur == 5) && (d[2] == 0x0A || d[2] == 0x02 || d[2] == 0x03))
					{
						CHECK (!seen[d[3]]);
						seen[d[3]] = 1;
					}
				}
				CHECK (nIads == (net ? 4u : 3u) && w.iads == nIads);
				for (unsigned k = 0; k < nIf; k++) CHECK (cover[k] == 1);
				CHECK (seen[0x10] && seen[0x20] && seen[0x01] && seen[0x14]);
				CHECK (b[9] == 8 && b[9 + 2] == 0 && b[9 + 3] == 3 && b[9 + 7] == StrBox1);

				// MIDI: two cables, jacks 1-4 box 1, 5-8 box 2, named after the boxes, the endpoints' jack lists
				CHECK (b[o.midi_out + 9] == 6 && b[o.midi_out + 12] == 2 && b[o.midi_out + 13] == 1 && b[o.midi_out + 14] == 5);
				CHECK (b[o.midi_in + 9] == 6 && b[o.midi_in + 12] == 2 && b[o.midi_in + 13] == 3 && b[o.midi_in + 14] == 7);
				unsigned nJacks = 0;
				for (unsigned i = o.midi_out - 60; i < o.midi_out; i += b[i])	// the MS interface's jacks: 60 bytes
				{
					const unsigned char *d = b + i;
					CHECK (d[1] == 0x24 && ((d[0] == 6 && d[2] == 0x02) || (d[0] == 9 && d[2] == 0x03)));
					const unsigned id = d[4], k = (id - 1) / 4;
					CHECK (id == nJacks + 1);
					const bool emb = d[3] == 0x01;
					if (d[2] == 0x02) CHECK (d[5] == (emb ? StrBox1 + k : 0u));
					else
					{
						CHECK (d[8] == (emb ? StrBox1 + k : 0u) && d[5] == 1);
						CHECK (d[6] == (emb ? id - 1 : id - 3));	// embedded OUT from its external IN, external from its embedded IN
					}
					nJacks++;
				}
				CHECK (nJacks == 8);
				// the MS header's wTotalLength: its class descriptors and the endpoints
				const unsigned ms = o.midi_out - 2 * 30 - 7;
				CHECK (b[ms] == 7 && b[ms + 2] == 0x01 && b[ms + 5] + 256 * b[ms + 6] == 7 + 60 + 9 + 6 + 9 + 6);

				// strings
				char s1[40], s2[40], ser[24];
				label (s1, sizeof s1, p, 0);
				label (s2, sizeof s2, p, 1);
				serial (ser, sizeof ser, "PI4", p);
				Names r = {"Sidecar | Expander (Pi)", ser, {s1, s2}, net ? "020000000002" : nullptr,
					   {channels (p.box[0].type), channels (p.box[1].type)}};
				strings_answered (b, n, r);
				CHECK (!strcmp (string_text (StrBox1, r), s1) && !strcmp (string_text (StrBox2, r), s2));
				CHECK (string_text (StrAudio, r) == nullptr);			// one box's name: not in the two-box device
				CHECK (!strcmp (string_text (StrInCh2, r), "MAIN L"));
				CHECK (string_text (StrInCh2 + f[1].nIn, r) == nullptr && string_text (StrOutCh2 + f[1].nOut, r) == nullptr);
			}
	printf ("test_sidecar_desc: two boxes, every pair: largest device %u of %u bytes\n", nLargest, kCap);

	// one box's strings as before; refusals
	Names r1 = {"Sidecar | Expander (Pi)", "PI4", {nullptr, nullptr}, nullptr, {channels (kRytm), {0, 0, 0, 0}}};
	CHECK (!strcmp (string_text (StrAudio, r1), "Sidecar | Expander (Pi)") && string_text (StrBox1, r1) == nullptr);
	CHECK (!strcmp (string_text (StrInCh + 11, r1), "AUDIO IN R") && string_text (StrInCh2, r1) == nullptr);
	CHECK (string_text (StrNet, r1) == nullptr && string_text (StrNetMac, r1) == nullptr);
	unsigned char b[kCap];
	Offsets o;
	const Func f[3] = {func_for (kRytm), func_for (kA4), func_for (kRytm)};
	CHECK (build_funcs (b, kCap - 1, f, 2, true, &o, true) == 0);
	CHECK (build_funcs (b, kCap, f, 0, true, &o, true) == 0 && build_funcs (b, kCap, f, 3, true, &o, true) == 0);
	CHECK (func_for (0).nIn == 0 && func_for (kA4).nIn == 8 && func_for (kA4).nMaxOut == 13 * 6 * 3);
}

int main ()
{
	unsigned char b[kCap];
	Offsets o;
	// 0.4.2's bytes, 12 in (MaxIn 468) and 20 in (780)
	unsigned n = build (b, sizeof b, 12, 12, 13 * 12 * 3, 13 * 12 * 3, false, &o);
	CHECK (n == sizeof kGolden12 && memcmp (b, kGolden12, n) == 0);
	CHECK (o.out == 141 && o.fb == 156 && o.in == 203 && o.midi_out == 290 && o.midi_in == 304);
	CHECK (o.net.notify == 0 && o.net.in == 0 && o.net.out == 0);
	n = build (b, sizeof b, 20, 12, 13 * 20 * 3, 13 * 12 * 3, false, &o);
	CHECK (n == sizeof kGolden20 && memcmp (b, kGolden20, n) == 0);
	CHECK (build (b, kCap - 1, 12, 12, 468, 468, true, &o) == 0);	// too small a buffer: refused, nothing written past it

	// with the network: the same 318 bytes first (only bNumInterfaces and wTotalLength differ), then 85 more
	static const unsigned kIns[] = {12u, 20u};
	for (unsigned nIn : kIns)
	{
		unsigned char a[kCap];
		Offsets oa;
		unsigned na = build (a, sizeof a, nIn, 12, 13 * nIn * 3, 468, false, &oa);
		n = build (b, sizeof b, nIn, 12, 13 * nIn * 3, 468, true, &o);
		CHECK (n == na + usbnet::kDescLen && n <= kCap);
		CHECK (b[2] == (n & 0xFF) && b[3] == (n >> 8) && b[4] == 7 && a[4] == 5);
		CHECK (memcmp (a + 5, b + 5, na - 5) == 0);
		CHECK (o.out == oa.out && o.midi_in == oa.midi_in);

		Walk w = walk (b + 9, n - 9);
		CHECK (w.ok);
		CHECK (w.ifaces == 7);					// 0..6, each with an alternate 0
		for (unsigned k = 0; k < 7; k++) CHECK (w.iface_alts[k] >= 1);
		CHECK (w.iface_alts[1] == 2 && w.iface_alts[2] == 2 && w.iface_alts[6] == 2 && w.iface_alts[5] == 1);
		CHECK (w.iads == 3);					// audio, MIDI, network
		CHECK (w.eps == 8);
		CHECK (w.ep_out[1] && w.ep_in[2] && w.ep_in[3] && w.ep_out[4] && w.ep_in[5]);
		CHECK (w.ep_in[6] && w.ep_in[7] && w.ep_out[7]);	// the network's
		CHECK (!w.ep_out[6] && !w.ep_out[2] && !w.ep_out[3]);

		// the network's endpoints where the offsets say, and its class descriptors
		CHECK (b[o.net.notify] == 7 && b[o.net.notify + 2] == 0x86 && b[o.net.notify + 3] == 0x03 && b[o.net.notify + 4] == 16);
		CHECK (b[o.net.in] == 7 && b[o.net.in + 2] == 0x87 && b[o.net.in + 3] == 0x02 && b[o.net.in + 4] == 0 && b[o.net.in + 5] == 2);
		CHECK (b[o.net.out] == 7 && b[o.net.out + 2] == 0x07 && b[o.net.out + 3] == 0x02);
		const unsigned char *f = b + na;
		CHECK (f[0] == 8 && f[1] == 11 && f[2] == 5 && f[3] == 2 && f[4] == 2 && f[5] == 0x0D && f[7] == StrNet);
		CHECK (f[8] == 9 && f[9] == 4 && f[10] == 5 && f[13] == 2 && f[14] == 0x0D);
		CHECK (f[17] == 5 && f[18] == 0x24 && f[19] == 0x00);			// header
		CHECK (f[22] == 5 && f[24] == 0x06 && f[25] == 5 && f[26] == 6);	// union: 5 controls 6
		CHECK (f[27] == 13 && f[29] == 0x0F && f[30] == StrNetMac && f[35] == 0xEA && f[36] == 0x05);	// 1514
		CHECK (f[40] == 6 && f[42] == 0x1A && f[43] == 0x00 && f[44] == 0x01);	// NCM 1.00
		// the IADs cover what they claim: audio 0..2, MIDI 3..4, network 5..6
		CHECK (b[9] == 8 && b[11] == 0 && b[12] == 3);
	}
	// uac2lr (bStereo, the default since T195): the bytes as before S8c (captured from the one-box builder before the
	// two-box one replaced it)
	n = build (b, sizeof b, 12, 12, 468, 468, false, &o, true);
	CHECK (n == sizeof kGolden12Stereo && memcmp (b, kGolden12Stereo, n) == 0);
	CHECK (o.net_iface == kNetIface && o.ifaces == 5 && o.fn2.out == 0);
	n = build (b, sizeof b, 12, 12, 468, 468, true, &o, true);
	CHECK (n == sizeof kGolden12Stereo + usbnet::kDescLen && n <= kCapOneBox && o.ifaces == 7);

	two_boxes ();
	printf ("test_sidecar_desc: OK\n");
	return 0;
}
