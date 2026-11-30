// pi/engine/kernel.h - the Pi engine's kernel (docs/pi-engine.md): init order and core 0's loop.
#ifndef _kernel_h
#define _kernel_h

#include <circle/actled.h>
#include <circle/bcmwatchdog.h>
#include <circle/cputhrottle.h>
#include <circle/devicenameservice.h>
#include <circle/exceptionhandler.h>
#include <circle/interrupt.h>
#include <circle/koptions.h>
#include <circle/logger.h>
#include <circle/net/netsubsystem.h>
#include <circle/sched/scheduler.h>
#include <circle/serial.h>
#include <circle/timer.h>
#include <circle/types.h>
#include <circle/usb/usbhcidevice.h>
#include <circle/usb/usbmidi.h>
#include <SDCard/emmc.h>

#include "console.h"
#include "cores.h"
#include "gadget.h"
#include "sidecar_gadget.h"
#include "guard.h"
#include "ob_usb.h"
#include "usb_mode.h"
#include "tcp_link.h"
#include "web.h"
#include "power_state.h"
#include "thermal.h"
#include "cpuclock.h"
#include "usbnet_cfg.h"		// the USB-C network's keys and the boot's choice (docs/usb-network.md)

class CWifi;				// wifi.h: Wi-Fi (off by default)

class CKernel
{
public:
	CKernel (void);
	boolean Initialize (void);
	void Run (void);

private:
	// The FIFO target per link, in frames, when no fifo= is given (docs/pi-engine.md "FIFO target"). USB: the
	// Rytm's latency (2 ms), measured on the stock Rytm: core 3's card work blocks up to 1.2 ms (a DSP SAMPLE
	// refill from the card) and 1.3-1.7 ms (a prepare), so 72 left 6 frames and 48 underflowed. TCP: rytm-emu asks in bursts on a Mac (its frame requests are not paced like the
	// Rytm's USB IN stream), so the emulator link holds more; the emulator is a test harness, latency is free.
	static const unsigned FifoUsb = 96;
	static const unsigned FifoTcp = 288;

	void UpdateMIDI (void);
	void UpdateUsbPair (void);			// the two-box device (S8c): the boxes in the slots, the transports' boxes, the pair file
	boolean			m_bUsbPair = TRUE;		// usbpair= (1): the pair kept and followed; 0 the one-box device
	static void MIDIPacketHandler (unsigned nCable, u8 *pPacket, unsigned nLength);
	static void MIDIRemoved (CDevice *pDevice, void *pContext);
	static boolean Core0Command (const char *pCmd, void *pParam);	// the console's, for the Sidecar
	// the USB-C mode (usb_mode.h; docs/usb-mirror.md "The setting"): usbmode= on the console, cmdline usb=
	void ApplyUsbMode (void);
	int UsbShown (void) const;			// what the computer sees: -1 no Sidecar gadget, 0 the Sidecar device, 1 the box, 2 between
	boolean UsbCommand (const char *pCmd);
	static void ToHost (const u8 *pData, int nLength);	// the engine's SysEx for the host (control core)
	void SelfCheck (void);
	void LogStats (void);
	void LoadClock (boolean bCard);				// cpumhz= (/.sidecar/cpu.txt, cmdline): at boot
	void SetClock (unsigned nSettingMHz);			// the CPU clock option (cpuclock.h): the clock and the log
	void FollowClock (void);				// the stats tick: the ARM clock read back
	void MeasureClock (void);				// every 10 s: the clock the firmware measures, against the one it reports
	unsigned AskedMHz (void) const;				// the clock the setting asks for on this board (cpuclock::asked_mhz)
	void ThermalStep (unsigned nTempC);			// the temperature warning (thermal.h): once a second, from LogStats
	void ReadPower (boolean bLog);				// the supply (power_state.h): at boot, every 10 s, logged on a change and once a minute
	void StopAndReboot (const char *pWhy, boolean bTryboot = FALSE);
	void BootStep (unsigned nStep);			// a boot stage (the watchdog fed; bTryboot above: the firmware reads tryboot.txt once)
	void UseLink (const char *pSpec);			// usb | tcp | tcp:IP:PORT
	// net=auto at boot (usbnet_pi.h): a computer on USB-C whose network driver starts in time gets the network
	boolean UsbNetProbe (const usbnet::Options &rOpt, unsigned nGadgetT0, const char **ppWhy);
	static void WebStatus (CString *pOut, void *pParam);
	static int WebBox (int nTopic, int nSlot, char *pOut, int nMax, void *pParam);	// the /ws topics boxes, box@S, clock@S (web.h)
	static void WebHealth (CString *pOut, void *pParam);	// GET /health: the open one (paircode.h's open set)	// the web page's /status (web.h)

private:
	// do not change this order
	CActLED			m_ActLED;
	CKernelOptions		m_Options;
	CDeviceNameService	m_DeviceNameService;
	CSerialDevice		m_Serial;
	CLogTee			m_LogTee;		// the logger's target: m_Serial and the web page's log (web.h)
	CEngineExceptionHandler	m_ExceptionHandler;
	CInterruptSystem	m_Interrupt;
	CTimer			m_Timer;
	CLogger			m_Logger;
	CScheduler		m_Scheduler;		// the network's tasks (core 0)
	CCPUThrottle		m_CPUThrottle;
	CEMMCDevice		m_EMMC;
	CUSBHCIDevice		m_USBHCI;
	u8			m_IP[4], m_NetMask[4];	// cmdline ip= netmask= (default 192.168.77.2/24): before m_Net
	alignas (CNetSubSystem) u8 m_NetStore[sizeof (CNetSubSystem)];	// built in Initialize: Ethernet, or Wi-Fi (wifi.h)
	CNetSubSystem		&m_Net;
	CEngineCores		m_Cores;
	CConsole		m_Console;
	CObUsbTransport		m_Usb;
	CTcpTransport		m_Tcp;
	CBcmWatchdog		m_Watchdog;
	CTransport		*m_pTransport;
	CUSBMIDIDevice *volatile m_pMIDI;
	usb_mode::Mode		m_UsbMode = usb_mode::kSidecar;	// the mode in force (ApplyUsbMode)
	usb_mode::From		m_UsbFrom = usb_mode::kDefault;
	unsigned		m_nUsbModes = 0;		// the modes this unit can show (usb_mode::modes: bit m)
	boolean			m_bUsbStored = FALSE;		// usbmode= chose one this boot
	usb_mode::Mode		m_UsbStored = usb_mode::kSidecar;
	volatile boolean	m_bUsbApply = FALSE;		// a usbmode= to apply in Run's loop
	CSidecarGadget		*m_pSidecar;		// USB-C: "Sidecar", UAC2 + MIDI (sidecar_gadget.h), gadget=sidecar
	CSidecarMIDIGadget	*m_pGadget;		// or P1's MIDI echo (gadget.h), gadget=midi; both 0 with gadget=0
	unsigned		m_nLastStats;
	const char		*m_pGadgetMode;		// gadget= (sidecar, midi, 0)
	boolean			m_bNetOK;		// m_Net.Initialize succeeded: link=tcp refused without it
	powerstate::State	m_Power;		// the supply as the firmware reports it (ReadPower)
	// the SoC temperature: LogStats reads it once a second (a mailbox call) and everything else uses that reading
	// (the STATUS page, /status, the warning); thermal.h's warning, and the Rytm's popup owed until it was shown
	thermal::State		m_Thermal;
	volatile unsigned	m_nTempC = 0;		// the last reading, 0: none yet (plain reads from the web task)
	thermal::Popup		m_ThermalPopup;
	// the CPU clock option (cpuclock.h): the setting (1500 = the board's full clock), the clock the cores run at (read back
	// when it was set, then after each CCPUThrottle::Update and once a second: FollowClock); capped: below the full clock, so Circle's Update does not run (it
	// would raise the clock again when the SoC is cool)
	unsigned		m_nClockSetting = 1500;
	volatile unsigned	m_nClockMHz = 0;
	volatile unsigned	m_nMeasuredMHz = 0;	// MeasureClock's last reading, 0: none yet
	volatile unsigned	m_nAsleepPct[4] = {};	// the last second's share of each core in a counted wfe, and the wakes
	volatile unsigned	m_nWakes[4] = {};
	boolean			m_bClockCapped = FALSE;
	unsigned		m_nThrottleAt = 0;	// CTimer::GetClockTicks () of the last CCPUThrottle::Update (main loop)
	boolean			m_bWeb;			// web=1 and the network is up
	volatile boolean	m_bSaveClock;		// cpumhz= changed: /.sidecar/cpu.txt written by core 0's loop (tmp + rename)
	void SaveClock (void);
#if RASPPI >= 5 && !defined (SIDECAR_NO_GADGET)
	unsigned		m_nTestSecs = 0;	// testsecs= (docs/pi5.md "Engine test mode"): 0 off
	boolean			m_bTestCard = FALSE;	// testcard=1 with testsecs=: the card in use, Sidecar's folders only (card_guard.h)
	void UsbTestTick (void);			// core 0's loop: the log to the card, the reboot at the end
#endif
	CWifi			*m_pWifi;		// wifi.h: always made (its console commands), the chip only with wifi=1|scan
};

#endif
