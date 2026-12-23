// pi/engine/tests/shim_teensy/imxrt.h - the few names teensy/mirror_relay/relay.cpp takes from the Teensy core, for
// test_relay_link.cpp. The clock is the test's; the USB2 PHY's registers are plain words that read as already up.
#pragma once
#include <stdint.h>

extern uint32_t g_millis;
inline uint32_t millis () { return g_millis; }
inline uint32_t micros () { return g_millis * 1000; }
inline void delay (uint32_t ms) { g_millis += ms; }
#define F_CPU_ACTUAL 600000000u
#define ARM_DWT_CYCCNT (g_millis * 600000u)
inline void __disable_irq () {}
inline void __enable_irq () {}

enum { IRQ_USB1, IRQ_USB2 };
#define NVIC_DISABLE_IRQ(n)
#define NVIC_ENABLE_IRQ(n)
#define NVIC_CLEAR_PENDING(n)
#define NVIC_SET_PRIORITY(n, p)
inline void attachInterruptVector (int, void (*) (void)) {}
#define IMXRT_USB1_ADDRESS 1
#define IMXRT_USB2_ADDRESS 2

inline uint32_t g_reg;
#define USB1_USBCMD g_reg
#define USB_USBCMD_RS 1u
#define CCM_ANALOG_PLL_USB2_DIV_SELECT 0u
#define CCM_ANALOG_PLL_USB2_BYPASS 0u
#define CCM_ANALOG_PLL_USB2_POWER 1u
#define CCM_ANALOG_PLL_USB2_ENABLE 1u
#define CCM_ANALOG_PLL_USB2_EN_USB_CLKS 1u
#define CCM_ANALOG_PLL_USB2_LOCK 1u
inline uint32_t g_pll = 1;
#define CCM_ANALOG_PLL_USB2 g_pll
#define CCM_ANALOG_PLL_USB2_SET g_reg
#define CCM_ANALOG_PLL_USB2_CLR g_reg
#define CCM_CCGR6 g_reg
#define CCM_CCGR_ON 3
#define CCM_CCGR6_USBOH3(n) (n)
#define USBPHY2_CTRL_CLR g_reg
#define USBPHY2_CTRL_SET g_reg
#define USBPHY2_PWD g_reg
#define USBPHY_CTRL_SFTRST 0u
#define USBPHY_CTRL_CLKGATE 0u
#define USBPHY_CTRL_ENUTMILEVEL2 0u
#define USBPHY_CTRL_ENUTMILEVEL3 0u
inline void _reboot_Teensyduino_ () {}
