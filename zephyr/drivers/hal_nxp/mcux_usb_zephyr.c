/* SPDX-License-Identifier: MPL-2.0 */
/*
 * What the MCUX USB device controller driver needs from Zephyr, in place of the SDK components
 * of an MCUXpresso SDK build: the OSA critical sections, and the USB clock (and PHY), which the
 * SoC and board setup only enable for the Zephyr USB drivers.
 */
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/toolchain.h>
#include <fsl_clock.h>
#include <fsl_os_abstraction.h>
#include <usb.h>
#include <usb_device_config.h>
#if USB_DEVICE_CONFIG_EHCI
#include <usb_phy.h>
#endif

/* As the OSA's Zephyr port does. Weak, in case that port is built in too. */
__weak void OSA_EnterCritical(uint32_t* sr)
{
    *sr = irq_lock();
}

__weak void OSA_ExitCritical(uint32_t sr)
{
    irq_unlock(sr);
}

#if defined(CONFIG_SOC_MCXN236)
/* the FRDM-MCXN236 crystal, which the USB PHY PLL runs from */
#ifndef C2USB_MCUX_USB_XTAL_HZ
#define C2USB_MCUX_USB_XTAL_HZ 24000000U
#endif
#define C2USB_MCUX_USB_PHY_NODE DT_PHANDLE(C2USB_MCUX_USB_NODE, phy_handle)

/* As the FRDM-MCXN236 board setup does for the Zephyr EHCI drivers (USB_DC_NXP_EHCI) */
static void usb1_supply_and_clock_init(void)
{
    SPC0->ACTIVE_VDELAY = 0x0500;
    /* DCDC at 1.8 V, CORELDO at 1.1 V (1.0 V by default) */
    SPC0->ACTIVE_CFG &= ~SPC_ACTIVE_CFG_CORELDO_VDD_DS_MASK;
    SPC0->ACTIVE_CFG |= SPC_ACTIVE_CFG_DCDC_VDD_LVL(0x3) | SPC_ACTIVE_CFG_CORELDO_VDD_LVL(0x3) |
                        SPC_ACTIVE_CFG_SYSLDO_VDD_DS_MASK | SPC_ACTIVE_CFG_DCDC_VDD_DS(0x2u);
    while ((SPC0->SC & SPC_SC_BUSY_MASK) != 0U)
    {
    }
    if ((SCG0->LDOCSR & SCG_LDOCSR_LDOEN_MASK) == 0U)
    {
        SCG0->TRIM_LOCK = SCG_TRIM_LOCK_TRIM_LOCK_KEY(0x5a5a) | SCG_TRIM_LOCK_TRIM_UNLOCK_MASK;
        SCG0->LDOCSR |= SCG_LDOCSR_LDOEN_MASK;
        while ((SCG0->LDOCSR & SCG_LDOCSR_VOUT_OK_MASK) == 0U)
        {
        }
    }
    SYSCON->AHBCLKCTRLSET[2] |= SYSCON_AHBCLKCTRL2_USB_HS_MASK | SYSCON_AHBCLKCTRL2_USB_HS_PHY_MASK;
    SCG0->SOSCCFG &= ~(SCG_SOSCCFG_RANGE_MASK | SCG_SOSCCFG_EREFS_MASK);
    /* crystal of 20 to 30 MHz */
    SCG0->SOSCCFG = BIT(SCG_SOSCCFG_RANGE_SHIFT) | BIT(SCG_SOSCCFG_EREFS_SHIFT);
    SCG0->SOSCCSR |= SCG_SOSCCSR_SOSCEN_MASK;
    while ((SCG0->SOSCCSR & SCG_SOSCCSR_SOSCVLD_MASK) == 0U)
    {
    }
    SYSCON->CLOCK_CTRL |=
        SYSCON_CLOCK_CTRL_CLKIN_ENA_MASK | SYSCON_CLOCK_CTRL_CLKIN_ENA_FM_USBH_LPT_MASK;
    CLOCK_EnableClock(kCLOCK_UsbHs);
    CLOCK_EnableClock(kCLOCK_UsbHsPhy);
    CLOCK_EnableUsbhsPhyPllClock(kCLOCK_Usbphy480M, C2USB_MCUX_USB_XTAL_HZ);
    CLOCK_EnableUsbhsClock();
}
#endif

static int c2usb_mcux_usb_clock_init(void)
{
#if defined(CONFIG_SOC_SERIES_K2X) || defined(CONFIG_SOC_SERIES_K6X)
    /* as the SoC setup does for the Zephyr USB drivers: 48 MHz divided from the PLL */
    CLOCK_EnableUsbfs0Clock(kCLOCK_UsbSrcPll0, CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC);
#elif defined(CONFIG_SOC_MCXN236)
    usb_phy_config_struct_t phy_config = {
        DT_PROP_OR(C2USB_MCUX_USB_PHY_NODE, tx_d_cal, 0),
        DT_PROP_OR(C2USB_MCUX_USB_PHY_NODE, tx_cal_45_dp_ohms, 0),
        DT_PROP_OR(C2USB_MCUX_USB_PHY_NODE, tx_cal_45_dm_ohms, 0),
    };

    usb1_supply_and_clock_init();
    (void)USB_EhciPhyInit((uint8_t)kUSB_ControllerEhci0, C2USB_MCUX_USB_XTAL_HZ, &phy_config);
#else
#error "the USB clock setup of this SoC is missing"
#endif
    return 0;
}

SYS_INIT(c2usb_mcux_usb_clock_init, PRE_KERNEL_1, 0);
