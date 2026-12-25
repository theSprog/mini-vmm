/* tests/unit/@ident@_test.c — @name@，判据来自 include/devices/pci/@ident@_regs.h */
#include "pci_guest.h"
#include "devices/pci/@ident@_regs.h"

PG_DEVICE(@ident@_device_type);

static uint32_t rd(uint32_t reg) { return (uint32_t)pg_rd(0, reg, 4); }
static void wr(uint32_t reg, uint32_t v) { pg_wr(0, reg, 4, v); }

static void case_identity(void)
{
    T_CASE("the guest finds the device");
    pg_start("@name@");
    CHECK_U64(pg_cfg_rd(PCI_VENDOR_ID, 2), @UPPER@_VENDOR_ID, "vendor");
    CHECK_U64(pg_cfg_rd(PCI_DEVICE_ID, 2), @UPPER@_DEVICE_ID, "device");
    CHECK_U64(rd(@UPPER@_REG_ID), @UPPER@_ID_VALUE, "ID register");
}

static void case_registers(void)
{
    T_CASE("registers");
    pg_start("@name@");
    wr(@UPPER@_REG_SCRATCH, 0x12345678);
    CHECK_U64(rd(@UPPER@_REG_SCRATCH), 0x12345678, "scratch keeps its value");
    pg_wr(0, @UPPER@_REG_SCRATCH, 2, 0xffff);
    CHECK_U64(rd(@UPPER@_REG_SCRATCH), 0x12345678, "a 16-bit write is ignored");
    CHECK_U64(pg_rd(0, @UPPER@_REG_SCRATCH, 2), 0, "a 16-bit read returns 0");
    CHECK_U64(pg_rd(0, @UPPER@_BAR0_SIZE - 4, 8), 0, "an access past the end of the BAR");
    wr(@UPPER@_REG_ID, 0);
    CHECK_U64(rd(@UPPER@_REG_ID), @UPPER@_ID_VALUE, "the ID register is read-only");
}

static void case_interrupt(void)
{
    T_CASE("the interrupt stays until every reason is acknowledged");
    pg_start("@name@");
    CHECK(!pg_irq(), "no interrupt at first");
    wr(@UPPER@_REG_IRQ, 1);
    wr(@UPPER@_REG_IRQ, 4);
    CHECK_U64(rd(@UPPER@_REG_IRQ), 5, "both reasons are pending");
    CHECK(pg_irq(), "raised");
    wr(@UPPER@_REG_IRQ_ACK, 1);
    CHECK(pg_irq(), "one reason is left");
    wr(@UPPER@_REG_IRQ_ACK, 4);
    CHECK(!pg_irq(), "all acknowledged");
}

static void case_reset(void)
{
    T_CASE("a reset brings back the state after power-on");
    pg_start("@name@");
    wr(@UPPER@_REG_SCRATCH, 1);
    wr(@UPPER@_REG_IRQ, 1);
    pg_reset();
    CHECK_U64(rd(@UPPER@_REG_SCRATCH), 0, "scratch");
    CHECK_U64(rd(@UPPER@_REG_IRQ), 0, "interrupt reasons");
    CHECK(!pg_irq(), "interrupt line");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    case_identity();
    case_registers();
    case_interrupt();
    case_reset();
    return T_SUMMARY();
}
