// pi/engine/sidecar_desc.h - the Sidecar device's configuration descriptor on USB-C (CLASS COMPLIANT; sidecar_gadget.cpp
// serves it): UAC2 + USB MIDI as before, and with bNet the USB-C network's CDC-NCM function after them
// (usbnet_cfg.h, docs/usb-network.md). With two boxes (port step S8c, design-s8c-two-box-usbc-device-2026-11-28.md,
// decided 2026-11-28) a second audio function and a second MIDI cable. Portable, header only
// (tests/test_sidecar_desc.cpp: one box gives exactly the bytes it gave before S8c - 0.4.2's without the network and
// uac2lr - and every two-box pair's device is walked).
#ifndef _sidecar_desc_h
#define _sidecar_desc_h

#include <stdint.h>
#include <string.h>

#include "usbnet_cfg.h"

namespace sidecar_desc {

// string indexes. Two boxes: each function's name (its audio IAD and AC interface, its cable's embedded jacks) is
// StrBox1 / StrBox2; box 2's channel names 48-63 (OUT) and 64-79 (IN)
enum { StrManufacturer = 1, StrProduct, StrSerial, StrAudio, StrMIDI, StrNet, StrNetMac, StrBox1, StrBox2,
       StrOutCh = 16, StrInCh = 32, StrOutCh2 = 48, StrInCh2 = 64, StrEnd = 80 };

// one box: interfaces 0..4 audio + MIDI (unchanged), 5..6 the network; its endpoints 0x86 (notify), 0x87 + 0x07 (data):
// EP 6 and 7 were free, and 7 IN + 7 OUT share a number as the mirror's box endpoints do (circle-gadget-mirror.patch).
// Two boxes: box 2's audio at 5..7, the network at 8..9 (the same endpoints).
constexpr uint8_t kNetIface = 5, kNetIface2 = 8, kEpNotify = 0x86, kEpNetIn = 0x87, kEpNetOut = 0x07;
// 318 bytes (12 in) without the network (364 with bStereo), + 85 with it; two Rytm functions with bStereo and the
// network 840. Circle's EP0 copies a descriptor into one buffer: 1024 with circle-gadget-twobox.patch (512 before)
constexpr unsigned kCap = 1024;
constexpr unsigned kCapOneBox = 512;		// what one box needs (the Pi 5's gadget, without the twobox patch)

// one audio function's channel counts and largest packets
struct Func { unsigned nIn, nOut, nMaxIn, nMaxOut; };
struct FuncOffsets { unsigned out, fb, in; };
struct Offsets
{
	unsigned out, fb, in, midi_out, midi_in;	// box 1's (function 1) and MIDI's
	usbnet::DescOffsets net;
	FuncOffsets fn2;			// box 2's (two boxes; else 0)
	uint8_t net_iface;			// the network's communication interface (kNetIface / kNetIface2)
	uint8_t ifaces;				// bNumInterfaces
};

// the numbers of one audio function: interfaces, entities, endpoints, strings
struct AudioIds { uint8_t iface, clock, it_out, ot_out, it_in, ot_in, ep_out, ep_fb, ep_in, str_name, str_ac, str_out, str_in; };
// box 1 (and the one-box device): today's; the AC interface unnamed there (0.4.2's bytes)
constexpr AudioIds kAudio1 = {0, 0x10, 0x01, 0x02, 0x03, 0x04, 0x01, 0x82, 0x83, StrAudio, 0, StrOutCh, StrInCh};
// two boxes: box 1 named after its box; box 2 at 5..7 on its own clock 0x20, endpoints 0x02 OUT, 0x84 feedback, 0x81 IN
// (the numbers left beside the network's 6 and 7: 7 IN numbers in all, the DWC2's count; design section 4)
constexpr AudioIds kAudio1Of2 = {0, 0x10, 0x01, 0x02, 0x03, 0x04, 0x01, 0x82, 0x83, StrBox1, StrBox1, StrOutCh, StrInCh};
constexpr AudioIds kAudio2Of2 = {5, 0x20, 0x11, 0x12, 0x13, 0x14, 0x02, 0x84, 0x81, StrBox2, StrBox2, StrOutCh2, StrInCh2};
constexpr uint8_t kEpMidiOut = 0x04, kEpMidiIn = 0x85;

#define SD_D(...)	do { const uint8_t d_[] = {__VA_ARGS__}; memcpy (pBuf + n, d_, sizeof d_); n += sizeof d_; } while (0)
#define SD_U16(v)	(uint8_t) ((v) & 0xFF), (uint8_t) (((v) >> 8) & 0xFF)
#define SD_U32(v)	(uint8_t) ((v) & 0xFF), (uint8_t) (((v) >> 8) & 0xFF), (uint8_t) (((v) >> 16) & 0xFF), (uint8_t) (((v) >> 24) & 0xFF)

// UAC2 (Audio Device Class 2.0 4.7-4.10, the Teensy T1 layout): interfaces AC, AS OUT (iso OUT + explicit feedback), AS IN
// (iso IN); one internal fixed 48 kHz clock; IT (USB) -> OT, IT -> OT (USB); channels named by strings.
// Windows' shared mode (bStereo, uac2lr=1 the default): with all channels raw (bmChannelConfig 0) its engine mixed the 12
// IN channels to 2 with L == R and 3-12 at zero, while exclusive mode had all 12 [hw, T191]; channels 1-2 marked front L/R
// alone still gave channel 1 on both sides [hw, T192/T194]. So, with bStereo: both clusters' bmChannelConfig 0x3
// (channels 1-2 front left / right, the rest non-predefined, UAC2 4.1), the IN terminal a line connector (0x0603, not a
// microphone), and IN alt 2 = channels 1-2 only (MAIN L/R, kStereoCh), a format shared mode carries as it is. Without it
// (uac2lr=0) the bytes are 0.4.2's.
constexpr unsigned kStereoCh = 2;
inline unsigned put_audio (uint8_t *pBuf, unsigned n, const AudioIds &a, const Func &f, bool bStereo, FuncOffsets *pOff)
{
	const uint32_t nMaskIn = bStereo && f.nIn >= 2 ? 0x3 : 0, nMaskOut = bStereo && f.nOut >= 2 ? 0x3 : 0;
	const uint16_t nInTerm = bStereo ? 0x0603 : 0x0201;
	const unsigned nMaxIn2 = f.nMaxIn / f.nIn * kStereoCh;
	const unsigned AcCs = 9 + 8 + 17 + 12 + 17 + 12;
	const uint8_t kInterface = 4, kEndpoint = 5;
	SD_D (8, 11, a.iface, 3, 0x01, 0x00, 0x20, a.str_name);
	SD_D (9, kInterface, a.iface, 0, 0, 0x01, 0x01, 0x20, a.str_ac);
	SD_D (9, 0x24, 0x01, SD_U16 (0x0200), 0x08, SD_U16 (AcCs), 0x00);
	SD_D (8, 0x24, 0x0A, a.clock, 0x01, 0x05, 0, 0);
	SD_D (17, 0x24, 0x02, a.it_out, SD_U16 (0x0101), 0, a.clock, (uint8_t) f.nOut, SD_U32 (nMaskOut), a.str_out, SD_U16 (0), 0);
	SD_D (12, 0x24, 0x03, a.ot_out, SD_U16 (0x0301), 0, a.it_out, a.clock, SD_U16 (0), 0);
	SD_D (17, 0x24, 0x02, a.it_in, SD_U16 (nInTerm), 0, a.clock, (uint8_t) f.nIn, SD_U32 (nMaskIn), a.str_in, SD_U16 (0), 0);
	SD_D (12, 0x24, 0x03, a.ot_in, SD_U16 (0x0101), 0, a.it_in, a.clock, SD_U16 (0), 0);
	const uint8_t nOutIf = a.iface + 1, nInIf = a.iface + 2;
	SD_D (9, kInterface, nOutIf, 0, 0, 0x01, 0x02, 0x20, 0);
	SD_D (9, kInterface, nOutIf, 1, 2, 0x01, 0x02, 0x20, 0);
	SD_D (16, 0x24, 0x01, a.it_out, 0x00, 0x01, SD_U32 (1), (uint8_t) f.nOut, SD_U32 (nMaskOut), a.str_out);
	SD_D (6, 0x24, 0x02, 0x01, 3, 24);
	pOff->out = n;
	SD_D (7, kEndpoint, a.ep_out, 0x05, SD_U16 (f.nMaxOut), 2);
	SD_D (8, 0x25, 0x01, 0, 0, 0, 0, 0);
	pOff->fb = n;
	SD_D (7, kEndpoint, a.ep_fb, 0x11, SD_U16 (4), 4);
	SD_D (9, kInterface, nInIf, 0, 0, 0x01, 0x02, 0x20, 0);
	SD_D (9, kInterface, nInIf, 1, 1, 0x01, 0x02, 0x20, 0);
	SD_D (16, 0x24, 0x01, a.ot_in, 0x00, 0x01, SD_U32 (1), (uint8_t) f.nIn, SD_U32 (nMaskIn), a.str_in);
	SD_D (6, 0x24, 0x02, 0x01, 3, 24);
	pOff->in = n;
	SD_D (7, kEndpoint, a.ep_in, 0x05, SD_U16 (f.nMaxIn), 2);
	SD_D (8, 0x25, 0x01, 0, 0, 0, 0, 0);
	if (bStereo)			// alt 2: MAIN L/R only, the same endpoint with short packets
	{
		SD_D (9, kInterface, nInIf, 2, 1, 0x01, 0x02, 0x20, 0);
		SD_D (16, 0x24, 0x01, a.ot_in, 0x00, 0x01, SD_U32 (1), (uint8_t) kStereoCh, SD_U32 (0x3), a.str_in);
		SD_D (6, 0x24, 0x02, 0x01, 3, 24);
		SD_D (7, kEndpoint, a.ep_in, 0x05, SD_U16 (nMaxIn2), 2);
		SD_D (8, 0x25, 0x01, 0, 0, 0, 0, 0);
	}
	return n;
}

// USB MIDI 1.0: interfaces 3 AC, 4 MS (bulk 0x04 / 0x85) with one cable per box (Q2, decided 2026-11-28: one function,
// the computer shows each cable as its own port). Cable k: embedded IN jack 4k+1 (from the computer, iJack its name),
// external IN 4k+2, embedded OUT 4k+3 (to the computer, from 4k+2, named), external OUT 4k+4 (from 4k+1). The OUT
// endpoint's class descriptor lists the embedded IN jacks, the IN endpoint's the embedded OUT jacks, in cable order.
inline unsigned put_midi (uint8_t *pBuf, unsigned n, unsigned nCables, const uint8_t *pJackNames, unsigned *pOut, unsigned *pIn)
{
	const uint8_t kInterface = 4, kEndpoint = 5;
	const unsigned MsCs = 7 + 30 * nCables + 9 + (4 + nCables) + 9 + (4 + nCables);
	SD_D (8, 11, 3, 2, 0x01, 0x03, 0x00, StrMIDI);
	SD_D (9, kInterface, 3, 0, 0, 0x01, 0x01, 0x00, 0);
	SD_D (9, 0x24, 0x01, SD_U16 (0x0100), SD_U16 (9), 1, 4);
	SD_D (9, kInterface, 4, 0, 2, 0x01, 0x03, 0x00, 0);
	SD_D (7, 0x24, 0x01, SD_U16 (0x0100), SD_U16 (MsCs));
	for (unsigned k = 0; k < nCables; k++)
	{
		const uint8_t j = (uint8_t) (4 * k), s = pJackNames[k];
		SD_D (6, 0x24, 0x02, 0x01, (uint8_t) (j + 1), s);			// IN jack, embedded (from the computer)
		SD_D (6, 0x24, 0x02, 0x02, (uint8_t) (j + 2), 0);			// IN jack, external
		SD_D (9, 0x24, 0x03, 0x01, (uint8_t) (j + 3), 1, (uint8_t) (j + 2), 1, s);	// OUT jack, embedded (to the computer)
		SD_D (9, 0x24, 0x03, 0x02, (uint8_t) (j + 4), 1, (uint8_t) (j + 1), 1, 0);	// OUT jack, external
	}
	*pOut = n;
	SD_D (9, kEndpoint, kEpMidiOut, 0x02, SD_U16 (512), 0, 0, 0);
	SD_D ((uint8_t) (4 + nCables), 0x25, 0x01, (uint8_t) nCables);
	for (unsigned k = 0; k < nCables; k++) pBuf[n++] = (uint8_t) (4 * k + 1);
	*pIn = n;
	SD_D (9, kEndpoint, kEpMidiIn, 0x02, SD_U16 (512), 0, 0, 0);
	SD_D ((uint8_t) (4 + nCables), 0x25, 0x01, (uint8_t) nCables);
	for (unsigned k = 0; k < nCables; k++) pBuf[n++] = (uint8_t) (4 * k + 3);
	return n;
}

// The device for one box or two (pFuncs[0..nFuncs-1], canonical order: core/device/usbpair.h). Its length (0: nCap
// under kCap, or nFuncs not 1 or 2).
inline unsigned build_funcs (uint8_t *pBuf, unsigned nCap, const Func *pFuncs, unsigned nFuncs, bool bNet, Offsets *pOff,
			     bool bStereo)
{
	if (nCap < kCap || nFuncs < 1 || nFuncs > 2) return 0;
	const bool bTwo = nFuncs == 2;
	const uint8_t kConfiguration = 2;
	const uint8_t nIfaces = (uint8_t) ((bTwo ? 8 : 5) + (bNet ? 2 : 0));
	unsigned n = 0;
	memset (pOff, 0, sizeof *pOff);
	SD_D (9, kConfiguration, 0, 0, nIfaces, 1, 0, 0x80, 250);
	FuncOffsets o1;
	n = put_audio (pBuf, n, bTwo ? kAudio1Of2 : kAudio1, pFuncs[0], bStereo, &o1);
	pOff->out = o1.out, pOff->fb = o1.fb, pOff->in = o1.in;
	static const uint8_t kOneName[] = {StrMIDI}, kTwoNames[] = {StrBox1, StrBox2};
	n = put_midi (pBuf, n, nFuncs, bTwo ? kTwoNames : kOneName, &pOff->midi_out, &pOff->midi_in);
	if (bTwo) n = put_audio (pBuf, n, kAudio2Of2, pFuncs[1], bStereo, &pOff->fn2);
	pOff->net_iface = bTwo ? kNetIface2 : kNetIface;
	pOff->ifaces = nIfaces;
	if (bNet)
	{
		usbnet::DescOffsets o;
		unsigned nAt = n;
		n += usbnet::put_desc (pBuf + n, pOff->net_iface, StrNet, StrNetMac, kEpNotify, kEpNetIn, kEpNetOut, &o);
		pOff->net = {nAt + o.notify, nAt + o.in, nAt + o.out};
	}
	pBuf[2] = (uint8_t) (n & 0xFF);
	pBuf[3] = (uint8_t) (n >> 8);
	return n;
}
#undef SD_D
#undef SD_U16
#undef SD_U32

// one box, as before S8c (the bytes pinned by tests/test_sidecar_desc.cpp)
inline unsigned build (uint8_t *pBuf, unsigned nCap, unsigned nIn, unsigned nOut, unsigned nMaxIn, unsigned nMaxOut, bool bNet,
		       Offsets *pOff, bool bStereo = false)
{
	const Func f = {nIn, nOut, nMaxIn, nMaxOut};
	return build_funcs (pBuf, nCap, &f, 1, bNet, pOff, bStereo);
}

// A box type's channels on its function (core/device/usbpair.h types: 1 Rytm, 2 A4, 3 Digitakt), the Teensy T3/T4's
// order for the Rytm (DAW templates work for both); the A4's from core/device/a4.h, the Digitakt's from its Overbridge
// layout (core/device/digitakt.cpp: AUDIO IN on 10/11). nIn / nOut: the counts (0: an unknown type)
struct Channels { unsigned nIn, nOut; const char *const *pIn, *const *pOut; };
inline Channels channels (uint8_t uchType)
{
	static const char *const RytmOut[12] = {"MAIN L", "MAIN R", "MAIN FX L", "MAIN FX R", "BD", "SD", "RS", "BT", "LT", "MT", "CH", "CY"};
	static const char *const RytmIn[12] = {"MAIN L", "MAIN R", "BD", "SD", "RS", "BT", "LT", "MT", "CH", "CY", "AUDIO IN L", "AUDIO IN R"};
	static const char *const A4Out[6] = {"MAIN L", "MAIN R", "T1", "T2", "T3", "T4"};
	static const char *const A4In[8] = {"MAIN L", "MAIN R", "T1", "T2", "T3", "T4", "INPUT L", "INPUT R"};
	static const char *const DtOut[2] = {"MAIN L", "MAIN R"};
	static const char *const DtIn[12] = {"MAIN L", "MAIN R", "T1", "T2", "T3", "T4", "T5", "T6", "T7", "T8", "INPUT L", "INPUT R"};
	switch (uchType)
	{
	case 1:		return {12, 12, RytmIn, RytmOut};
	case 2:		return {8, 6, A4In, A4Out};
	case 3:		return {12, 2, DtIn, DtOut};
	default:	return {0, 0, 0, 0};
	}
}
// a box type's function: 12 frames a 250 us packet, 13 at most, 24-bit samples
inline Func func_for (uint8_t uchType)
{
	const Channels c = channels (uchType);
	return {c.nIn, c.nOut, 13 * c.nIn * 3, 13 * c.nOut * 3};
}

// The device's strings (ASCII; the gadget makes UTF-16 of them). nullptr: no such string here
struct Names
{
	const char *pProduct;			// SIDECAR_NAME: the product, its MIDI function, the one-box audio function
	const char *pSerial;			// "PI4", or a pair's (core/device/usbpair.h serial)
	const char *pBox[2];			// two boxes: each function's name ("Analog Rytm MKII (Sidecar)"); null: one box
	const char *pNetMac;			// null: no network in the device
	Channels Ch[2];				// each function's channel names (one box: Ch[0] only)
};
inline const char *string_text (unsigned i, const Names &r)
{
	const bool bTwo = r.pBox[0] != 0 && r.pBox[1] != 0;
	if (i == StrManufacturer) return "Sidecar";
	if (i == StrProduct || i == StrMIDI || (i == StrAudio && !bTwo) || (i == StrNet && r.pNetMac)) return r.pProduct;
	if (i == StrSerial) return r.pSerial;
	if (i == StrNetMac) return r.pNetMac;
	if (bTwo && (i == StrBox1 || i == StrBox2)) return r.pBox[i - StrBox1];
	const unsigned nF = bTwo ? 2 : 1;
	for (unsigned k = 0; k < nF; k++)
	{
		const unsigned nOutAt = k ? StrOutCh2 : StrOutCh, nInAt = k ? StrInCh2 : StrInCh;
		if (i >= nOutAt && i < nOutAt + r.Ch[k].nOut) return r.Ch[k].pOut[i - nOutAt];
		if (i >= nInAt && i < nInAt + r.Ch[k].nIn) return r.Ch[k].pIn[i - nInAt];
	}
	return nullptr;
}

}	// namespace sidecar_desc

#endif
