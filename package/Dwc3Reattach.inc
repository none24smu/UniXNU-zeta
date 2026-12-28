
// zeta: ci/pre-build.sh appends this to UniXNU's scripts/native-dwc3-console.c, whose state it needs.
// Leaves the bus and joins it again. A controller that was attached must go through its core soft reset before run/stop may be
// set again (Linux dwc3_gadget_soft_connect; Synopsys DWC_usb31 programming guide 4.1.9): only clearing and setting run/stop
// never brought the Duo 2 back. The reset loses the event buffer's and the endpoints' setup, so this repeats unixnu_dwc3_init's.
// Text not yet sent stays in the ring and goes out after the host has configured the device. While detached, between() may work
// on the PHY. Called from a thread: polls from timers and output return at once while busy is held.
extern void IOSleep(unsigned int milliseconds);
int unixnu_dwc3_reattach(void (*between)(void));
int unixnu_dwc3_reattach(void (*between)(void))
{
    if (!active) return 1;
    while (__atomic_exchange_n(&busy, true, __ATOMIC_ACQUIRE)) IOSleep(1);
    int result = 0;
    configured = false;
    write_reg(DCTL, read_reg(DCTL) & ~((1u << 31) | (15u << 5)));
    for (unsigned i = 0; i < 50 && !(read_reg(DSTS) & (1u << 22)); i++) {
        write_reg(GEVNTCOUNT, read_reg(GEVNTCOUNT) & 0xfffc); // it halts once its events are taken
        IOSleep(1);
    }
    if (between) between();
    IOSleep(150); // longer than the host's debounce
    for (unsigned ep = 0; ep < EP_COUNT; ep++) { transfer_active[ep] = false; resources[ep] = 0; }
    command_positions[0] = command_positions[1] = 0;
    ep0_state = 0; status_started = false; event_position = 0;
    write_reg(DCTL, (read_reg(DCTL) & ~((1u << 31) | (15u << 5))) | (1u << 30));
    for (unsigned i = 0; i < 100 && (read_reg(DCTL) & (1u << 30)); i++) IOSleep(1);
    if (read_reg(DCTL) & (1u << 30)) result = 2;
    write_reg(GCTL, (read_reg(GCTL) & ~((3u << 12) | (3u << 4) | (1u << 1) | (1u << 3))) | (2u << 12) | (qcom_usb0 ? 1u : 0));
    write_reg(0xc200, read_reg(0xc200) & ~((1u << 6) | (1u << 8)));
    if (qcom_usb0) write_reg(0xf8810, read_reg(0xf8810) | (1u << 20) | (1u << 28));
    memset(&dma, 0, sizeof(dma)); cache_sync(&dma, sizeof(dma));
    write_reg(GEVNTADRLO, (uint32_t)dma_physical); write_reg(GEVNTADRHI, (uint32_t)(dma_physical >> 32));
    write_reg(GEVNTSIZ, EVENT_BYTES | (1u << 31)); write_reg(GEVNTCOUNT, read_reg(GEVNTCOUNT) & 0xfffc);
    write_reg(DCFG, read_reg(DCFG) & ~((127u << 3) | 7u));
    write_reg(DEVTEN, 7); write_reg(DALEPENA, 0);
    if (!command(0, 9, 0, 0, 0)) result = 3;
    for (unsigned ep = 0; ep < EP_COUNT; ep++) if (!command(ep, 2, 1, 0, 0)) result = 4;
    if (!endpoint(0, 0, 64, false) || !endpoint(1, 0, 64, false)) result = 5;
    arm_setup();
    if (!transfer_active[0]) result = 6;
    write_reg(DCTL, read_reg(DCTL) | (1u << 31));
    __atomic_store_n(&busy, false, __ATOMIC_RELEASE);
    return result;
}

// Called by every path that ends in PSCI SYSTEM_RESET, just before it: devices that write to memory by themselves are stopped (the
// Wi-Fi driver sets it). May run with interrupts off: no locks, no sleep.
void (*zeta_before_reset)(void);
