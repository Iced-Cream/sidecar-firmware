// pi/engine/sidecar_gadget.cpp - sidecar_gadget.h
#include "sidecar_gadget.h"

#include <circle/string.h>
#include <circle/usb/usb.h>
#include <circle/util.h>
#include <circle/koptions.h>
#include <circle/timer.h>
#include <circle/bcmpropertytags.h>
#include <circle/usb/dwhci.h>
#include <circle/usb/dwhciregister.h>
#include "ep_stop.h"
#include <assert.h>

#include "ob_block.h"
#include "ob_usb.h"

void sidecar_tone_table (int period, double amp, int32_t *out);	// tones.cpp (hosted: libm)

static const char From[] = "sidecar";

CSidecarGadget *CSidecarGadget::s_pThis = 0;

// ---- descriptors -----------------------------------------------------------------------------------------------

using namespace sidecar_desc;			// the string indexes (StrManufacturer ..., StrNet, StrNetMac)
// the channel names: sidecar_desc.h channels (), the Rytm's (type 1) for box 1 / the one box

static TUSBDeviceDescriptor s_Device =
{
	sizeof (TUSBDeviceDescriptor), DESCRIPTOR_DEVICE, 0x200,
	0xEF, 0x02, 0x01,				// interface association
	64, USB_GADGET_VENDOR_ID, USB_GADGET_DEVICE_ID_BASE + 3,	// 1209:0004 (P1 MIDI 0001, P2 probe 0002; 0003 a P3 build under a test name: CoreMIDI keeps a device's first name)
	0x0300, StrManufacturer, StrProduct, StrSerial, 1
};

#define U16(v)	(u8) ((v) & 0xFF), (u8) (((v) >> 8) & 0xFF)
#define U32(v)	(u8) ((v) & 0xFF), (u8) (((v) >> 8) & 0xFF), (u8) (((v) >> 16) & 0xFF), (u8) (((v) >> 24) & 0xFF)

// the configuration: sidecar_desc.h (UAC2 + MIDI as in 0.4.2; the USB-C network's CDC-NCM function after them while it
// is in the device). With it the device says bcdDevice 3.10: Windows keeps a device's drivers per VID/PID/revision.
// uac2lr=1 (default): channels 1-2 front L/R, the IN terminal a line input and IN alt 2 = MAIN L/R only (Windows' shared
// mode, T191/T192/T195; sidecar_desc.h); uac2lr=0 the old layout
static boolean s_bStereo = TRUE;
void CSidecarGadget::BuildDescriptor (void)
{
	s_bStereo = CKernelOptions::Get ()->GetAppOptionDecimal ("uac2lr", 1) != 0;
	// the two-box device (SetPair, UpdateBoxes): a pair of known box types, CLASS COMPLIANT, and EP0's buffer for it
	m_bTwo = FALSE;
#ifdef CIRCLE_GADGET_TWOBOX
	m_bTwo = m_Pair.set && !m_bMirror && m_Func[0].nIn != 0 && m_Func[1].nIn != 0;
#endif
	m_bFn1 = m_bTwo && m_Pair.box[0].type != core::usbpair::kRytm;	// box 1 is not a Rytm: it runs on uac2_fn.h too
	if (m_bTwo)
	{
		const sidecar_desc::Func f[2] = {m_Func[0], m_Func[1]};	// (a Rytm's is {ChIn, ChOut, MaxIn, MaxOut})
		m_nConfig = sidecar_desc::build_funcs (m_Config, sizeof m_Config, f, 2, m_bNet, &m_Desc, s_bStereo);
		core::usbpair::serial (m_Serial, sizeof m_Serial, RASPPI >= 5 ? "PI5" : "PI4", m_Pair);
	}
	else
	{
		m_nConfig = sidecar_desc::build (m_Config, sizeof m_Config, ChIn, ChOut, MaxIn, MaxOut, m_bNet, &m_Desc, s_bStereo);
		strcpy (m_Serial, RASPPI >= 5 ? "PI5" : "PI4");		// one box and no box: today's identity
	}
	assert (m_nConfig != 0);
	s_Device.bcdDevice = m_bNet ? 0x0310 : 0x0300;
}

const void *CSidecarGadget::String (const char *p, size_t *pLength)
{
	size_t n = 2;
	for (u8 *q = m_StringBuffer + 2; *p && n < sizeof m_StringBuffer - 1; p++, n += 2) { *q++ = (u8) *p; *q++ = 0; }
	m_StringBuffer[0] = (u8) n;
	m_StringBuffer[1] = DESCRIPTOR_STRING;
	*pLength = n;
	return m_StringBuffer;
}

const void *CSidecarGadget::GetDescriptor (u16 wValue, u16 wIndex, size_t *pLength)
{
	unsigned i = wValue & 0xFF;
#ifdef CIRCLE_GADGET_MIRROR
	if (m_bShowMirror)			// the box's own, as read from it (ob_usb.cpp)
	{
		switch (wValue >> 8)
		{
		case DESCRIPTOR_DEVICE:
			if (i) return nullptr;
			*pLength = sizeof m_MirDev;
			return m_MirDev;
		case DESCRIPTOR_CONFIGURATION:
			if (i) return nullptr;
			*pLength = m_nMirCfg;
			return m_MirCfg;
		case DESCRIPTOR_STRING:
			for (unsigned k = 0; k < m_nMirStr; k++)
				if (m_MirStr[k].uchIndex == i) { *pLength = m_MirStr[k].nLength; return m_MirStr[k].Data; }
			if (i == 0)
			{
				static const u8 Lang[] = {4, DESCRIPTOR_STRING, 0x09, 0x04};
				*pLength = sizeof Lang;
				return Lang;
			}
			return nullptr;
		default:
			return nullptr;
		}
	}
#endif
	switch (wValue >> 8)
	{
	case DESCRIPTOR_DEVICE:
		if (i) break;
		*pLength = sizeof s_Device;
		return &s_Device;
	case DESCRIPTOR_CONFIGURATION:
		if (i) break;
		*pLength = m_nConfig;
		return m_Config;
	case DESCRIPTOR_STRING:
		if (i == 0)
		{
			static const u8 Lang[] = {4, DESCRIPTOR_STRING, 0x09, 0x04};
			*pLength = sizeof Lang;
			return Lang;
		}
		// "Sidecar | Expander (Pi)" (the Teensy: "Sidecar | Expander (Mini)"): CoreAudio and CoreMIDI name the device by it, so the
		// test tools pick it by its exact name (teensy/uac2/coreaudio_pick.py, UAC2_NAME). The serial "PI4" ("PI5"), or
		// the pair's with two boxes; the network's MAC string is the computer's end of the cable (sidecar_desc.h string_text)
		{
			const sidecar_desc::Channels None = {0, 0, 0, 0};
			const sidecar_desc::Names Names = {SIDECAR_NAME, m_Serial, {m_bTwo ? m_BoxName[0] : 0, m_bTwo ? m_BoxName[1] : 0},
							   m_bNet ? m_NetHostMacText : 0, {m_bTwo ? m_Ch[0] : sidecar_desc::channels (1), m_bTwo ? m_Ch[1] : None}};
			const char *pText = sidecar_desc::string_text (i, Names);
			if (pText != 0) return String (pText, pLength);
		}
		break;
	default:
		break;
	}
	return nullptr;
}

// ---- endpoints -------------------------------------------------------------------------------------------------

CSidecarIsoEP::CSidecarIsoEP (const TUSBEndpointDescriptor *pDesc, CSidecarGadget *pGadget, TRole Role, unsigned nFunc)
:	CDWUSBGadgetEndpoint (pDesc, pGadget), m_pSidecar (pGadget), m_Role (Role), m_nFunc (nFunc), m_bRunning (FALSE)
{
}

// a new configuration: every interface at alt 0 again (a reset after a bus suspend passes no SET_INTERFACE). Stopped too: a wake's OnResume may
// have started the stream, and Start would then pass the next SET_INTERFACE by (alt 1 / 1, no packets)
void CSidecarIsoEP::OnActivate (void)
{
	if (m_pSidecar->OnFn (m_nFunc)) { m_pSidecar->m_Fn[m_nFunc].SetOutAlt (0); m_pSidecar->m_Fn[m_nFunc].SetInAlt (0, m_pSidecar->Clk ()); }
	else m_pSidecar->m_uchOutAlt = m_pSidecar->m_uchInAlt = 0;
	Stop ();
}

void CSidecarIsoEP::OnResume (void)
{
	if (m_pSidecar->OnFn (m_nFunc))		// box 2: interfaces 6 (OUT) and 7 (IN); box 1 on uac2_fn.h: 1 and 2
	{
		const uac2fn::Fn &f = m_pSidecar->m_Fn[m_nFunc];
		const u8 uchOut = m_nFunc ? 6 : 1, uchIn = m_nFunc ? 7 : 2;
		if (m_Role == RoleOut && f.OutAlt ()) m_pSidecar->OnSetInterface (uchOut, f.OutAlt ());
		else if (m_Role == RoleIn && f.InAlt ()) m_pSidecar->OnSetInterface (uchIn, f.InAlt ());
		return;
	}
	if (m_Role == RoleOut && m_pSidecar->m_uchOutAlt) m_pSidecar->OnSetInterface (1, m_pSidecar->m_uchOutAlt);
	else if (m_Role == RoleIn && m_pSidecar->m_uchInAlt) m_pSidecar->OnSetInterface (2, m_pSidecar->m_uchInAlt);
}

void CSidecarIsoEP::Arm (void)
{
	if (m_pSidecar->OnFn (m_nFunc))	// a function of the two-box device on its own box's clock (uac2_fn.h)
	{
		uac2fn::Fn &f = m_pSidecar->m_Fn[m_nFunc];
		switch (m_Role)
		{
		case RoleOut:
			BeginTransfer (TransferDataOut, m_Buffer, (f.MaxOutBytes () + 3) & ~3u);
			break;
		case RoleIn:
			BeginTransfer (TransferDataIn, m_Buffer, f.FillIn (m_Buffer, m_pSidecar->Clk ()));
			break;
		case RoleFeedback: {
			u32 v = f.Feedback (GetFrameNumber (), m_pSidecar->Clk ());
			m_Buffer[0] = v; m_Buffer[1] = v >> 8; m_Buffer[2] = v >> 16; m_Buffer[3] = v >> 24;
			BeginTransfer (TransferDataIn, m_Buffer, 4);
			} break;
		}
		return;
	}
	switch (m_Role)
	{
	case RoleOut:
		BeginTransfer (TransferDataOut, m_Buffer, (CSidecarGadget::MaxOut + 3) & ~3u);	// whole words for the DMA
		break;
	case RoleIn:
		BeginTransfer (TransferDataIn, m_Buffer, m_pSidecar->FillIn (m_Buffer));
		break;
	case RoleFeedback: {
		u32 v = m_pSidecar->Feedback (GetFrameNumber ());
		m_Buffer[0] = v; m_Buffer[1] = v >> 8; m_Buffer[2] = v >> 16; m_Buffer[3] = v >> 24;
		BeginTransfer (TransferDataIn, m_Buffer, 4);
		} break;
	}
}

void CSidecarIsoEP::Start (void)
{
	if (m_bRunning) return;
	m_bRunning = TRUE;
	Arm ();
}

void CSidecarIsoEP::Stop (void)
{
	if (!m_bRunning) return;
	m_bRunning = FALSE;
	StopIsoTransfer ();
}

void CSidecarIsoEP::OnTransferComplete (boolean bIn, size_t nLength)
{
	if (m_pSidecar->OnFn (m_nFunc))
	{
		uac2fn::Fn &f = m_pSidecar->m_Fn[m_nFunc];
		if (m_Role == RoleOut) f.TakeOut (m_Buffer, (unsigned) nLength);
		else if (m_Role == RoleIn) f.InSent ();
		if (m_bRunning) Arm ();
		return;
	}
	if (m_Role == RoleOut) m_pSidecar->TakeOut (m_Buffer, nLength);
	else if (m_Role == RoleIn) m_pSidecar->InSent ();
	else m_pSidecar->m_Stats.nFbSent++;
	if (m_bRunning) Arm ();
}

CSidecarMIDIEP::CSidecarMIDIEP (const TUSBEndpointDescriptor *pDesc, CSidecarGadget *pGadget)
:	CDWUSBGadgetEndpoint (pDesc, pGadget), m_pSidecar (pGadget), m_bActive (FALSE), m_bBusy (FALSE), m_bHeld (FALSE)
{
}

void CSidecarMIDIEP::OnActivate (void)
{
	m_Wake.activated ();
	m_bActive = TRUE;
	m_bBusy = FALSE;
	m_bHeld = FALSE;
	if (GetDirection () == DirectionIn) m_pSidecar->HostUp (TRUE);	// the computer configured us: the queue starts empty
	if (GetDirection () == DirectionOut) BeginTransfer (TransferDataOut, m_Buffer, BufSize);
	else Kick ();
}

void CSidecarMIDIEP::OnDeactivate (void)
{
	m_bActive = FALSE;
	m_bBusy = FALSE;
	m_bHeld = FALSE;
	if (GetDirection () == DirectionIn) m_pSidecar->HostUp (FALSE);	// reset or deconfigured: idle again
	CancelTransfer ();
}

void CSidecarMIDIEP::Kick (void)
{
	if (!m_bActive || m_bBusy || GetDirection () != DirectionIn) return;
	unsigned n = m_pSidecar->MIDIForHost (m_Buffer, InMax);
	if (n == 0) return;
	m_bBusy = TRUE;
	BeginTransfer (TransferDataIn, m_Buffer, n);
}

void CSidecarMIDIEP::OnTransferComplete (boolean bIn, size_t nLength)
{
	if (!bIn)
	{
		m_pSidecar->MIDIFromHost (m_Buffer, nLength);
		// usbmidi=os: an OS file comes faster than the Rytm takes it; instead of dropping packets (nMidiFull), the
		// endpoint waits (the computer's transfer is NAKed) until core 0's loop has sent enough (Poll: Resume)
		if (m_pSidecar->m_Gate.Hold (m_pSidecar->ToRytmRoom ())) m_bHeld = TRUE;
		else if (m_bActive) BeginTransfer (TransferDataOut, m_Buffer, BufSize);
		return;
	}
	m_bBusy = FALSE;
	Kick ();
}

void CSidecarMIDIEP::Resume (void)
{
	if (!m_bHeld) return;
	m_bHeld = FALSE;
	if (m_bActive) BeginTransfer (TransferDataOut, m_Buffer, BufSize);
}

// ---- the USB-C network's endpoints (CDC-NCM, docs/usb-network.md) ----------------------------------------------

CNcmEP::CNcmEP (const TUSBEndpointDescriptor *pDesc, CSidecarGadget *pGadget, TRole Role)
:	CDWUSBGadgetEndpoint (pDesc, pGadget), m_pSidecar (pGadget), m_Role (Role),
	m_bActive (FALSE), m_bBusy (FALSE), m_bHeld (FALSE), m_bResuming (FALSE), m_nEP (pDesc->bEndpointAddress & 0x0F)
{
}

// a new configuration: the data interface at alt 0 (no SET_INTERFACE follows a reset); a resume without a reset: the
// link as it was, its transfers started again
void CNcmEP::OnActivate (void)
{
	m_pSidecar->NetTrace (CSidecarGadget::TrActivate, m_nEP | (m_Role << 8), m_bResuming);
	m_Wake.activated ();
	m_bActive = TRUE;
	m_bBusy = FALSE;
	m_bHeld = FALSE;
	if (!m_bResuming)
	{
		m_pSidecar->m_uchNetAlt = 0;
		m_pSidecar->m_bNetUp = FALSE;
		m_pSidecar->m_nNotify = 0;
		m_pSidecar->m_NcmCtl.reset ();
		return;
	}
	if (m_Role == RoleOut) ArmOut ();
	else Kick ();
}

void CNcmEP::OnDeactivate (void)
{
	m_pSidecar->NetTrace (CSidecarGadget::TrDeactivate, m_nEP | (m_Role << 8), IsTransferActive ());
	m_bActive = FALSE;
	m_bBusy = FALSE;
	m_bHeld = FALSE;
	Stop ();
}

// what is armed stopped and waited for (ep_stop.h): CancelTransfer alone panics ("EP7 disabled") once the core has
// disabled an armed bulk endpoint, as at a link change, a bus suspend and NetDetach
void CNcmEP::Stop (void)
{
	if (!IsTransferActive ()) return;
	m_pSidecar->NetTrace (CSidecarGadget::TrStop, m_nEP | (m_Role << 8));
	ep_stop::stop (*this, m_nEP, m_Role != RoleOut);
}

void CNcmEP::OnResume (void)
{
	m_bResuming = TRUE;
	m_Wake.wake (*this);
	m_bResuming = FALSE;
}

void CNcmEP::Kick (void)
{
	if (!m_bActive || m_bBusy || m_Role == RoleOut) return;
	unsigned n;
	if (m_Role == RoleIn) n = m_pSidecar->m_bNetUp ? m_pSidecar->NetForHost (m_Buffer) : 0;
	else n = m_pSidecar->NetNotification (m_Buffer);
	if (n == 0) return;
	m_pSidecar->NetTrace (CSidecarGadget::TrInArm, m_nEP | (m_Role << 8), n);
	m_bBusy = TRUE;
	BeginTransfer (TransferDataIn, m_Buffer, n);
}

void CNcmEP::ArmOut (void)
{
	const u32 nWhy = (!m_bActive ? 1 : 0) | (m_bBusy ? 2 : 0) | (m_bHeld ? 4 : 0) | (m_Role != RoleOut ? 8 : 0)
			 | (!m_pSidecar->m_bNetUp ? 16 : 0) | (!m_pSidecar->m_bNetAttached ? 32 : 0);
	m_pSidecar->NetTrace (CSidecarGadget::TrArmOut, m_nEP, nWhy);	// 0: armed, else why not
	if (nWhy) return;
	m_bBusy = TRUE;
	BeginTransfer (TransferDataOut, m_Buffer, ncm::kNtbOutMax);
}

void CNcmEP::Halt (void)
{
	Stop ();
	m_bBusy = FALSE;
	m_bHeld = FALSE;
	// SET_INTERFACE resets the host's data toggle: ours goes back to DATA0 too (the endpoint is disabled now)
	if (m_Role == RoleNotify) return;
	CDWHCIRegister Ctrl (m_Role == RoleIn ? DWHCI_DEV_IN_EP_CTRL (m_nEP) : DWHCI_DEV_OUT_EP_CTRL (m_nEP));
	Ctrl.Read ();
	Ctrl.And (~(DWHCI_DEV_EP_CTRL_EP_ENABLE | DWHCI_DEV_EP_CTRL_EP_DISABLE | DWHCI_DEV_EP_CTRL_CLEAR_NAK));	// (nothing armed)
	Ctrl.Or (DWHCI_DEV_EP_CTRL_SETDPID_D0);
	Ctrl.Write ();
}

void CNcmEP::Resume (void)
{
	if (!m_bHeld) return;
	m_pSidecar->NetTrace (CSidecarGadget::TrResume, m_pSidecar->m_NetRx.free ());
	m_bHeld = FALSE;
	ArmOut ();
}

void CNcmEP::OnTransferComplete (boolean bIn, size_t nLength)
{
	m_bBusy = FALSE;
	m_pSidecar->NetTrace (bIn ? CSidecarGadget::TrInDone : CSidecarGadget::TrOutDone, m_nEP | (m_Role << 8), nLength);
	if (m_Role == RoleOut)
	{
		m_pSidecar->NetFromHost (m_Buffer, nLength);
		// the reader (the network task) is behind: the computer's next block waits (NAKed) instead of being dropped
		// (one block holds at most kOutMaxDatagrams, GET_NTB_PARAMETERS)
		if (m_pSidecar->m_NetRx.free () < ncm::kOutMaxDatagrams)
		{
			m_bHeld = TRUE;
			m_pSidecar->m_NetStats.nRxHeld++;
			m_pSidecar->NetTrace (CSidecarGadget::TrHold, m_pSidecar->m_NetRx.free ());
		}
		else ArmOut ();
		return;
	}
	if (m_Role == RoleIn) m_pSidecar->m_NetStats.nTxBlocks++;
	Kick ();
}

// ---- the gadget ------------------------------------------------------------------------------------------------

static const unsigned TonePeriod[CSidecarGadget::ChIn - 2] = {480, 400, 320, 300, 240, 200, 192, 160, 150, 128};

CSidecarGadget::CSidecarGadget (CInterruptSystem *pInterrupt)
:	CDWUSBGadget (pInterrupt, HighSpeed),
	m_pIso {0, 0, 0, 0}, m_pIso2 {0, 0, 0, 0}, m_pMIDIOut (0), m_pMIDIIn (0), m_pNetNotify (0), m_pNetIn (0), m_pNetOut (0), m_nConfig (0),
	m_bNetWanted (FALSE), m_bNet (FALSE), m_bNetUp (FALSE), m_bNetAttached (TRUE), m_bNetLate (FALSE), m_bNetLateLogged (FALSE), m_bNetRxFlush (FALSE), m_uchNetAlt (0), m_nNotify (0), m_nNtbSeq (0),
	m_uchOutAlt (0), m_uchInAlt (0), m_bMac (TRUE), m_bTest (FALSE), m_bFake (FALSE), m_bRytmMIDI (FALSE),
	m_bMirror (FALSE), m_bMirUsed (FALSE),
	m_bUsbReboot (FALSE),
	m_nInHead (0), m_nInTail (0), m_nSrcFrames (0), m_nSrcTick (0),
	m_bSrcRytm (FALSE), m_nInPos (0), m_bInPrimed (FALSE), m_bInRunning (FALSE),
	m_nOutHead (0), m_nOutTail (0), m_bOutPriming (TRUE), m_nLevelQ8 (0), m_nSinkPos (0), m_nLastConsume (0),
	m_nLoopHead (0), m_nLoopTail (0), m_bLoopPriming (TRUE),
	m_bWinStarted (FALSE), m_bWinRytm (FALSE), m_nWinUFrames (0), m_nLastFrameNo (0), m_nWinQ16 (0),
	m_nFbBase (6 << 16),
	m_ToRytmFilter (true), m_ToHostFilter (false), m_bToRytmSysEx (FALSE),
	m_nQuietSecs (0), m_nLastIRQs (0), m_nLastTicks (0), m_nLastStamp (0)
{
	s_pThis = this;
	memset (&m_Pair, 0, sizeof m_Pair);
	memset (&m_Remembered, 0, sizeof m_Remembered);
	memset (&m_NextPair, 0, sizeof m_NextPair);
	memset (&m_SavePair, 0, sizeof m_SavePair);
	memset (m_SlotBox, 0, sizeof m_SlotBox);
	m_bTwo = m_bFn1 = m_bSavePair = m_bReplug = FALSE;
	m_nReplugAt = 0;
	m_nReplugs = 0;
	strcpy (m_Serial, RASPPI >= 5 ? "PI5" : "PI4");
	m_BoxName[0][0] = m_BoxName[1][0] = 0;
	for (unsigned k = 0; k < 2; k++)
	{
		m_Func[k] = {0, 0, 0, 0};
		m_Ch[k] = {0, 0, 0, 0};
		m_SlotFn[k] = m_TransportSlot[k] = -1;
	}
	memset (&m_Stats2, 0, sizeof m_Stats2);
	m_pPaths[0] = &m_ToRytmPath;
	m_pPaths[1] = &m_ToBox2Path;
	m_pCables = new usbmidi_cables::ToBoxes<MIDIQueue> (m_pPaths, 2);
	m_pUsbCNote = 0;
	m_Gate.SetMode (usbmidi_os::from_cmdline (CKernelOptions::Get ()->GetAppOptionString ("usbmidi"),
						  CKernelOptions::Get ()->GetAppOptionString ("osupdate")));
	m_bUsbReboot = CKernelOptions::Get ()->GetAppOptionDecimal ("usbreboot", 0) == 1;
#ifdef CIRCLE_GADGET_MIRROR
	memset (m_MirDev, 0, sizeof m_MirDev);
	m_nMirCfg = 0;
	memset (&m_MirLayout, 0, sizeof m_MirLayout);
	m_nMirStr = 0;
	for (unsigned k = 0; k < mirror::kMaxEps; k++) m_pMirEP[k] = 0;
	memset (m_MirAlt, 0, sizeof m_MirAlt);
	m_nMirInCh = m_nMirOutCh = 0;
	m_bMirHave = m_bMirBoxUp = m_bShowMirror = m_bSwitching = m_bSwitchTo = m_bMirKeep = FALSE;
	m_nSwitchAt = m_nBoxGoneAt = 0;
	m_nHoldSecs = CKernelOptions::Get ()->GetAppOptionDecimal ("mirrorhold", 10);	// seconds; 0..600
	if (m_nHoldSecs > 600) m_nHoldSecs = 600;
	{
		// mirrorname=off | TEXT (an underscore for a space; a space comes first): the default " (SC)"
		const char *pName = CKernelOptions::Get ()->GetAppOptionString ("mirrorname", 0);
		if (pName == 0) strcpy (m_MirName, " (SC)");
		else if (strcmp (pName, "off") == 0) m_MirName[0] = 0;
		else
		{
			unsigned n = 0;
			m_MirName[n++] = ' ';
			for (; *pName && n < sizeof m_MirName / 2; pName++) m_MirName[n++] = *pName == '_' ? ' ' : *pName;
			m_MirName[n] = 0;
		}
	}
	m_nMirInHead = m_nMirInTail = 0;
	m_MirExtra.clear ();
	m_nExtraOff = 0;
	m_bExtraOff = FALSE;
	// blocks between where the Pi's OUT stands and where the computer's per-block bytes go: about the OUT ring's
	// target (OutTarget, 48 frames), so the latency Overbridge measures matches the audio's; "late" in the mirror
	// line counts bytes that came too late for it
	m_nExtraMargin = CKernelOptions::Get ()->GetAppOptionDecimal ("mirrormargin", 8);
	if (m_nExtraMargin < 1 || m_nExtraMargin > 256) m_nExtraMargin = 8;
	memset (&m_CtlSetup, 0, sizeof m_CtlSetup);
	m_Ctl = mirror::Ctl ();
	memset (&m_MirStats, 0, sizeof m_MirStats);
#endif
	ApplyGate (m_ToRytmPath, m_Gate, FALSE);		// no IRQ yet
	ApplyGate (m_ToBox2Path, m_Gate, FALSE);
	memset (&m_Stats, 0, sizeof m_Stats);
#if RASPPI >= 5
	memset (m_nOutLast, 0, sizeof m_nOutLast);
#endif
	m_Stats.nRingMin = m_Stats.nInMin = ~0u;
	asm volatile ("mrs %0, cntfrq_el0" : "=r" (m_nCntFrq));
	asm volatile ("mrs %0, cntpct_el0" : "=r" (m_nT0));
	s_Device.idVendor = USB_GADGET_VENDOR_ID;
	// the USB-C network (usbnet_cfg.h): in the device unless usbnet=off; an OVERBRIDGE boot drops it again in Start
	m_bNetWanted = m_bNet = usbnet::parse_onoff (CKernelOptions::Get ()->GetAppOptionString ("usbnet"), true);
#ifndef CIRCLE_GADGET_MIRROR
	m_bNetWanted = m_bNet = FALSE;			// EP 7 IN + OUT on one number needs circle-gadget-mirror.patch
#endif
	m_NcmCtl.reset ();
	memset (&m_NetStats, 0, sizeof m_NetStats);
	memset (&m_NetLast, 0, sizeof m_NetLast);
	m_nNetLogSecs = 0;
	{
		// the cable's two MACs from the board's serial number: stable per board, locally administered
		u64 nSerial = 0;
		CBcmPropertyTags Tags;
		TPropertyTagSerial Serial;
		if (Tags.GetTag (PROPTAG_GET_BOARD_SERIAL, &Serial, sizeof Serial))
			nSerial = (u64) Serial.Serial[1] << 32 | Serial.Serial[0];
		usbnet::macs (nSerial, m_NetPiMac, m_NetHostMac);
		usbnet::mac_text (m_NetHostMac, m_NetHostMacText);
	}
	BuildDescriptor ();
	for (unsigned c = 0; c < ChIn; c++)
	{
		m_nPhase[c] = 0;
		m_pTone[c] = 0;
	}
	for (unsigned c = 0; c + 2 < ChIn; c++)
	{
		m_pTone[c] = new s32[TonePeriod[c]];
		sidecar_tone_table (TonePeriod[c], 0.25, m_pTone[c]);
	}
}

boolean CSidecarGadget::Start (void)
{
	m_nLastStamp = Now ();
#ifdef CIRCLE_GADGET_MIRROR
	if (m_bMirror)					// docs/usb-mirror.md, "What the filters cover"
		CLogger::Get ()->Write (From, LogWarning, "usb=mirror (usbmidi=os:%s): the box's vendor requests and async channel "
					"are relayed unfiltered; the OS-update filter covers MIDI only", OsUpdateName ());
#endif
	// the USB-C network only in CLASS COMPLIANT: an OVERBRIDGE boot shows the box itself soon (docs/usb-network.md); a later
	// switch keeps what this boot built
	if (m_bMirror && (m_bNet || m_bTwo))		// (and one box's device: the fallback shows the USB-C route's box only)
	{
		m_bNet = FALSE;
		BuildDescriptor ();
	}
	return Initialize ();				// usb=mirror too: the Sidecar device until the box has been read
}

// the functions for a pair (set false: the one-box device) and the descriptor: before Start, or off the bus (Replug)
void CSidecarGadget::ApplyPair (const core::usbpair::Pair &rPair)
{
	m_Pair = rPair;
	for (unsigned k = 0; k < 2; k++)
	{
		const uint8_t uchType = m_Pair.set ? m_Pair.box[k].type : 0;
		m_Ch[k] = sidecar_desc::channels (uchType);
		m_Func[k] = sidecar_desc::func_for (uchType);
		m_Fn[k].Setup (uchType);
		m_Fn[k].SetMac (m_bMac);
		if (m_Pair.set) core::usbpair::label (m_BoxName[k], sizeof m_BoxName[k], m_Pair, k);
		else m_BoxName[k][0] = 0;
	}
	BuildDescriptor ();
	MapSlots ();
}

void CSidecarGadget::SetPair (const core::usbpair::Pair &rPair)
{
	m_Remembered = rPair;
	ApplyPair (rPair);
	if (!m_Pair.set) return;
	const char *pWhy = m_bTwo ? 0 : m_bMirror ? "OVERBRIDGE mode"
#ifndef CIRCLE_GADGET_TWOBOX
			  : "no circle-gadget-twobox.patch in this build"
#endif
			  : "an unknown box";
	if (m_bTwo)
		CLogger::Get ()->Write (From, LogNotice, "two-box device for the pair %s + %s (serial %s, %u bytes): each function on "
					"its own box's slot, silent on the timer while its box is away", m_BoxName[0], m_BoxName[1],
					m_Serial, m_nConfig);
	else
		CLogger::Get ()->Write (From, LogWarning, "the pair %s + %s is remembered, but the device stays one box: %s", m_BoxName[0],
					m_BoxName[1], pWhy);
}

// m_SlotFn: each slot's box against the pair the device carries (IRQs masked, or before Start)
void CSidecarGadget::MapSlots (void)
{
	for (unsigned s = 0; s < 2; s++)
	{
		int k = -1;
		if (m_bTwo && core::usbpair::valid (m_SlotBox[s]))
			for (int f = 0; f < 2; f++)
				if (core::usbpair::same (m_Pair.box[f], m_SlotBox[s])) k = f;
		m_SlotFn[s] = k;
	}
}

int CSidecarGadget::SlotOfFunction (unsigned k) const
{
	for (unsigned s = 0; s < 2; s++)
		if (m_SlotFn[s] == (int) k) return (int) s;
	return -1;
}

// the slot of the box on cable k: the two-box device's function k, or the one-box device's host link (cable 0)
int CSidecarGadget::CableSlot (unsigned k) const
{
	if (m_bTwo) return SlotOfFunction (k);
	return k == 0 ? m_TransportSlot[0] : -1;
}

void CSidecarGadget::UsbCGone (int nSlot)
{
	if (nSlot >= 0 && m_pUsbCNote != 0) m_pUsbCNote (nSlot, 0, 0, 0);
}

// core 0's loop: the boxes in the slots and the transports' slots now. Q1 (keep the last pair, usbpair::decide): two boxes
// make the pair (saved when it changed), one box of the pair keeps it, another box alone forgets it.
void CSidecarGadget::UpdateBoxes (const core::usbpair::Box *pSlotBox, const int *pTransportSlot)
{
	boolean bBoxes = FALSE, bTransports = FALSE;
	for (unsigned s = 0; s < 2; s++)
	{
		bBoxes |= !core::usbpair::same (pSlotBox[s], m_SlotBox[s]);
		bTransports |= pTransportSlot[s] != m_TransportSlot[s];
	}
	if (!bBoxes && !bTransports) return;
	int OldCable[2] = {CableSlot (0), CableSlot (1)};
	EnterCritical ();
	for (unsigned s = 0; s < 2; s++)
	{
		m_SlotBox[s] = pSlotBox[s];
		m_TransportSlot[s] = pTransportSlot[s];
	}
	MapSlots ();
	// a transport now another cable's: its half-sent messages to the computer go (the filter follows one SysEx)
	if (bTransports || bBoxes) { m_ToHostFilter.Reset (); m_ToHostFilter2.Reset (); }
	LeaveCritical ();
	for (unsigned k = 0; k < 2; k++)		// a port whose box changed: what its routes hold released (S8l)
		if (OldCable[k] >= 0 && OldCable[k] != CableSlot (k)) UsbCGone (OldCable[k]);
	if (!bBoxes) return;

	core::usbpair::Box Attached[2];
	int n = 0;
	for (unsigned s = 0; s < 2; s++)
		if (core::usbpair::valid (pSlotBox[s])) Attached[n++] = pSlotBox[s];
	const core::usbpair::Decision d = core::usbpair::decide (m_Remembered, Attached, n);
	if (d.save)
	{
		m_bSavePair = TRUE;
		m_SavePair = d.pair;
	}
	m_Remembered = d.pair;
	core::usbpair::Pair Want = d.pair;
	if (d.shape != core::usbpair::kTwoBox) Want.set = false;
	// the device on the bus changes only when its bytes do: one box and no box are the same device (today's)
	const core::usbpair::Pair &Now = m_bReplug ? m_NextPair : m_Pair;
	boolean bChange = Want.set != Now.set || (Want.set && !core::usbpair::same (Want, Now));
	if (bChange && !m_bMirror) Replug (Want);
	else if (bChange) m_Pair = Want;		// OVERBRIDGE: kept for the next CLASS COMPLIANT device (the fallback stays one box)
}

boolean CSidecarGadget::TakePairSave (core::usbpair::Pair *pPair)
{
	if (!m_bSavePair) return FALSE;
	m_bSavePair = FALSE;
	*pPair = m_SavePair;
	return TRUE;
}

// task level: USB-C leaves the bus; Poll brings it back as the device for rTo 300 ms later (the computer sees a replug)
void CSidecarGadget::Replug (const core::usbpair::Pair &rTo)
{
	m_NextPair = rTo;
	char Name[2][40] = {"", ""};
	if (rTo.set) for (int k = 0; k < 2; k++) core::usbpair::label (Name[k], sizeof Name[k], rTo, k);
	CLogger::Get ()->Write (From, LogNotice, "usbpair: USB-C leaves the bus, back as %s%s%s%s", rTo.set ? "the two-box device for " : "the one-box device",
				Name[0], rTo.set ? " + " : "", Name[1]);
#if defined (CIRCLE_GADGET_MIRROR) && defined (CIRCLE_GADGET_TWOBOX)
	if (m_bReplug) return;				// off the bus already: it comes back as the newest
	if (m_bSwitching) { m_bReplug = TRUE; m_nReplugAt = Now (); return; }	// the mirror's switch is off the bus: after it
	SoftDisconnect ();
	m_bReplug = TRUE;
	m_nReplugAt = Now ();
#else
	CLogger::Get ()->Write (From, LogWarning, "usbpair: no soft connect in this build: the device changes at the next boot");
	m_Pair = rTo;
#endif
}

boolean CSidecarGadget::MirrorBuilt (void)
{
#ifdef CIRCLE_GADGET_MIRROR
	return TRUE;
#else
	return FALSE;
#endif
}

void CSidecarGadget::SetMirror (boolean bOn)
{
#ifdef CIRCLE_GADGET_MIRROR
	if (bOn == m_bMirror) return;
	m_bMirror = bOn;
	if (bOn)
	{
		m_bMirUsed = TRUE;
		CObUsb::MirrorWanted ();		// a box up now and not read is read; MirrorPoll shows it once it is (MirrorBoxUp)
		return;
	}
	if (m_bSwitching) m_bSwitchTo = FALSE;		// off the bus already: it comes back as the Sidecar device
	else if (m_bShowMirror)
	{
		CLogger::Get ()->Write (From, LogNotice, "usb=mirror: the mode is CLASS COMPLIANT: USB-C leaves the bus, back as the Sidecar device");
		MirrorSwitch (FALSE);
	}
#else
	(void) bOn;
#endif
}

boolean CSidecarGadget::MirrorShown (void) const
{
#ifdef CIRCLE_GADGET_MIRROR
	return m_bShowMirror;
#else
	return FALSE;
#endif
}

boolean CSidecarGadget::MirrorBoxThere (void) const
{
#ifdef CIRCLE_GADGET_MIRROR
	return m_bMirBoxUp;
#else
	return FALSE;
#endif
}

boolean CSidecarGadget::MirrorSwitching (void) const
{
#ifdef CIRCLE_GADGET_MIRROR
	return m_bSwitching;
#else
	return FALSE;
#endif
}

u64 CSidecarGadget::Now (void)
{
	u64 t;
	asm volatile ("isb; mrs %0, cntpct_el0" : "=r" (t));
	return t;
}

u64 CSidecarGadget::TimerQ16 (void)
{
	return (u64) ((unsigned __int128) (Now () - m_nT0) * (48000u << 16) / m_nCntFrq);
}

void CSidecarGadget::AddEndpoints (void)
{
#ifdef CIRCLE_GADGET_MIRROR
	if (m_bShowMirror) { MirrorAddEndpoints (); return; }
#endif
	m_pIso[EPOut] = new CSidecarIsoEP ((const TUSBEndpointDescriptor *) &m_Config[m_Desc.out], this, CSidecarIsoEP::RoleOut);
	m_pIso[EPFeedback] = new CSidecarIsoEP ((const TUSBEndpointDescriptor *) &m_Config[m_Desc.fb], this,
					       CSidecarIsoEP::RoleFeedback);
	m_pIso[EPIn] = new CSidecarIsoEP ((const TUSBEndpointDescriptor *) &m_Config[m_Desc.in], this, CSidecarIsoEP::RoleIn);
	if (m_bTwo)
	{
		m_pIso2[EPOut] = new CSidecarIsoEP ((const TUSBEndpointDescriptor *) &m_Config[m_Desc.fn2.out], this, CSidecarIsoEP::RoleOut, 1);
		m_pIso2[EPFeedback] = new CSidecarIsoEP ((const TUSBEndpointDescriptor *) &m_Config[m_Desc.fn2.fb], this,
							CSidecarIsoEP::RoleFeedback, 1);
		m_pIso2[EPIn] = new CSidecarIsoEP ((const TUSBEndpointDescriptor *) &m_Config[m_Desc.fn2.in], this, CSidecarIsoEP::RoleIn, 1);
	}
	m_pMIDIOut = new CSidecarMIDIEP ((const TUSBEndpointDescriptor *) &m_Config[m_Desc.midi_out], this);
	m_pMIDIIn = new CSidecarMIDIEP ((const TUSBEndpointDescriptor *) &m_Config[m_Desc.midi_in], this);
	if (m_bNet)
	{
		m_pNetNotify = new CNcmEP ((const TUSBEndpointDescriptor *) &m_Config[m_Desc.net.notify], this, CNcmEP::RoleNotify);
		m_pNetIn = new CNcmEP ((const TUSBEndpointDescriptor *) &m_Config[m_Desc.net.in], this, CNcmEP::RoleIn);
		m_pNetOut = new CNcmEP ((const TUSBEndpointDescriptor *) &m_Config[m_Desc.net.out], this, CNcmEP::RoleOut);
	}
}

void CSidecarGadget::OnSuspend (void)
{
	// task level (UpdatePlugAndPlay, SoftConnect): the endpoints go, so does the computer. The pointers are taken with IRQs
	// masked first: the xHCI IRQ reaches the endpoints through them (FromRytmMIDI, MirrorAudioIn)
	CSidecarIsoEP *pIso[4], *pIso2[4];
	CSidecarMIDIEP *pMIDIOut, *pMIDIIn;
	CNcmEP *pNet[3];
#ifdef CIRCLE_GADGET_MIRROR
	CMirrorEP *pMir[mirror::kMaxEps];
#endif
	EnterCritical ();
	HostUp (FALSE);
	m_bNetUp = FALSE;				// the network's link goes with the configuration
	m_uchNetAlt = 0;
	m_nNotify = 0;
	pNet[0] = m_pNetNotify; pNet[1] = m_pNetIn; pNet[2] = m_pNetOut;
	m_pNetNotify = m_pNetIn = m_pNetOut = 0;
	for (unsigned i = 0; i < 4; i++) { pIso[i] = m_pIso[i]; m_pIso[i] = 0; pIso2[i] = m_pIso2[i]; m_pIso2[i] = 0; }
	pMIDIOut = m_pMIDIOut;
	pMIDIIn = m_pMIDIIn;
	m_pMIDIOut = m_pMIDIIn = 0;
#ifdef CIRCLE_GADGET_MIRROR
	for (unsigned k = 0; k < mirror::kMaxEps; k++) { pMir[k] = m_pMirEP[k]; m_pMirEP[k] = 0; }
#endif
	LeaveCritical ();
	for (unsigned i = 1; i < 4; i++) { delete pIso[i]; delete pIso2[i]; }
	delete pMIDIOut;
	delete pMIDIIn;
	for (unsigned k = 0; k < 3; k++) delete pNet[k];
#ifdef CIRCLE_GADGET_MIRROR
	for (unsigned k = 0; k < mirror::kMaxEps; k++) delete pMir[k];
#endif
}

int CSidecarGadget::OnClassOrVendorRequest (const TSetupData *pSetup, u8 *pData)
{
#ifdef CIRCLE_GADGET_MIRROR
	if (m_bShowMirror) return -1;			// every one was deferred (OnControlRequest); this is a leftover: STALL
#endif
	// the USB-C network's requests (ncm_ntb.h): class, to the communication interface. A host-to-device one comes here
	// after its status stage (Circle's EP0), so a refused value cannot STALL any more: it is left unchanged
	if (m_bNet && (pSetup->bmRequestType & 0x7F) == 0x21 && (pSetup->wIndex & 0xFF) == m_Desc.net_iface)
	{
		const boolean bIn = (pSetup->bmRequestType & REQUEST_IN) != 0;
		int n = m_NcmCtl.request (pSetup->bmRequestType, pSetup->bRequest, pSetup->wValue, pSetup->wLength,
					  bIn ? 0 : pData, bIn ? pData : 0);
		if (n < 0) m_NetStats.nBadReq++;
		else m_NetStats.nReq++;
		return n;
	}
	if (!(pSetup->bmRequestType & REQUEST_IN)) return 0;		// SET CUR: one fixed rate, accepted
	unsigned n = 0;
	// a function's clock entity (box 1's 0x10 on interface 0, box 2's 0x20 on 5): one fixed 48 kHz rate for both
	if (((pSetup->wIndex & 0xFF) == 0 && (pSetup->wIndex >> 8) == 0x10)
	    || (m_bTwo && (pSetup->wIndex & 0xFF) == sidecar_desc::kAudio2Of2.iface && (pSetup->wIndex >> 8) == sidecar_desc::kAudio2Of2.clock))
	{
		u8 uchCS = pSetup->wValue >> 8;
		if (pSetup->bRequest == 1 && uchCS == 1) { const u8 v[] = {U32 (48000)}; memcpy (pData, v, n = 4); }
		else if (pSetup->bRequest == 1 && uchCS == 2) { pData[0] = 1; n = 1; }
		else if (pSetup->bRequest == 2 && uchCS == 1)
		{
			const u8 v[] = {U16 (1), U32 (48000), U32 (48000), U32 (0)};
			memcpy (pData, v, n = 14);
		}
	}
	if (n == 0) { m_Stats.nBadReq++; return -1; }
	m_Stats.nReq++;
	return n > pSetup->wLength ? pSetup->wLength : n;
}

void CSidecarGadget::OutReset (void)
{
	m_nOutHead = m_nOutTail = 0;
	m_bOutPriming = TRUE;
	m_nLevelQ8 = 0;
	m_nLoopHead = m_nLoopTail = 0;
	m_bLoopPriming = TRUE;
}

boolean CSidecarGadget::OnSetInterface (u8 uchInterface, u8 uchAlt)
{
	if (m_bNet) NetTrace (TrSetIntf, uchInterface, uchAlt);
#ifdef CIRCLE_GADGET_MIRROR
	if (m_bShowMirror) return MirrorSetInterface (uchInterface, uchAlt);
#endif
	if (uchInterface == 0 || uchInterface == 3 || uchInterface == 4 || (m_bTwo && uchInterface == 5)) return uchAlt == 0;
	if (m_bNet && uchInterface == m_Desc.net_iface) return uchAlt == 0;
	if (uchInterface >= m_Desc.ifaces) return FALSE;
	if (uchAlt > ((uchInterface == 2 || (m_bTwo && uchInterface == 7)) && s_bStereo ? 2 : 1)) return FALSE;
	if (m_bNet && uchInterface == m_Desc.net_iface + 1)
	{
		NetSetAlt (uchAlt);
		return TRUE;
	}
	// a function on uac2_fn.h: box 2's (6 OUT, 7 IN), box 1's when the pair has no Rytm first (1, 2)
	if (m_bTwo && (uchInterface == 6 || uchInterface == 7 || (m_bFn1 && (uchInterface == 1 || uchInterface == 2))))
	{
		const unsigned k = uchInterface >= 6 ? 1 : 0;
		CSidecarIsoEP **pEP = k ? m_pIso2 : m_pIso;
		if (pEP[EPOut] == 0 || pEP[EPFeedback] == 0 || pEP[EPIn] == 0) return FALSE;
		if (uchInterface == 1 || uchInterface == 6)
		{
			m_Fn[k].SetOutAlt (uchAlt);
			if (uchAlt) { pEP[EPOut]->Start (); pEP[EPFeedback]->Start (); }
			else { pEP[EPOut]->Stop (); pEP[EPFeedback]->Stop (); }
		}
		else
		{
			m_Fn[k].SetInAlt (uchAlt, Clk ());
			if (uchAlt) pEP[EPIn]->Start ();
			else pEP[EPIn]->Stop ();
		}
		return TRUE;
	}
	if (uchInterface == 1)
	{
		m_uchOutAlt = uchAlt;
		OutReset ();
		m_bWinStarted = FALSE;
		if (uchAlt) { m_pIso[EPOut]->Start (); m_pIso[EPFeedback]->Start (); }
		else { m_pIso[EPOut]->Stop (); m_pIso[EPFeedback]->Stop (); }
		return TRUE;
	}
	if (uchInterface == 2)
	{
		m_uchInAlt = uchAlt;
		if (uchAlt)
		{
			// the IN ring trimmed to its target: the stream starts with a short delay, not the backlog
			while (m_nInHead - m_nInTail > InTarget) m_nInTail++;
			m_bInPrimed = FALSE;
			m_bInRunning = FALSE;
			m_nInPos = (TimerQ16 () >> 16) - Nominal;
			m_pIso[EPIn]->Start ();
		}
		else m_pIso[EPIn]->Stop ();
		return TRUE;
	}
	return FALSE;
}

int CSidecarGadget::OnGetInterface (u8 uchInterface)
{
#ifdef CIRCLE_GADGET_MIRROR
	if (m_bShowMirror) return uchInterface < m_MirLayout.ifaces ? m_MirAlt[uchInterface] : -1;
#endif
	if (m_bFn1 && uchInterface == 1) return m_Fn[0].OutAlt ();
	if (m_bFn1 && uchInterface == 2) return m_Fn[0].InAlt ();
	if (uchInterface == 1) return m_uchOutAlt;
	if (uchInterface == 2) return m_uchInAlt;
	if (m_bTwo && uchInterface == 6) return m_Fn[1].OutAlt ();
	if (m_bTwo && uchInterface == 7) return m_Fn[1].InAlt ();
	if (m_bNet && uchInterface == m_Desc.net_iface + 1) return m_uchNetAlt;
	return uchInterface < m_Desc.ifaces ? 0 : -1;
}

// ---- audio: the engine's side ----------------------------------------------------------------------------------

void CSidecarGadget::InPush (const s32 *pFrame)
{
	if (m_nInHead - m_nInTail >= Ring)
	{
		if (m_uchInAlt && m_bInRunning && !m_bTest) m_Stats.nInOver++;	// lost while the computer reads them
		m_nInTail++;					// the oldest goes (no reader yet: InSent trims)
	}
	memcpy (m_InRing[m_nInHead % Ring], pFrame, sizeof m_InRing[0]);
	m_nInHead++;
}

void CSidecarGadget::FromRytmBlock (const u8 *pBlock)
{
#ifdef CIRCLE_GADGET_MIRROR
	if (m_bShowMirror) { MirrorAudioIn (pBlock); return; }
#endif
	for (int f = 0; f < ob::kFramesPerBlock; f++)
	{
		s32 Frame[12];
		for (int c = 0; c < 12; c++) Frame[c] = ob::block_sample (pBlock, ob::kChannels, f, c) >> 8;	// 24-bit
		InPush (Frame);
	}
	m_nSrcFrames += ob::kFramesPerBlock;
	m_nSrcTick = Now ();
	m_bSrcRytm = TRUE;
}

void CSidecarGadget::FromEngine (const s32 (*pFrames)[12], unsigned n)
{
#ifdef CIRCLE_GADGET_MIRROR
	if (m_bShowMirror) return;			// usb=mirror, the box shown: its own blocks, or nothing
#endif
	EnterCritical ();
	if (Now () - m_nSrcTick > m_nCntFrq / 50 || !m_bSrcRytm)	// the Rytm, when it streams, wins
	{
		for (unsigned f = 0; f < n; f++)
		{
			s32 Frame[12];
			for (int c = 0; c < 12; c++) Frame[c] = pFrames[f][c] >> 8;
			InPush (Frame);
		}
		m_nSrcFrames += n;
		m_nSrcTick = Now ();
		m_bSrcRytm = FALSE;
	}
	LeaveCritical ();
}

// One OUT block toward the Rytm (or the self-test): the computer's frames added.
void CSidecarGadget::ToRytm (s32 (*F)[12], unsigned n, boolean bTask)
{
	if (bTask) EnterCritical ();
	for (unsigned f = 0; f < n; f++)
	{
		if (m_bTest || !m_uchOutAlt) continue;
		unsigned nLevel = m_nOutHead - m_nOutTail;
		if (m_bOutPriming)
		{
			if (nLevel < OutTarget) continue;
			m_bOutPriming = FALSE;
		}
		if (nLevel == 0)
		{
			m_Stats.nOutUnder++;
			m_bOutPriming = TRUE;
			continue;
		}
		const s32 *pMac = m_OutRing[m_nOutTail++ % Ring];
		if (!m_bMac) continue;
		for (unsigned c = 0; c < ChOut; c++)
		{
			s32 a = pMac[c] < 0 ? -pMac[c] : pMac[c];
			if ((unsigned) a > m_Stats.nMacPeak) m_Stats.nMacPeak = a;
			s64 v = (s64) F[f][c] + ((s64) pMac[c] << 8);
			F[f][c] = v > 0x7FFFFFFF ? 0x7FFFFFFF : v < -0x7FFFFFFFLL - 1 ? (s32) 0x80000000 : (s32) v;
		}
	}
	m_nLastConsume = Now ();
	if (bTask) LeaveCritical ();
}

// ---- audio: the computer's side (gadget IRQ) -------------------------------------------------------------------

void CSidecarGadget::TakeOut (const u8 *p, size_t nLength)
{
	m_Stats.nOutPkts++;
	if (nLength % (ChOut * 3)) m_Stats.nOutBad++;
	unsigned n = nLength / (ChOut * 3);
	if (n + 1 == Nominal) m_Stats.nOutHist[0]++;
	else if (n == Nominal) m_Stats.nOutHist[1]++;
	else if (n == Nominal + 1) m_Stats.nOutHist[2]++;
	m_Stats.nOutFrames += n;
	for (unsigned f = 0; f < n; f++, p += ChOut * 3)
	{
		s32 Frame[ChOut];
		for (unsigned c = 0; c < ChOut; c++)
			Frame[c] = (s32) ((p[3 * c] << 8) | (p[3 * c + 1] << 16) | (p[3 * c + 2] << 24)) >> 8;
		if (m_bTest)
		{
#if RASPPI >= 5
			for (unsigned c = 0; c < ChOut; c++)
			{
				unsigned a = Frame[c] < 0 ? -Frame[c] : Frame[c];
				if (a > m_Stats.nOutPeak[c]) m_Stats.nOutPeak[c] = a;
				if (m_nOutLast[c] <= 0 && Frame[c] > 0) m_Stats.nOutCross[c]++;
				m_nOutLast[c] = Frame[c];
			}
#endif
			if (m_nLoopHead - m_nLoopTail >= Ring) { m_Stats.nOutOver++; continue; }
			m_LoopRing[m_nLoopHead % Ring][0] = Frame[0];
			m_LoopRing[m_nLoopHead % Ring][1] = Frame[ChOut - 1];
			m_nLoopHead++;
			continue;
		}
		if (m_nOutHead - m_nOutTail >= Ring) { m_Stats.nOutOver++; continue; }
		memcpy (m_OutRing[m_nOutHead % Ring], Frame, sizeof Frame);
		m_nOutHead++;
	}
}

// IN packet sent (gadget IRQ). The first one of a stream: the computer polls IN some 10-20 ms after SET_INTERFACE,
// and the Rytm's frames meanwhile fill the ring (512 frames, then the oldest go). The ring is trimmed to its target
// here, once, so the stream goes on from InTarget frames behind the Rytm, not from a full ring that overflows on
// every block until 13-frame packets drain it (~120 ms of drops, counted as IN over, and 10 ms of extra latency).
void CSidecarGadget::InSent (void)
{
	m_Stats.nInPkts++;
	if (m_bInRunning) return;
	m_bInRunning = TRUE;
	while (m_nInHead - m_nInTail > InTarget) m_nInTail++;
}

static inline void Put24 (u8 *&p, s32 v)	{ *p++ = v; *p++ = v >> 8; *p++ = v >> 16; }

unsigned CSidecarGadget::FillIn (u8 *p)
{
	const boolean bSource = !m_bTest && Now () - m_nSrcTick < m_nCntFrq / 50;	// a source within 20 ms
	unsigned n = Nominal;
	if (bSource)
	{
		unsigned nLevel = m_nInHead - m_nInTail;
		if (nLevel < m_Stats.nInMin) m_Stats.nInMin = nLevel;
		if (nLevel > m_Stats.nInMax) m_Stats.nInMax = nLevel;
		if (!m_bInPrimed && nLevel >= InTarget) m_bInPrimed = TRUE;
		if (nLevel > InTarget + 7) n = Nominal + 1;
		else if (nLevel < InTarget - 7) n = Nominal - 1;
		m_nInPos = (TimerQ16 () >> 16) - Nominal;		// ready for a fall-back to the timer
	}
	else
	{
		// the generic timer: the frames it made due, 11..13
		u64 nDue = TimerQ16 () >> 16;
		s64 d = (s64) (nDue - m_nInPos);
		if (d > (s64) (8 * Nominal) || d < -(s64) (8 * Nominal)) { m_nInPos = nDue - Nominal; d = Nominal; }
		n = d < (s64) Nominal - 1 ? Nominal - 1 : d > (s64) Nominal + 1 ? Nominal + 1 : (unsigned) d;
		m_nInPos += n;
	}
	m_Stats.nInHist[n - (Nominal - 1)]++;
	m_Stats.nInFrames += n;

	const unsigned nCh = m_uchInAlt == 2 ? kStereoCh : ChIn;	// alt 2: channels 1-2 of every frame
	for (unsigned f = 0; f < n; f++)
	{
		if (m_bTest)
		{
			// tones on 1..N-2, the loopbacks of OUT 1 and OUT 12 on N-1, N
			for (unsigned c = 0; c + 2 < ChIn; c++)
			{
				if (c < nCh) Put24 (p, m_pTone[c] ? m_pTone[c][m_nPhase[c]] : 0);
				if (m_pTone[c] && ++m_nPhase[c] == TonePeriod[c]) m_nPhase[c] = 0;
			}
			s32 a = 0, b = 0;
			unsigned nLevel = m_nLoopHead - m_nLoopTail;
			if (m_bLoopPriming && m_uchOutAlt && nLevel >= OutTarget) m_bLoopPriming = FALSE;
			if (!m_bLoopPriming)
			{
				if (nLevel == 0) { m_Stats.nOutUnder++; m_bLoopPriming = TRUE; }
				else
				{
					a = m_LoopRing[m_nLoopTail % Ring][0];
					b = m_LoopRing[m_nLoopTail % Ring][1];
					m_nLoopTail++;
				}
			}
			if (nCh == ChIn) { Put24 (p, a); Put24 (p, b); }
			continue;
		}
		const s32 *pFrame = 0;
		if (bSource && m_bInPrimed)
		{
			if (m_nInHead != m_nInTail) pFrame = m_InRing[m_nInTail++ % Ring];
			else { m_Stats.nInUnder++; m_bInPrimed = FALSE; }
		}
		for (unsigned c = 0; c < nCh; c++) Put24 (p, pFrame ? pFrame[c] : 0);
	}
	return n * nCh * 3;
}

// Every feedback packet (1 ms): the source's frames (the Rytm's, the stand-in's, else the generic timer's) against
// the host's microframes, and the OUT ring's level. Without a consumer of OUT the ring drains at the timer's rate.
unsigned CSidecarGadget::Feedback (unsigned nFrame)
{
	u64 nNow = Now ();
	const boolean bSource = !m_bTest && nNow - m_nSrcTick < m_nCntFrq / 50;
	u64 q = bSource ? m_nSrcFrames << 16 : TimerQ16 ();
	const unsigned nWindow = bSource ? 65536 : 8192;
	if (!m_bWinStarted || m_bWinRytm != bSource)
	{
		m_bWinStarted = TRUE;
		m_bWinRytm = bSource;
		m_nWinQ16 = q;
		m_nWinUFrames = 0;
	}
	else
	{
		m_nWinUFrames += (nFrame - m_nLastFrameNo) & 0x3FFF;
		if (m_nWinUFrames >= nWindow)
		{
			m_nFbBase = (unsigned) ((q - m_nWinQ16) / m_nWinUFrames);
			m_nWinQ16 = q;
			m_nWinUFrames = 0;
		}
	}
	m_nLastFrameNo = nFrame;

	// the ring this feedback serves: the loopback ring (test) or the OUT ring
	unsigned *pHead = m_bTest ? &m_nLoopHead : &m_nOutHead, *pTail = m_bTest ? &m_nLoopTail : &m_nOutTail;
	boolean *pPriming = m_bTest ? &m_bLoopPriming : &m_bOutPriming;
	u64 nDue = TimerQ16 () >> 16;
	boolean bConsumer = m_bTest ? m_uchInAlt : nNow - m_nLastConsume < m_nCntFrq / 50;
	if (!bConsumer)
	{
		s64 d = (s64) (nDue - m_nSinkPos);
		if (d < 0 || d > 4096) d = 0;
		for (s64 i = 0; i < d; i++)
		{
			unsigned nLevel = *pHead - *pTail;
			if (*pPriming && nLevel >= OutTarget) *pPriming = FALSE;
			if (*pPriming) break;
			if (nLevel == 0) { *pPriming = TRUE; break; }
			(*pTail)++;
		}
	}
	m_nSinkPos = nDue;

	unsigned nLevel = *pHead - *pTail;
	if (nLevel < m_Stats.nRingMin) m_Stats.nRingMin = nLevel;
	if (nLevel > m_Stats.nRingMax) m_Stats.nRingMax = nLevel;
	m_nLevelQ8 += ((s32) (nLevel << 8) - m_nLevelQ8) >> 3;
	s32 nCorr = 0;
	if (!*pPriming)
	{
		nCorr = (s32) (((s64) ((s32) OutTarget * 256 - m_nLevelQ8) * 65536) / (8000 * 256));
		s32 nLim = m_nFbBase / 200;
		if (nCorr > nLim) nCorr = nLim;
		if (nCorr < -nLim) nCorr = -nLim;
	}
	unsigned v = (m_nFbBase + nCorr) << 1;			// per packet (2 microframes)
	m_Stats.nFb = v;
	return v;
}

// The two-box device's boxes (ob_usb.cpp's per-slot targets, xHCI IRQ): a slot's IN block to its function, its OUT fill
// from its function. Box 1 of a pair with a Rytm first takes today's Rytm path (FromRytmBlock, ToRytm); a box that is
// none of the pair's (a third, or one plugged before the replug to its pair) is counted and left out.
void CSidecarGadget::FromSlotBlock (unsigned nSlot, const u8 *pBlock)
{
	const int k = nSlot < 2 ? m_SlotFn[nSlot] : -1;
	if (k < 0) { m_Stats2.nNoFn++; return; }
	if (!OnFn ((unsigned) k)) { FromRytmBlock (pBlock); return; }
	s32 Wide[ob::kFramesPerBlock][12];
	for (int f = 0; f < ob::kFramesPerBlock; f++)
		for (int c = 0; c < 12; c++) Wide[f][c] = ob::block_sample (pBlock, ob::kChannels, f, c);
	m_Fn[k].FromBlock (&Wide[0][0], ob::kFramesPerBlock, Clk ());
}

void CSidecarGadget::ToSlot (unsigned nSlot, s32 (*F)[12], unsigned n)
{
	const int k = nSlot < 2 ? m_SlotFn[nSlot] : -1;
	if (k < 0) return;
	if (!OnFn ((unsigned) k)) { ToRytm (F, n, FALSE); return; }
	m_Fn[k].ToBox (F, n, Clk ());
}

// ---- MIDI ------------------------------------------------------------------------------------------------------

void CSidecarGadget::ToHost (const u8 *p)
{
	switch (m_ToHost.Push (p))
	{
	case ToHostQueue<MIDIQueue>::kQueued:	m_Stats.nMidiToHost++; break;
	case ToHostQueue<MIDIQueue>::kFull:	m_Stats.nMidiFull++; break;	// a computer is there and not reading
	default:				break;				// no computer: not queued, not counted
	}
}

// the computer configured (or lost) the MIDI IN endpoint: IRQ level, or OnSuspend's task level with IRQs masked.
// Up empties the queue (no backlog of old messages for a new computer), Down too (and back to idle)
void CSidecarGadget::HostUp (boolean bUp)
{
	if (bUp) m_ToHost.Up ();
	else
	{
		m_ToHost.Down ();
		for (unsigned k = 0; k < 2; k++) UsbCGone (CableSlot (k));	// the ports went with the computer (S8l)
	}
}

unsigned CSidecarGadget::MIDIForHost (u8 *pBuffer, unsigned nMax)
{
	return m_ToHost.Pop (pBuffer, nMax);
}

// the computer's packets (gadget IRQ) -> the Rytm-bound filter -> the queue core 0's loop
// sends from
void CSidecarGadget::MIDIFromHost (const u8 *pBuffer, size_t nLength)
{
	for (size_t i = 0; i + 4 <= nLength; i += 4)
	{
		if (pBuffer[i] == 0) continue;				// padding
		const unsigned nCable = pBuffer[i] >> 4;
		// the note routes (S8l): a channel message on a port, with that port's box (its slot); a tap, nothing consumed
		const u8 uchCin = pBuffer[i] & 0x0F;
		if (m_pUsbCNote != 0 && uchCin >= 0x8 && uchCin <= 0xE && nCable < 2)
		{
			const int nSlot = CableSlot (nCable);
			if (nSlot >= 0) { m_pUsbCNote (nSlot, pBuffer[i + 1], pBuffer[i + 2], pBuffer[i + 3]); m_Stats2.nNotes++; }
		}
		// the two-box device: cable k is box k's port (usbmidi_cables.h), each into its own path (filter, queue, SysEx)
		if (m_bTwo)
		{
			if (nCable < 2) m_Stats2.nMidiFromHost[nCable]++;
			if (m_bUsbReboot && nCable == 0) m_Reboot.Feed (pBuffer + i);	// the reboot request on either port
			if (m_bUsbReboot && nCable == 1) m_Reboot2.Feed (pBuffer + i);
			if (!m_pCables->FromHost (pBuffer + i)) m_Stats.nMidiFull++;
			continue;
		}
		if (nCable != 0) { m_Stats2.nMidiNoBox++; continue; }	// the one-box device has one cable
		m_Stats.nMidiFromHost++;
		if (m_bUsbReboot) m_Reboot.Feed (pBuffer + i);		// the request is a host-link SysEx: dropped below
		if (!m_ToRytmPath.FromHost (pBuffer + i)) m_Stats.nMidiFull++;
	}
}

// the Rytm's packets (xHCI IRQ, or the fake loop with IRQs masked) -> the computer-bound filter -> the IN queue
void CSidecarGadget::FromRytmMIDI (const u8 *pPacket)
{
#ifdef CIRCLE_GADGET_MIRROR
	if (m_bTwo && !m_bShowMirror) { FromBoxMIDI (0, pPacket); return; }	// the host link's box: its own cable
#else
	if (m_bTwo) { FromBoxMIDI (0, pPacket); return; }
#endif
	if (!m_ToHost.IsUp () && !m_ToHostFilter.InSysEx ()) return;	// no computer: nothing to filter, queue or kick
	m_ToHostFilter.Feed (pPacket, [this] (const u8 *p) { ToHost (p); });
	if (m_pMIDIIn) m_pMIDIIn->Kick ();
}

// the two-box device: transport t's box's packets -> its cable's computer-bound filter -> stamped with the cable -> the IN
// queue (xHCI IRQ, or the fake loop with IRQs masked). A transport whose box is none of the pair's: dropped, counted
void CSidecarGadget::FromBoxMIDI (unsigned t, const u8 *pPacket)
{
	const int nSlot = t < 2 ? m_TransportSlot[t] : -1;
	const int k = nSlot >= 0 && nSlot < 2 ? m_SlotFn[nSlot] : -1;
	if (k < 0) { m_Stats2.nMidiNoBox++; return; }
	MidiFilter &rFilter = k ? m_ToHostFilter2 : m_ToHostFilter;
	if (!m_ToHost.IsUp () && !rFilter.InSysEx ()) return;
	rFilter.Feed (pPacket, [this, k] (const u8 *p)
	{
		u8 q[4];
		usbmidi_cables::ToCable (p, (unsigned) k, q);
		m_Stats2.nMidiToHost[k]++;
		ToHost (q);
	});
	if (m_pMIDIIn) m_pMIDIIn->Kick ();
}

void CSidecarGadget::MIDIToComputer (u32 nPacket)
{
	if (!m_ToHost.IsUp ()) return;			// no computer (a plain read: the flag only changes at IRQ level)
	u8 p[4];
	memcpy (p, &nPacket, 4);
	EnterCritical ();				// the queue's other producer is the xHCI IRQ (FromRytmMIDI)
	ToHost (p);
	LeaveCritical ();
}

boolean CSidecarGadget::TakeReboot (void)
{
	if (!m_Reboot.Matched () && !m_Reboot2.Matched ()) return FALSE;
	m_Reboot.Clear ();
	m_Reboot2.Clear ();
	return TRUE;
}

// the filter's pass from m_Gate, in one step with the cut (both under the gadget IRQ's mask): no packet of the old
// pass state's SysEx gets in between. bCut: everything on its way to the Rytm (or the emulator) is dropped - the queue,
// the rest of the SysEx in the filter, the half-sent state - and a held OUT endpoint is re-armed (the queue is empty)
void CSidecarGadget::UpdateOsPass (boolean bCut, const char *pWhy)
{
	unsigned n = 0;
	EnterCritical ();					// the filter and the queue's producer run in the gadget IRQ
	n = ApplyGate (m_ToRytmPath, m_Gate, bCut);		// the pass turning on: a new start first (usbmidi_os_path.h)
	n += ApplyGate (m_ToBox2Path, m_Gate, bCut);		// box 2's path (the two-box device) follows the same setting
	if (bCut && m_pMIDIOut != 0) m_pMIDIOut->Resume ();
	LeaveCritical ();
	if (bCut) CLogger::Get ()->Write (From, LogNotice, "usbmidi=os: %s: the computer's MIDI on its way to the Rytm dropped (%u packets)",
					  pWhy, n);
}

// a send of the computer's packets failed (the USB merge, the TCP link): they are gone
void CSidecarGadget::ComputerSendFailed (void)
{
	OsLost (TRUE, "a send to the Rytm failed");
}

void CSidecarGadget::RytmMIDIConnected (boolean bOn)
{
	if (m_bRytmMIDI && !bOn) OsLost (FALSE, "the Rytm stopped taking MIDI");	// what waits is drained (Poll)
	m_bRytmMIDI = bOn;
}

// usbmidi=os:, an upgrade under way and data lost on the way: rather than let the rest through with a hole in it, the
// path is cut and OS messages are dropped until the computer has sent none for OsGate::kQuietUs (Poll), loudly
void CSidecarGadget::OsLost (boolean bSendFailed, const char *pWhy)
{
	if (!m_Gate.Lost (bSendFailed, m_ToRytmPath.Busy (), m_ToRytmPath.Filter ().OsMessages (), CTimer::GetClockTicks ()))
		return;
	UpdateOsPass (TRUE, "an OS upgrade aborted");
	CLogger::Get ()->Write (From, LogError, "usbmidi=os: OS upgrade ABORTED: %s during it, part of the image is lost. "
				"The Rytm did not get the whole OS: start the upgrade again (OS messages are dropped until the "
				"computer stops sending them for %u s)", pWhy, OsGate::kQuietUs / 1000000);
}

// core 0's loop, at the switch itself (kernel.cpp UseLink, before the next Poll of either link)
void CSidecarGadget::SetLinkTcp (boolean bTcp)
{
	if (bTcp == m_Gate.Tcp ()) return;
	boolean bCut = m_Gate.SetLink (bTcp);
	// an upgrade under way is aborted (also with on, where the pass stays): the rest of the image meant for the old host
	// never reaches the new one
	boolean bAbort = m_Gate.Switched (bCut, m_ToRytmPath.Filter ().OsMessages (), CTimer::GetClockTicks ());
	UpdateOsPass (bCut, bAbort ? "an OS upgrade aborted" : "a host switch");	// the emulator's image never reaches the Rytm
	if (bAbort)
		CLogger::Get ()->Write (From, LogError, "usbmidi=os: OS upgrade ABORTED: the host switched during it. Neither host "
					"got the whole OS: start the upgrade again (OS messages are dropped until the computer stops "
					"sending them for %u s)", OsGate::kQuietUs / 1000000);
	if (OsUpdate ())		// another source for the computer: half a SysEx of the old one never lands before the new one's
	{
		EnterCritical ();
		m_ToHostFilter.Reset ();
		if (m_ToHost.IsUp ()) m_ToHost.Up ();	// empties the queue; the computer stays up (tohost_q.h)
		LeaveCritical ();
	}
	CLogger::Get ()->Write (From, LogNotice, "usbmidi=os:%s: OS upgrades %s (host: %s)", OsUpdateName (),
				OsPass () ? "pass" : "are dropped", bTcp ? "the emulator" : "USB");
}

// a whole OUT transfer (BufSize / 4 packets) and what the filter still holds (MidiFilter::kHoldPackets)
boolean CSidecarGadget::ToRytmRoom (void) const
{
	if (m_bTwo) return m_pCables->Room (CSidecarMIDIEP::BufSize / 4, 0);	// every box's path (a hold waits for both)
	return m_ToRytmPath.Room (CSidecarMIDIEP::BufSize / 4);
}

boolean CSidecarGadget::ForRytm (u32 *pPacket)
{
	if (m_bTwo) return ForTransport (0, pPacket);	// the host link's box, whichever cable it is
	if (!m_ToRytmPath.Pop (pPacket)) return FALSE;
	m_Stats.nMidiToRytm++;
	return TRUE;
}

// the two-box device: the next packet for transport t's box (its cable's path), core 0's loop
boolean CSidecarGadget::ForTransport (unsigned t, u32 *pPacket)
{
	const int nSlot = t < 2 ? m_TransportSlot[t] : -1;
	const int k = m_bTwo && nSlot >= 0 && nSlot < 2 ? m_SlotFn[nSlot] : -1;
	if (k < 0 || !m_pPaths[k]->Pop (pPacket)) return FALSE;
	m_Stats2.nMidiToBox[k]++;
	if (k == 0) m_Stats.nMidiToRytm++;
	return TRUE;
}

void CSidecarGadget::Poll (void)
{
#ifdef CIRCLE_GADGET_MIRROR
	if (m_bMirUsed) MirrorPoll ();
#endif
#if defined (CIRCLE_GADGET_MIRROR) && defined (CIRCLE_GADGET_TWOBOX)
	if (m_bReplug && !m_bSwitching && Now () - m_nReplugAt >= m_nCntFrq * 3 / 10)	// a new device: back on the bus
	{
		EnterCritical ();
		m_uchOutAlt = m_uchInAlt = 0;
		OutReset ();
		ApplyPair (m_NextPair);
		m_bReplug = FALSE;
		m_nReplugs++;
		LeaveCritical ();
		boolean bOK = SoftConnect ();
		CLogger::Get ()->Write (From, bOK ? LogNotice : LogError, "usbpair: USB-C %s as %s (serial %s, %u bytes)",
					bOK ? "back" : "failed to come back", m_bTwo ? "the two-box device" : "the one-box device", m_Serial, m_nConfig);
	}
#endif
	UpdatePlugAndPlay ();
	NetTraceDump ();
	if (m_bNetLate && !m_bNetLateLogged)
	{
		m_bNetLateLogged = TRUE;
		CLogger::Get ()->Write (From, LogWarning, "usbnet: a computer started its USB-C network after the boot chose "
					"Wi-Fi or Ethernet (a Mac locked at first connection?): reboot the Sidecar to use it "
					"(cmdline net=usb forces it)");
	}
	if (m_Gate.Quiet (m_ToRytmPath.Filter ().OsMessages (), CTimer::GetClockTicks ()))	// an aborted upgrade's sender stopped
	{
		UpdateOsPass (FALSE, 0);		// the pass on again: from a new start (ApplyGate)
		CLogger::Get ()->Write (From, LogNotice, "usbmidi=os:%s: OS upgrades %s again after the aborted one, from a new start",
					OsUpdateName (), OsPass () ? "pass" : "are dropped");
	}
	// a held OUT endpoint: re-armed when there is room, or at once when the setting is off (turned off while held)
	if (m_pMIDIOut != 0 && m_Gate.Resume (m_pMIDIOut->Held (), ToRytmRoom ()))
	{
		EnterCritical ();
		m_pMIDIOut->Resume ();
		LeaveCritical ();
	}
	// :midifake=on without the Rytm's MIDI: what would go to the Rytm comes back as if the Rytm had sent it
	if (m_bFake && !m_bRytmMIDI)
	{
		u32 w;
		for (unsigned k = 0; k < 256 && ForRytm (&w); k++)
		{
			u8 p[4];
			memcpy (p, &w, 4);
			EnterCritical ();
			FromRytmMIDI (p);
			LeaveCritical ();
		}
	}
	else if (m_bTwo)		// a cable whose box has no transport now: what waits goes (counted), the other cable goes on
	{
		for (unsigned k = 0; k < 2; k++)
		{
			boolean bTaken = FALSE;
			for (unsigned t = 0; t < 2; t++)
			{
				const int nSlot = m_TransportSlot[t];
				bTaken |= nSlot >= 0 && nSlot < 2 && m_SlotFn[nSlot] == (int) k && (t != 0 || m_bRytmMIDI);
			}
			u32 w;
			if (!bTaken) while (m_pPaths[k]->Pop (&w)) { m_Stats2.nMidiNoBox++; if (k == 0) m_Stats.nMidiNoRytm++; }
		}
	}
	else if (!m_bRytmMIDI && !(Mirror () && !CObUsb::UsbcShowsHostLink ()))
	{
		// (the A4 on USB-C: the computer's packets are the A4's, taken by core 0's loop for link1 (kernel.cpp); draining
		// them here while no Rytm MIDI is up left the A4 deaf to the computer: PD2, T354)
		u32 w;
		while (ForRytm (&w)) m_Stats.nMidiNoRytm++;		// nowhere to go: counted
	}
}

boolean CSidecarGadget::Command (const char *p)
{
	CLogger *L = CLogger::Get ();
	if (strcmp (p, "mac=on") == 0 || strcmp (p, "mac=off") == 0)
	{
		m_bMac = p[5] == 'n';
		for (unsigned k = 0; k < 2; k++) m_Fn[k].SetMac (m_bMac);
	}
	else if (strcmp (p, "uac2test=on") == 0 || strcmp (p, "uac2test=off") == 0)
	{
		EnterCritical ();
		m_bTest = p[10] == 'n';
		OutReset ();
		m_bWinStarted = FALSE;
		LeaveCritical ();
	}
	else if (strcmp (p, "midifake=on") == 0 || strcmp (p, "midifake=off") == 0) m_bFake = p[10] == 'n';
	else if (strncmp (p, "usbmidi=", 8) == 0 || strncmp (p, "osupdate=", 9) == 0)	// osupdate=: the older name
	{
		bool bKnown;
		usbmidi_os::Mode n = usbmidi_os::parse_command (p, &bKnown);
		if (n == usbmidi_os::kInvalid) L->Write (From, LogWarning, "usbmidi=os:on|off|emu, not \"%s\"", p);
		else
		{
			UpdateOsPass (m_Gate.SetMode (n), "the setting");	// the pass off: nothing of an upgrade goes on
			L->Write (From, LogNotice, "usbmidi=os:%s: OS upgrades %s (host: %s)", OsUpdateName (),
				  OsPass () ? "pass" : "are dropped", m_Gate.Tcp () ? "the emulator" : "USB");
		}
		return TRUE;
	}
	else if (strcmp (p, "mac") != 0 && strcmp (p, "sidecar") != 0) return FALSE;
	L->Write (From, LogNotice, "mac %s (the computer's OUT %s the Rytm), uac2test %s, midifake %s, %u in / %u out",
		  m_bMac ? "on" : "off", m_bMac ? "added to what goes to" : "dropped before", m_bTest ? "on" : "off",
		  m_bFake ? "on" : "off", ChIn, ChOut);
	return TRUE;
}

// ---- the USB-C network: the gadget's side ------------------------------------------------------------------------

// SET_INTERFACE on the data interface (gadget IRQ): alt 1 the computer's driver took the link, alt 0 it let it go. Either
// way the NTB parameters go back to their defaults (NCM 1.0 7.2) and what was queued is dropped
void CSidecarGadget::NetSetAlt (u8 uchAlt)
{
	if (m_pNetIn) m_pNetIn->Halt ();
	if (m_pNetOut) m_pNetOut->Halt ();
	m_uchNetAlt = uchAlt;
	m_bNetUp = uchAlt != 0;
	if (!uchAlt) m_NcmCtl.reset ();		// NCM 1.0 7.2: at alt 0 (a size set before alt 1 is kept)
	m_nNtbSeq = 0;
	m_NetTx.drain ();				// this side reads it
	m_bNetRxFlush = TRUE;				// the network task reads that one: it drops it (NetReceive)
	if (!uchAlt)
	{
		m_nNotify = 0;
		return;
	}
	m_NetStats.nUps++;
	if (!m_bNetAttached) m_bNetLate = TRUE;		// told "not connected" below; Poll logs it once
	m_nNotify = 2;					// the speed, then "connected"
	if (m_pNetNotify) m_pNetNotify->Kick ();
	if (m_pNetOut) m_pNetOut->ArmOut ();
	if (m_pNetIn) m_pNetIn->Kick ();
}

unsigned CSidecarGadget::NetNotification (u8 *pBuffer)
{
	if (m_nNotify == 2)
	{
		m_nNotify = 1;
		return ncm::notify_speed (pBuffer, m_Desc.net_iface, 480000000);	// high speed
	}
	if (m_nNotify == 1)
	{
		m_nNotify = 0;
		return ncm::notify_connection (pBuffer, m_Desc.net_iface, m_bNetUp && m_bNetAttached);
	}
	return 0;
}

// an OUT block (gadget IRQ): its datagrams into the reader's queue; a malformed block is dropped whole, counted
void CSidecarGadget::NetFromHost (const u8 *pBlock, size_t nLength)
{
	m_NetStats.nRxBlocks++;
	ncm::ParseStats St;
	ncm::Parse r = ncm::parse16 (pBlock, nLength, ncm::kOutMaxDatagrams,
		[this] (const u8 *pFrame, unsigned nFrame)
		{
			if (m_NetRx.push (pFrame, nFrame)) m_NetStats.nRxFrames++;
			else m_NetStats.nRxDrop++;
		}, &St);
	if (r != ncm::kOk) m_NetStats.nRxRefused++;
	m_NetStats.nRxBad += St.bad;
	NetTrace (TrOutDone, 0x100 | r, St.datagrams | St.bad << 16);	// (ep 0: the parse) result, datagrams, bad
}

// the next IN block (gadget IRQ, or IRQs masked): as many queued frames as fit the size the computer asked for
unsigned CSidecarGadget::NetForHost (u8 *pBuffer)
{
	if (m_NetTx.used () == 0) return 0;
	size_t nCap = m_NcmCtl.ntb_in_size ();
	if (nCap > ncm::kNtbInMax) nCap = ncm::kNtbInMax;
	m_NtbBuild.begin (pBuffer, nCap, m_nNtbSeq++);
	const u8 *p;
	unsigned n;
	while (m_NetTx.peek (&p, &n))
	{
		if (!m_NtbBuild.add (p, n))
		{
			if (m_NtbBuild.count () != 0) break;	// the next block
			m_NetTx.release ();			// fits no block (cannot happen: 1514 < 2048): dropped
			continue;
		}
		m_NetTx.release ();
		m_NetStats.nTxFrames++;
	}
	return m_NtbBuild.count () ? m_NtbBuild.finish () : 0;
}

// one Ethernet frame to the computer (the network task)
boolean CSidecarGadget::NetSend (const void *pFrame, unsigned nLength)
{
	if (!m_bNetUp)
	{
		m_NetStats.nTxDown++;
		return FALSE;
	}
	if (!m_NetTx.push ((const u8 *) pFrame, nLength)) return FALSE;
	EnterCritical ();
	if (m_pNetIn) m_pNetIn->Kick ();
	LeaveCritical ();
	return TRUE;
}

// one Ethernet frame from the computer (the network task); a held OUT endpoint is armed again once there is room
boolean CSidecarGadget::NetReceive (void *pBuffer, unsigned *pLength)
{
	if (m_bNetRxFlush)
	{
		m_bNetRxFlush = FALSE;
		m_NetRx.drain ();
	}
	const u8 *p;
	unsigned n;
	const boolean bGot = m_NetRx.peek (&p, &n);
	if (bGot)
	{
		memcpy (pBuffer, p, n);
		*pLength = n;
		m_NetRx.release ();
		m_nNetRecv++;
	}
	// a held OUT endpoint is armed again whenever there is room, also after a drain or with the queue empty
	if (m_NetRx.free () >= ncm::kOutMaxDatagrams)
	{
		EnterCritical ();
		if (m_pNetOut && m_pNetOut->Held ()) m_pNetOut->Resume ();
		LeaveCritical ();
	}
	return bGot;
}

// M4: a frame goes only while the link is up, the stack is on USB-C and the bus is not suspended (the IN endpoint is
// deactivated then): otherwise the net device drops it, so nothing piles up while the computer sleeps
boolean CSidecarGadget::NetLive (void)
{
	EnterCritical ();
	boolean b = m_bNetUp && m_bNetAttached && m_pNetIn != 0 && m_pNetIn->Active ();
	LeaveCritical ();
	return b;
}

// the boot chose Wi-Fi or Ethernet: the function stays in the device (removing it would replug USB-C), but the
// computer is told the cable is not connected and nothing it sends is taken
void CSidecarGadget::NetDetach (void)
{
	EnterCritical ();
	NetTrace (TrDetach, m_bNetUp);
	m_bNetAttached = FALSE;
	if (m_pNetOut) m_pNetOut->Halt ();
	m_NetTx.drain ();
	m_bNetRxFlush = TRUE;
	if (m_bNetUp)
	{
		m_nNotify = 1;				// "not connected"
		if (m_pNetNotify) m_pNetNotify->Kick ();
	}
	LeaveCritical ();
}

// the frame number of the last start-of-frame (DSTS bits 8..21): it moves while a computer drives the bus
unsigned CSidecarGadget::BusFrame (void) const
{
	return (CDWHCIRegister (DWHCI_DEV_STS).Read () >> 8) & 0x3FFF;
}

void CSidecarGadget::NetLogStats (CLogger *pLogger)
{
	if (!m_bNet) return;
	EnterCritical ();
	TNetStats s = m_NetStats;
	LeaveCritical ();
	const boolean bWrong = s.nRxBad != m_NetLast.nRxBad || s.nRxRefused != m_NetLast.nRxRefused
			       || s.nRxDrop != m_NetLast.nRxDrop || s.nBadReq != m_NetLast.nBadReq || s.nUps != m_NetLast.nUps;
	const boolean bTime = m_bNetUp && ++m_nNetLogSecs >= 10;
	if (!bWrong && !bTime) return;
	m_nNetLogSecs = 0;
	m_NetLast = s;
	pLogger->Write (From, LogNotice,
		"usbnet %s (ups %u) | from computer %u blocks %u frames bad %u refused %u drop %u held %u | "
		"to computer %u blocks %u frames down %u | ntb in %u | req %u bad %u",
		m_bNetUp ? "up" : "down", s.nUps, s.nRxBlocks, s.nRxFrames, s.nRxBad, s.nRxRefused, s.nRxDrop, s.nRxHeld,
		s.nTxBlocks, s.nTxFrames, s.nTxDown, m_NcmCtl.ntb_in_size (), s.nReq, s.nBadReq);
}

void CSidecarGadget::NetTrace (u8 uchCode, u32 a, u32 b)
{
	if (m_nNetTraced >= kNetTraceMax) return;
	m_nNetTraced++;
	const unsigned h = m_nNetTraceHead;
	if (h - m_nNetTraceTail >= NetTraceSize) { m_nNetTraceLost++; return; }
	TNetEvent &e = m_NetTrace[h % NetTraceSize];
	e.nUs = CTimer::GetClockTicks ();
	e.uchCode = uchCode;
	e.a = a;
	e.b = b;
	__atomic_store_n (&m_nNetTraceHead, h + 1, __ATOMIC_RELEASE);
}

// core 0's loop: the events so far, then (for 60 s after the first SET_INTERFACE of the network) a line a second with
// the network endpoints' registers and counters. Each line flushed as it goes: what came last before a hang is in the log
void CSidecarGadget::NetTraceDump (void)
{
	static const char *const Names[] = {"?", "set_interface", "arm_out", "out_done", "in_arm", "in_done", "stop",
					    "activate", "deactivate", "hold", "detach", "resume"};
	if (!m_bNet) return;
	for (;;)
	{
		EnterCritical ();
		const unsigned h = __atomic_load_n (&m_nNetTraceHead, __ATOMIC_ACQUIRE);
		boolean bAny = m_nNetTraceTail != h;
		TNetEvent e = m_NetTrace[m_nNetTraceTail % NetTraceSize];
		unsigned nLost = m_nNetTraceLost;
		m_nNetTraceLost = 0;
		if (bAny) m_nNetTraceTail++;
		LeaveCritical ();
		if (nLost) CLogger::Get ()->Write (From, LogNotice, "usbnet trace: %u events lost (ring full)", nLost);
		if (!bAny) break;
		if (m_nNetTraceT0 == 0 && e.uchCode == TrSetIntf) m_nNetTraceT0 = e.nUs ? e.nUs : 1;
		CLogger::Get ()->Write (From, LogNotice, "usbnet trace %u us: %s 0x%X 0x%X", e.nUs,
					e.uchCode < sizeof Names / sizeof Names[0] ? Names[e.uchCode] : "?", e.a, e.b);
	}
	if (m_nNetTraceT0 == 0) return;
	const u32 nNow = CTimer::GetClockTicks ();
	if (nNow - m_nNetTraceT0 > 60000000u || nNow - m_nNetTraceLastSec < 1000000u) return;
	m_nNetTraceLastSec = nNow;
	EnterCritical ();
	TNetStats st = m_NetStats;
	const unsigned nRecv = m_nNetRecv, nRxUsed = m_NetRx.used (), nTxUsed = m_NetTx.used ();
	const boolean bUp = m_bNetUp, bAtt = m_bNetAttached;
	const boolean bOutBusy = m_pNetOut != 0 && m_pNetOut->IsBusy (), bOutAct = m_pNetOut != 0 && m_pNetOut->Active ();
	const boolean bInBusy = m_pNetIn != 0 && m_pNetIn->IsBusy ();
	LeaveCritical ();
	const unsigned nOut = sidecar_desc::kEpNetOut & 0x0F, nIn = sidecar_desc::kEpNetIn & 0x0F;
	CLogger::Get ()->Write (From, LogNotice,
		"usbnet regs %u ms: up %u att %u out act %u busy %u in busy %u | DOEPCTL %08X DOEPINT %08X DOEPTSIZ %08X DOEPDMA %08X | "
		"DIEPCTL %08X DIEPINT %08X DIEPTSIZ %08X | GINTSTS %08X GINTMSK %08X DCTL %08X DAINTMSK %08X | rx blocks %u frames %u "
		"recv %u ring %u | tx frames %u blocks %u ring %u", (nNow - m_nNetTraceT0) / 1000, bUp, bAtt, bOutAct, bOutBusy, bInBusy,
		CDWHCIRegister (DWHCI_DEV_OUT_EP_CTRL (nOut)).Read (), CDWHCIRegister (DWHCI_DEV_OUT_EP_INT (nOut)).Read (),
		CDWHCIRegister (DWHCI_DEV_OUT_EP_XFER_SIZ (nOut)).Read (), CDWHCIRegister (DWHCI_DEV_OUT_EP_DMA_ADDR (nOut)).Read (),
		CDWHCIRegister (DWHCI_DEV_IN_EP_CTRL (nIn)).Read (), CDWHCIRegister (DWHCI_DEV_IN_EP_INT (nIn)).Read (),
		CDWHCIRegister (DWHCI_DEV_IN_EP_XFER_SIZ (nIn)).Read (), CDWHCIRegister (DWHCI_CORE_INT_STAT).Read (),
		CDWHCIRegister (DWHCI_CORE_INT_MASK).Read (), CDWHCIRegister (DWHCI_DEV_CTRL).Read (),
		CDWHCIRegister (DWHCI_DEV_ALL_EPS_INT_MASK).Read (), st.nRxBlocks, st.nRxFrames, nRecv, nRxUsed, st.nTxFrames,
		st.nTxBlocks, nTxUsed);
}

void CSidecarGadget::LogStats (CLogger *pLogger)
{
	NetLogStats (pLogger);
#ifdef CIRCLE_GADGET_MIRROR
	if (m_bShowMirror) { MirrorLogStats (pLogger); return; }
#endif
	// No computer on USB-C (none has configured the device, no stream, no test source): a line a minute, not a second.
	// A Pi on a plain power supply never sees a USB reset (the Pi 5's USB-C is its power input too), so this is its
	// normal state; the counters below simply cover the whole minute.
	if (!m_ToHost.IsUp () && !m_uchOutAlt && !m_uchInAlt && !m_bTest && ++m_nQuietSecs < 60) return;
	m_nQuietSecs = 0;
	unsigned nIRQs;
	u64 nTicks, nNow = Now ();
	GetIRQStats (&nIRQs, &nTicks);
	u64 nSpan = nNow - m_nLastStamp;
	if (nSpan == 0) return;
	unsigned nRate = (unsigned) ((u64) (nIRQs - m_nLastIRQs) * m_nCntFrq / nSpan);
	unsigned nPpm = (unsigned) ((nTicks - m_nLastTicks) * 1000000 / nSpan);
	m_nLastIRQs = nIRQs;
	m_nLastTicks = nTicks;
	m_nLastStamp = nNow;
	u64 nMaxGap, nMaxHandler;
	unsigned nLong;
	TakeIRQGaps (&nMaxGap, &nMaxHandler, &nLong, m_nCntFrq * 300 / 1000000);	// gaps over 300 us
	u64 nLate = m_pIso[EPIn] ? m_pIso[EPIn]->LateStamp () : 0;
	unsigned nLateAgo = nLate ? (unsigned) ((nNow - nLate) * 1000 / m_nCntFrq) : 0;	// ms
	EnterCritical ();
	TStats s = m_Stats;
	m_Stats.nRingMin = m_Stats.nInMin = ~0u;
	m_Stats.nRingMax = m_Stats.nInMax = 0;
	m_Stats.nMacPeak = 0;
#if RASPPI >= 5
	memset (m_Stats.nOutCross, 0, sizeof m_Stats.nOutCross);
	memset (m_Stats.nOutPeak, 0, sizeof m_Stats.nOutPeak);
#endif
	LeaveCritical ();
	const boolean bSource = (s64) (nNow - m_nSrcTick) < (s64) (m_nCntFrq / 50);	// the IRQ may set it after nNow
	unsigned nFbmHz = (unsigned) ((u64) s.nFb * 4000 * 1000 / 65536);
	pLogger->Write (From, LogNotice,
		"%s alt %u/%u mac %s pk %u | out %u pkts (11/12/13 %u/%u/%u) bad %u over %u under %u ring %u..%u | "
		"in %u pkts (11/12/13 %u/%u/%u) ring %u..%u under %u over %u | fb %u.%03u | late %u/%u/%u incompl %u/%u/%u | "
		"midi from %u to-mac %u to-rytm %u full %u norytm %u drop %u/%u mac-midi %s (up %u) | irq %u/s %u.%02u %% gap max %u us handler max %u us >300us %u, last late %u ms ago",
		m_bTest ? "test" : bSource ? (m_bSrcRytm ? "rytm" : "standin") : "timer", m_uchOutAlt, m_uchInAlt,
		m_bMac ? "on" : "off", s.nMacPeak,
		s.nOutPkts, s.nOutHist[0], s.nOutHist[1], s.nOutHist[2], s.nOutBad, s.nOutOver, s.nOutUnder,
		s.nRingMin == ~0u ? 0 : s.nRingMin, s.nRingMax,
		s.nInPkts, s.nInHist[0], s.nInHist[1], s.nInHist[2], s.nInMin == ~0u ? 0 : s.nInMin, s.nInMax, s.nInUnder, s.nInOver,
		nFbmHz / 1000, nFbmHz % 1000,
		m_pIso[EPOut] ? m_pIso[EPOut]->Late () : 0, m_pIso[EPFeedback] ? m_pIso[EPFeedback]->Late () : 0,
		m_pIso[EPIn] ? m_pIso[EPIn]->Late () : 0,
		m_pIso[EPOut] ? m_pIso[EPOut]->Incomplete () : 0, m_pIso[EPFeedback] ? m_pIso[EPFeedback]->Incomplete () : 0,
		m_pIso[EPIn] ? m_pIso[EPIn]->Incomplete () : 0,
		s.nMidiFromHost, s.nMidiToHost, s.nMidiToRytm, s.nMidiFull, s.nMidiNoRytm,
		m_ToRytmFilter.DroppedMessages (), m_ToHostFilter.DroppedMessages (),
		m_ToHost.IsUp () ? "up" : "none", m_ToHost.Ups (), nRate, nPpm / 10000, nPpm / 100 % 100,
		(unsigned) (nMaxGap * 1000000 / m_nCntFrq), (unsigned) (nMaxHandler * 1000000 / m_nCntFrq), nLong, nLateAgo);
	if (m_bTwo)		// the two-box device (S8c): each function on uac2_fn.h, and the cables; counts since boot
	{
		EnterCritical ();
		TStats2 s2 = m_Stats2;
		uac2fn::Fn::Stats f[2] = {m_Fn[0].stats (), m_Fn[1].stats ()};
		const int nSlot[2] = {SlotOfFunction (0), SlotOfFunction (1)};
		LeaveCritical ();
		for (unsigned k = m_bFn1 ? 0 : 1; k < 2; k++)
		{
			CSidecarIsoEP **pEP = k ? m_pIso2 : m_pIso;
			unsigned nFbmHz = (unsigned) ((u64) f[k].fb * 4000 * 1000 / 65536);
			pLogger->Write (From, LogNotice, "box %u (%s) slot %d %s alt %u/%u | out %u pkts %u frames bad %u over %u under %u | "
					"in %u pkts %u frames over %u under %u | blocks %u | fb %u.%03u sent %u | late %u/%u/%u incompl %u/%u/%u",
					k + 1, m_BoxName[k], nSlot[k], nSlot[k] >= 0 ? "its stream" : "away (timer)",
					m_Fn[k].OutAlt (), m_Fn[k].InAlt (), f[k].out_pkts, f[k].out_frames, f[k].out_bad, f[k].out_over,
					f[k].out_under, f[k].in_pkts, f[k].in_frames, f[k].in_over, f[k].in_under, f[k].blocks,
					nFbmHz / 1000, nFbmHz % 1000, f[k].fb_sent,
					pEP[EPOut] ? pEP[EPOut]->Late () : 0, pEP[EPFeedback] ? pEP[EPFeedback]->Late () : 0, pEP[EPIn] ? pEP[EPIn]->Late () : 0,
					pEP[EPOut] ? pEP[EPOut]->Incomplete () : 0, pEP[EPFeedback] ? pEP[EPFeedback]->Incomplete () : 0,
					pEP[EPIn] ? pEP[EPIn]->Incomplete () : 0);
		}
		pLogger->Write (From, LogNotice, "cables: from computer %u/%u, to boxes %u/%u, to computer %u/%u, no box %u, held %u/%u, "
				"stray %u, notes %u | transports %d/%d, slots %d/%d, replugs %u", s2.nMidiFromHost[0], s2.nMidiFromHost[1],
				s2.nMidiToBox[0], s2.nMidiToBox[1], s2.nMidiToHost[0], s2.nMidiToHost[1], s2.nMidiNoBox,
				m_pCables->Holds (0), m_pCables->Holds (1), m_pCables->Stray (), s2.nNotes,
				m_TransportSlot[0], m_TransportSlot[1], m_SlotFn[0], m_SlotFn[1], m_nReplugs);
	}
#if RASPPI >= 5
	if (m_bTest)		// each OUT channel over this second: crossings (~Hz), peak in 1/1000 of full scale (-12 dBFS: 251)
	{
		CString Line;
		for (unsigned c = 0; c < ChOut; c++)
		{
			CString Item;
			Item.Format (" %u:%u/%u", c + 1, s.nOutCross[c], (unsigned) ((u64) s.nOutPeak[c] * 1000 / 8388607));
			Line.Append (Item);
		}
		pLogger->Write (From, LogNotice, "test out Hz/peak:%s", (const char *) Line);
	}
#endif
}

// ---- usb=mirror (docs/usb-mirror.md) ---------------------------------------------------------------------------
#ifdef CIRCLE_GADGET_MIRROR

CMirrorEP::CMirrorEP (const mirror::Ep &rEp, CSidecarGadget *pGadget)
:	CDWUSBGadgetEndpoint ((const TUSBEndpointDescriptor *) rEp.desc, pGadget),
	m_pSidecar (pGadget), m_Role (rEp.role), m_uchAddr (rEp.addr), m_nMps (rEp.mps > 512 ? 512 : rEp.mps),
	m_bActive (FALSE), m_bBusy (FALSE)
{
}

void CMirrorEP::OnActivate (void)
{
	m_Wake.activated ();
	m_bActive = TRUE;
	m_bBusy = FALSE;				// (IN: the held packet went back to the box at the deactivation)
	if (m_Role == mirror::kAudioOut || m_Role == mirror::kPipeOut) m_Out.arm (*this);	// not while the box owns one
	else Kick ();
}

void CMirrorEP::OnDeactivate (void)
{
	boolean bHeld = m_bBusy;
	m_bActive = FALSE;
	m_bBusy = FALSE;				// pipe OUT: the box's ownership stays (m_Out)
	mirror::cancel (*this);				// isochronous: stopped and waited for (mirror_ep.h)
	if (bHeld && m_Role == mirror::kPipeIn) m_pSidecar->MirrorPipeInSent (m_uchAddr);	// the box's URB goes on
}

// OUT: the box took the last packet (or it was dropped): the next one, when active (mirror_ep.h OutGate)
void CMirrorEP::Rearm (void)
{
	m_Out.done (*this);
}

// whole words for the DMA; the endpoint's size, so a full-size packet ends the transfer
void CMirrorEP::ArmOut (void)
{
	BeginTransfer (TransferDataOut, m_Buffer, (m_nMps + 3) & ~3u);
}

boolean CMirrorEP::Send (const u8 *pData, unsigned nLength)
{
	if (!m_bActive || m_bBusy || nLength > sizeof m_Buffer) return FALSE;
	m_bBusy = TRUE;
	if (nLength) memcpy (m_Buffer, pData, nLength);
	BeginTransfer (TransferDataIn, nLength ? m_Buffer : nullptr, nLength);	// a zero-length packet too
	return TRUE;
}

void CMirrorEP::Kick (void)
{
	if (!m_bActive || m_bBusy) return;
	if (m_Role == mirror::kAudioIn)
	{
		unsigned n = m_pSidecar->MirrorFillIn (m_Buffer);
		if (n == 0) return;
		m_bBusy = TRUE;
		BeginTransfer (TransferDataIn, m_Buffer, n);
	}
}

void CMirrorEP::OnTransferComplete (boolean bIn, size_t nLength)
{
	switch (m_Role)
	{
	case mirror::kAudioIn:
		m_bBusy = FALSE;
		m_pSidecar->m_MirStats.nInSent++;
		Kick ();
		break;
	case mirror::kAudioOut:
		m_pSidecar->MirrorAudioOut (m_Buffer, nLength);
		Rearm ();
		break;
	case mirror::kPipeOut:
		m_Out.taken ();					// NAKed until the box took it (MirrorPipeOutDone)
		m_pSidecar->MirrorPipeOut (this, m_Buffer, nLength);
		break;
	case mirror::kPipeIn:
		m_bBusy = FALSE;
		m_pSidecar->MirrorPipeInSent (m_uchAddr);
		break;
	default:
		break;
	}
}

CMirrorEP *CSidecarGadget::MirrorEP (u8 uchAddr)
{
	for (unsigned k = 0; k < mirror::kMaxEps; k++)
		if (m_pMirEP[k] != 0 && m_pMirEP[k]->Address () == uchAddr) return m_pMirEP[k];
	return 0;
}

// ob_usb.cpp, at the box's configuration (task level). The same box again (a replug, a reboot after an OS update) while
// the computer sees it: nothing changes. Another box while it is shown: the gadget leaves the bus first, and MirrorPoll
// brings it back as the new box.
boolean CSidecarGadget::MirrorSetDescriptors (const u8 *pDev, const u8 *pCfg, unsigned nCfg)
{
	mirror::Layout l;
	if (pDev[0] != sizeof m_MirDev || pDev[1] != DESCRIPTOR_DEVICE || pDev[7] != 64
	    || !mirror::parse (pCfg, nCfg, ob::kInEp, ob::kOutEp, &l))
	{
		CLogger::Get ()->Write (From, LogError, "usb=mirror: the box's descriptors are not ones the USB-C side can carry");
		return FALSE;
	}
	boolean bSame = m_bMirHave && nCfg == m_nMirCfg && memcmp (pCfg, m_MirCfg, nCfg) == 0
			&& memcmp (pDev, m_MirDev, sizeof m_MirDev) == 0;
	m_bMirKeep = bSame;				// its strings too
	if (bSame) return TRUE;
	if (m_bShowMirror && !m_bSwitching) MirrorSwitch (TRUE);	// off the bus before the descriptors change under EP0
	memcpy (m_MirDev, pDev, sizeof m_MirDev);
	memcpy (m_MirCfg, pCfg, nCfg);
	m_nMirCfg = nCfg;
	m_MirLayout = l;
	m_nMirStr = 0;
	m_bMirHave = FALSE;				// until MirrorBoxUp: the strings are read in between
	unsigned nRoles[7] = {0};
	for (unsigned k = 0; k < l.n; k++) nRoles[l.ep[k].role]++;
	CLogger::Get ()->Write (From, LogNotice, "usb=mirror: %04x:%04x, %u B configuration, %u interfaces: audio %u/%u, pipes %u/%u, "
				"midi %u/%u, other %u", (unsigned) (pDev[8] | pDev[9] << 8), (unsigned) (pDev[10] | pDev[11] << 8),
				nCfg, l.ifaces, nRoles[mirror::kAudioIn], nRoles[mirror::kAudioOut], nRoles[mirror::kPipeIn],
				nRoles[mirror::kPipeOut], nRoles[mirror::kMidiIn], nRoles[mirror::kMidiOut], nRoles[mirror::kNone]);
	return TRUE;
}

void CSidecarGadget::MirrorSetString (u8 uchIndex, const u8 *pDesc, unsigned nLength)
{
	if (m_bMirKeep || m_nMirStr == mirror::kMaxStrings || nLength < 2 || nLength > sizeof m_MirStr[0].Data) return;
	m_MirStr[m_nMirStr].uchIndex = uchIndex;
	m_MirStr[m_nMirStr].nLength = (u8) nLength;
	memcpy (m_MirStr[m_nMirStr].Data, pDesc, nLength);
	m_nMirStr++;
}

void CSidecarGadget::MirrorBoxUp (boolean bUp)
{
	if (bUp && m_nMirCfg != 0) m_bMirHave = TRUE;
	EnterCritical ();
	m_bMirBoxUp = bUp && m_bMirHave;
	m_nMirInHead = m_nMirInTail = 0;
	m_bExtraOff = FALSE;				// the box's stream starts again (its OUT counter from 0): a new offset
	m_MirExtra.flush ();
	if (!m_bMirBoxUp) MirrorBoxGone ();
	LeaveCritical ();
	if (!m_bMirBoxUp) m_nBoxGoneAt = Now ();
	CLogger::Get ()->Write (From, LogNotice, "usb=mirror: box %s", m_bMirBoxUp ? "up"
				: m_bShowMirror ? "gone (requests are STALLed; the Sidecar device after mirrorhold)" : "gone");
}

// IRQs masked: the box went away (unplugged, or rebooting inside mirrorhold). Its URBs in flight never complete, so
// whatever waits on them is ended here: a pipe OUT packet the computer sent is dropped and its endpoint takes the next
// one (it would NAK for good), and a request forwarded to the box is STALLed (EP0 would NAK until the host gave up).
// A box that comes back starts from a clean state; its pipe IN requests are new (ob_usb.cpp MirrorAttach).
void CSidecarGadget::MirrorBoxGone (void)
{
	m_MirStats.nBoxGoneDrop += mirror::drop_pipe_outs (m_pMirEP, mirror::kMaxEps);
	if (m_Ctl.box_gone ())				// a late answer from the old box is for nobody
	{
		m_MirStats.nCtlStall++;
		CompleteControl (0, -1);
	}
}

// task level: off the bus; MirrorPoll comes back as the other device (or the box's new descriptors) after 300 ms
void CSidecarGadget::MirrorSwitch (boolean bToMirror)
{
	SoftDisconnect ();
	m_bSwitching = TRUE;
	m_bSwitchTo = bToMirror;
	m_nSwitchAt = Now ();
}

void CSidecarGadget::MirrorAddEndpoints (void)
{
	for (unsigned k = 0; k < m_MirLayout.n; k++)
	{
		const mirror::Ep &e = m_MirLayout.ep[k];
		switch (e.role)
		{
		case mirror::kMidiOut:
			if (m_pMIDIOut == 0) m_pMIDIOut = new CSidecarMIDIEP ((const TUSBEndpointDescriptor *) e.desc, this);
			break;
		case mirror::kMidiIn:
			if (m_pMIDIIn == 0) m_pMIDIIn = new CSidecarMIDIEP ((const TUSBEndpointDescriptor *) e.desc, this);
			break;
		case mirror::kNone:
			break;					// an interface of another class: its endpoint NAKs
		default:
			m_pMirEP[k] = new CMirrorEP (e, this);
			break;
		}
	}
}

// SET_INTERFACE (gadget IRQ): the computer's choice, kept here; the box stays at the alternate the engine opened
// (ob_usb.cpp, alt 3). The audio endpoints' channels follow the alternate's size (ob::block_bytes).
boolean CSidecarGadget::MirrorSetInterface (u8 uchInterface, u8 uchAlt)
{
	if (!mirror::has_alt (m_MirCfg, m_nMirCfg, uchInterface, uchAlt)) return FALSE;
	m_MirAlt[uchInterface] = uchAlt;
	auto Channels = [this] (u8 uchIface, u8 uchAltSet, u8 uchAddr) -> unsigned
	{
		unsigned m = mirror::alt_mps (m_MirCfg, m_nMirCfg, uchIface, uchAltSet, uchAddr);
		if (m < (unsigned) ob::kHeaderBytes) return 0;
		unsigned d = m - ob::kHeaderBytes, f = ob::kFramesPerBlock * 4;
		if (d % f != 0 || d / f > (unsigned) ob::kChannels) { m_MirStats.nAltBad++; return 0; }
		return d / f;
	};
	if (m_MirLayout.audio_in >= 0 && m_MirLayout.ep[m_MirLayout.audio_in].iface == uchInterface)
	{
		m_uchInAlt = uchAlt;
		m_nMirInCh = Channels (uchInterface, uchAlt, ob::kInEp);
		m_nMirInHead = m_nMirInTail = 0;
	}
	if (m_MirLayout.audio_out >= 0 && m_MirLayout.ep[m_MirLayout.audio_out].iface == uchInterface)
	{
		m_nMirOutCh = Channels (uchInterface, uchAlt, ob::kOutEp);
		m_bExtraOff = FALSE;			// a new stream: its own offset
		m_uchOutAlt = m_nMirOutCh ? uchAlt : 0;
		OutReset ();
	}
	return TRUE;
}

// xHCI IRQ: a 12-channel IN block of the box, queued for the computer (cut to its alternate's channels)
void CSidecarGadget::MirrorAudioIn (const u8 *pBlock)
{
	m_MirStats.nInBlocks++;
	if (!m_nMirInCh) return;
	if (m_nMirInHead - m_nMirInTail >= MirInDepth) { m_nMirInTail++; m_MirStats.nInDrop++; }
	u8 *d = m_MirIn[m_nMirInHead % MirInDepth];
	if (m_nMirInCh == (unsigned) ob::kChannels) memcpy (d, pBlock, ob::block_bytes (ob::kChannels));
	else
	{
		memcpy (d, pBlock, ob::kHeaderBytes);
		for (int f = 0; f < ob::kFramesPerBlock; f++)
			memcpy (d + ob::kHeaderBytes + 4 * m_nMirInCh * f, pBlock + ob::kHeaderBytes + 4 * ob::kChannels * f, 4 * m_nMirInCh);
	}
	m_nMirInHead++;
	CMirrorEP *pEP = m_MirLayout.audio_in >= 0 ? m_pMirEP[m_MirLayout.audio_in] : 0;
	if (pEP) pEP->Kick ();
}

unsigned CSidecarGadget::MirrorFillIn (u8 *pBuffer)
{
	if (m_nMirInHead == m_nMirInTail || !m_nMirInCh) return 0;
	unsigned n = ob::block_bytes (m_nMirInCh);
	memcpy (pBuffer, m_MirIn[m_nMirInTail++ % MirInDepth], n);
	return n;
}

// ob_usb FillOut (xHCI IRQ or task): the computer's queued per-block bytes into the block the Pi sends the box
boolean CSidecarGadget::MirrorOutExtra (u8 *pBlock, u16 nCounter)
{
	return m_bShowMirror && m_MirExtra.pop_into (pBlock, nCounter);
}

// gadget IRQ: the computer's OUT block, its frames into the OUT ring that ToRytm adds to what the engine sends
void CSidecarGadget::MirrorAudioOut (const u8 *p, unsigned nLength)
{
	unsigned ch = m_nMirOutCh;
	if (ch == 0 || nLength != (unsigned) ob::block_bytes (ch)) { m_MirStats.nOutBad++; return; }
	m_MirStats.nOutBlocks++;
	// Overbridge's latency marker and the like: to the box, in the Pi's block a fixed distance from this one
	// (mirrormargin= blocks past where the Pi's OUT stood at the computer's first block: the delay stays the same)
	// The offset is set again when this block would be due in a block the Pi has already sent (the computer's stream
	// fell behind the box's, as when IN blocks to it were dropped), or further ahead than the margin plus the queue
	// (the Pi's counter went back): counted as "anchor" in the mirror line. A box that went away and came back starts its stream
	// from counter 0, so MirrorBoxUp sets it again too: kept, the old offset left the computer's bytes due up to a
	// whole counter wrap (about 1.4 s) ahead, and they were lost (T141 [hw]: lost 1126, late 128 after a replug).
	u16 nComp = ob::block_counter (p), nPi = CObUsb::OutCounter ();
	if (m_bExtraOff && mirror::ExtraRing::stale ((u16) (nComp + m_nExtraOff), nPi, m_nExtraMargin))
	{
		if ((s16) (u16) (nComp + m_nExtraOff - nPi) > 0) m_MirExtra.flush ();	// queued under a counter that went back
		m_bExtraOff = FALSE;
		m_MirStats.nOutAnchor++;
	}
	if (!m_bExtraOff)
	{
		m_nExtraOff = (u16) (nPi - nComp + m_nExtraMargin * ob::kFramesPerBlock);
		m_bExtraOff = TRUE;
	}
	if (m_MirExtra.push_block (p, (u16) (nComp + m_nExtraOff))) m_MirStats.nOutExtra++;
	for (int f = 0; f < ob::kFramesPerBlock; f++)
	{
		if (m_nOutHead - m_nOutTail >= Ring) { m_Stats.nOutOver++; continue; }
		s32 *pFrame = m_OutRing[m_nOutHead % Ring];
		for (unsigned c = 0; c < ChOut; c++) pFrame[c] = c < ch ? ob::block_sample (p, ch, f, c) >> 8 : 0;	// 24-bit
		m_nOutHead++;
	}
}

void CSidecarGadget::MirrorPipeOut (CMirrorEP *pEP, const u8 *pData, unsigned nLength)
{
	if (m_bMirBoxUp && CObUsb::MirrorPipeOut (pEP->Address (), pData, nLength)) { m_MirStats.nPipeOut++; return; }
	m_MirStats.nPipeOutDrop++;
	pEP->Rearm ();
}

void CSidecarGadget::MirrorPipeOutDone (u8 uchAddr)
{
	CMirrorEP *pEP = MirrorEP (uchAddr);
	if (pEP) pEP->Rearm ();
}

boolean CSidecarGadget::MirrorPipeIn (u8 uchAddr, const u8 *pData, unsigned nLength)
{
	CMirrorEP *pEP = MirrorEP (uchAddr);
	if (pEP == 0 || !pEP->Active () || nLength > 512) { m_MirStats.nPipeInDrop++; return FALSE; }
	if (!pEP->Send (pData, nLength)) { m_MirStats.nPipeInDrop++; return FALSE; }
	m_MirStats.nPipeIn++;
	return TRUE;
}

void CSidecarGadget::MirrorPipeInSent (u8 uchAddr)
{
	CObUsb::MirrorPipeInNext (uchAddr);
}

// EP0 (gadget IRQ): every class and vendor request goes to the box; the answer comes back in MirrorControlDone
int CSidecarGadget::OnControlRequest (const TSetupData *pSetup, const u8 *pOutData)
{
	if (!m_bShowMirror) return ControlNotHandled;
	if (m_Ctl.pending) { m_MirStats.nCtlStall++; return ControlNotHandled; }	// one at a time: this one is STALLed
	memcpy (&m_CtlSetup, pSetup, sizeof m_CtlSetup);
	if (pOutData && pSetup->wLength) memcpy (m_CtlData, pOutData, pSetup->wLength <= sizeof m_CtlData ? pSetup->wLength : sizeof m_CtlData);
	if (pOutData && IsNameRequest (pSetup, 0x40) && pSetup->wLength == mirror::kNameLen)
		mirror::name_store (m_CtlData, mirror::kNameLen, m_MirName);	// the box keeps its plain name
	(void) m_Ctl.request ();			// true: pending was checked above (the setup is copied before it is published)
	m_MirStats.nCtl++;
	return ControlDeferred;
}

void CSidecarGadget::OnControlAborted (void)
{
	m_Ctl.end ();					// an answer still on its way is for nobody
	m_MirStats.nCtlAbort++;
}

void CSidecarGadget::MirrorControlDone (unsigned nSeq, const u8 *pData, int nLength)
{
	if (!m_Ctl.answer (nSeq)) { m_MirStats.nCtlLate++; return; }
	if (nLength < 0) m_MirStats.nCtlStall++;
	if (nLength > 0 && IsNameRequest (&m_CtlSetup, 0xC0))
	{
		u8 Name[mirror::kNameLen];			// the computer sees the name with the suffix
		unsigned n = (unsigned) nLength < sizeof Name ? (unsigned) nLength : sizeof Name;
		memset (Name, 0, sizeof Name);
		memcpy (Name, pData, n);
		mirror::name_show (Name, n, m_MirName);
		CompleteControl (Name, (int) n);
		return;
	}
	CompleteControl (pData, nLength);
}

// Overbridge's name request (mirror_desc.h), from an Elektron box, with the suffix on
boolean CSidecarGadget::IsNameRequest (const TSetupData *pSetup, u8 uchType) const
{
	return m_MirName[0] != 0 && mirror::le16 (m_MirDev + 8) == mirror::kNameVendor && pSetup->bmRequestType == uchType
		&& pSetup->bRequest == mirror::kNameRequest && pSetup->wValue == 0 && pSetup->wIndex == 0;
}

void CSidecarGadget::MirrorPoll (void)
{
	// which device the computer should see: the box once it has been read; the Sidecar after the box has been gone for
	// mirrorhold seconds (a box that reboots, as after an OS update, comes back as itself)
	u64 nNow = Now ();
	if (!m_bSwitching) CObUsb::MirrorAttachLate ();	// a box that came up before this gadget did (the boot order)
	CObUsb::MirrorPipePoll ();			// a halted pipe: cleared and resubmitted
	if (m_bSwitching)
	{
		if (nNow - m_nSwitchAt < m_nCntFrq * 3 / 10) return;
		EnterCritical ();
		m_bShowMirror = m_bSwitchTo && m_bMirHave && m_bMirror;
		m_uchOutAlt = m_uchInAlt = 0;
		OutReset ();
		memset (m_MirAlt, 0, sizeof m_MirAlt);
		m_nMirInCh = m_nMirOutCh = 0;
		m_nMirInHead = m_nMirInTail = 0;
		m_MirExtra.clear ();
		m_bExtraOff = FALSE;
		m_Ctl.end ();
#ifdef CIRCLE_GADGET_TWOBOX
		if (m_bReplug) { ApplyPair (m_NextPair); m_bReplug = FALSE; m_nReplugs++; }	// a pair change waited for the switch
		else if (!m_bShowMirror) BuildDescriptor ();	// back as the Sidecar device: one box while OVERBRIDGE, the pair's after it
#endif
		LeaveCritical ();
		boolean bOK = SoftConnect ();
		m_bSwitching = FALSE;
		CLogger::Get ()->Write (From, bOK ? LogNotice : LogError, "usb=mirror: USB-C %s as %s", bOK ? "back" : "failed to come back",
					m_bShowMirror ? "the box" : "the Sidecar device");
		return;
	}
	boolean bWant = m_bShowMirror;
	if (!m_bMirror) bWant = FALSE;			// the mode is CLASS COMPLIANT (SetMirror switched already: a leftover)
	else if (m_bMirBoxUp) bWant = TRUE;
	else if (m_bShowMirror && nNow - m_nBoxGoneAt >= (u64) m_nHoldSecs * m_nCntFrq) bWant = FALSE;
	if (bWant != m_bShowMirror)
	{
		CLogger::Get ()->Write (From, LogNotice, "usb=mirror: USB-C leaves the bus, back as %s", bWant ? "the box" : "the Sidecar device");
		MirrorSwitch (bWant);
		return;
	}
	if (!m_bShowMirror) return;
	if (!m_Ctl.pending) return;
	TSetupData Setup;
	u8 Data[sizeof m_CtlData];
	EnterCritical ();
	unsigned nSeq;
	boolean bTake = m_Ctl.take (&nSeq);
	memcpy (&Setup, &m_CtlSetup, sizeof Setup);
	memcpy (Data, m_CtlData, sizeof Data);
	LeaveCritical ();
	if (!bTake) return;
	EnterCritical ();
	boolean bForward = m_Ctl.forward (m_bMirBoxUp, nSeq);	// before the submit: the answer can come in the xHCI IRQ at once
	LeaveCritical ();
	if (bForward && CObUsb::MirrorControl (&Setup, Data, nSeq)) return;
	EnterCritical ();				// no box: STALL (unless the host gave up meanwhile)
	if (m_Ctl.not_forwarded (nSeq)) { m_MirStats.nCtlStall++; CompleteControl (0, -1); }
	LeaveCritical ();
}

void CSidecarGadget::MirrorLogStats (CLogger *pLogger)
{
	EnterCritical ();
	TMirStats s = m_MirStats;
	unsigned nOutUnder = m_Stats.nOutUnder, nOutOver = m_Stats.nOutOver;
	u8 Last[MidiFilter::kHead];
	int nLast = m_ToRytmFilter.LastDropped (Last);
	LeaveCritical ();
#ifdef CIRCLE_GADGET_STRAY				// circle-gadget-stray.patch: completions with no transfer armed
	unsigned nStray = CDWUSBGadgetEndpoint::GetStrayCount (), nSetupAborts = CDWUSBGadgetEndpoint0::GetSetupAbortCount ();
#else
	unsigned nStray = 0, nSetupAborts = 0;
#endif
	char LastHex[3 * MidiFilter::kHead + 2] = "-";	// the last SysEx the filter dropped toward the box: its head
	for (int i = 0; i < nLast; i++)
	{
		static const char Hex[] = "0123456789abcdef";
		LastHex[3 * i] = Hex[Last[i] >> 4], LastHex[3 * i + 1] = Hex[Last[i] & 15];
		LastHex[3 * i + 2] = i + 1 < nLast ? ' ' : 0;
	}
	pLogger->Write (From, LogNotice,
		"mirror %s box %s | in ch %u blocks %u sent %u drop %u | out ch %u blocks %u bad %u under %u over %u extra %u lost %u late %u anchor %u | "
		"ctl %u stall %u abort %u (setup %u) late %u stray %u | pipe in %u drop %u out %u drop %u gone %u reset %u parked %u | alt bad %u | "
		"midi from %u to-mac %u to-rytm %u filtered %u/%u (last %s) full %u norytm %u",
		"shown", m_bMirBoxUp ? "up" : "none", m_nMirInCh, s.nInBlocks, s.nInSent, s.nInDrop,
		m_nMirOutCh, s.nOutBlocks, s.nOutBad, nOutUnder, nOutOver, s.nOutExtra, m_MirExtra.dropped, m_MirExtra.late, s.nOutAnchor, s.nCtl, s.nCtlStall, s.nCtlAbort, nSetupAborts, s.nCtlLate, nStray,
		s.nPipeIn, s.nPipeInDrop, s.nPipeOut, s.nPipeOutDrop, s.nBoxGoneDrop, CObUsb::MirrorPipeResets (), CObUsb::MirrorParked (), s.nAltBad,
		m_Stats.nMidiFromHost, m_Stats.nMidiToHost, m_Stats.nMidiToRytm,
		m_ToRytmFilter.DroppedMessages (), m_ToRytmFilter.DroppedPackets (), LastHex, m_Stats.nMidiFull, m_Stats.nMidiNoRytm);
}

#endif	// CIRCLE_GADGET_MIRROR

