// SPDX-License-Identifier: MPL-2.0 OR GPL-2.0+
/*
 * tree.c - the logic tier's program for what the driver takes from the device
 * tree and does with the PHY's pins (tests/README.md): devtree_parse.c over a
 * tree the harness serves, and unit.c's pin setup over a block of memory.
 *
 *     LogicTree tree=<file> <step>...
 *
 * Each step, then the state after it as step.N.*:
 *
 *     tree=<file>          the blob to serve. Always the first step.
 *     ram=<start>,<end>    one more block of Emu68's RAM, as dma_mem_init() finds them
 *     parse                DevTreeParse()
 *     pins                 the pin setup UnitConfigure() makes, over GPIO registers that hold
 *                          PIN_PATTERN each
 */

#include "genet.device/src/devtree_parse.c"
#include "genet.device/src/unit.c"

#include <string.h>

#include <iomem.h>

#include <emu68test/kv.h>
#include "support.h"

#define RAM_NUMBERS 2u    /* a block's start and end */
#define PIN_PATTERN 0xffu /* each byte of the GPIO registers before the setup: no pin is as it leaves them */

static BOOL served; /* a tree is there */

/**
 * step_tree() - Serve a blob.
 * @context: the unit.
 * @prefix: the step's prefix.
 * @operands: the file.
 *
 * Return: FALSE for a file that is no tree.
 */
static BOOL step_tree(void *context, const char *prefix, const char *operands)
{
    (void)context;
    (void)prefix;
    served = operands != NULL && logic_devicetree_file(operands) != NULL;
    return served;
}

/**
 * step_ram() - Add a block of RAM.
 * @context: the unit.
 * @prefix: the step's prefix.
 * @operands: its start and its end, exclusive.
 *
 * Return: FALSE for operands that are not two numbers, or one block too many.
 */
static BOOL step_ram(void *context, const char *prefix, const char *operands)
{
    struct GenetUnit *unit = context;
    ULONG numbers[RAM_NUMBERS];

    (void)prefix;
    if (!logic_numbers(operands, numbers, RAM_NUMBERS) || unit->dma_ctx.count == DMA_MEM_MAX_REGIONS)
        return FALSE;
    unit->dma_ctx.regions[unit->dma_ctx.count++] = (struct dma_mem_region){.start = numbers[0], .end = numbers[1]};
    return TRUE;
}

/**
 * print_ram() - Print the blocks of RAM the unit is left with, as ram.N.start and ram.N.end.
 * @unit: the unit.
 * @prefix: the step's prefix.
 */
static void print_ram(const struct GenetUnit *unit, const char *prefix)
{
    char key[LOGIC_KEY_TEXT];

    for (u32 i = 0; i < unit->dma_ctx.count; i++)
    {
        logic_key(key, prefix, ".ram.%lu.start", (unsigned long)i);
        kv_hex(key, unit->dma_ctx.regions[i].start);
        logic_key(key, prefix, ".ram.%lu.end", (unsigned long)i);
        kv_hex(key, unit->dma_ctx.regions[i].end);
    }
}

/**
 * step_parse() - Find the unit's GENET in the tree, and print what was found.
 * @context: the unit.
 * @prefix: the step's prefix.
 * @operands: none.
 *
 * Return: FALSE for operands, or without a tree.
 */
static BOOL step_parse(void *context, const char *prefix, const char *operands)
{
    struct GenetUnit *unit = context;
    struct ExecBase *SysBase = unit->sysBase;
    char key[LOGIC_KEY_TEXT];

    if (operands != NULL || !served)
        return FALSE;
    unit->genetBase = NULL;
    const BOOL found = DevTreeParse(unit) == GENET_OK;
    logic_print_flag(prefix, ".found", found);
    if (!found)
        return TRUE;

    logic_key(key, prefix, ".registers");
    kv_hex(key, (ULONG)unit->genetBase);
    logic_key(key, prefix, ".gpio");
    kv_hex(key, (ULONG)unit->gpioBase);
    logic_key(key, prefix, ".offset");
    kv_hex(key, unit->dmaOffset);
    logic_key(key, prefix, ".mac");
    logic_print_address(key, unit->localMacAddress);
    /* The number at the GIC, which is what gic400.library takes */
    logic_key(key, prefix, ".irq");
    kv_num(key, CDT_GetGicNumber(OpenResource((CONST_STRPTR) "devicetree.resource"), &unit->irq0_interrupt));
    logic_print_number(prefix, ".phy", unit->phyaddr);
    logic_print_text(prefix, ".mode", phy_string_for_interface(unit->phy_interface));
    print_ram(unit, prefix);
    return TRUE;
}

/**
 * step_pins() - Set the PHY's pins up, and print the GPIO registers: function.N and pull.N, by register.
 * @context: the unit.
 * @prefix: the step's prefix.
 * @operands: none.
 *
 * Return: FALSE for operands.
 */
static BOOL step_pins(void *context, const char *prefix, const char *operands)
{
    static struct tGpioRegs registers;
    struct GenetUnit *unit = context;
    char key[LOGIC_KEY_TEXT];

    memset(&registers, PIN_PATTERN, sizeof(registers));
    unit->gpioBase = &registers;
    SetupMDIO(unit);
    SetupRGMII(unit);
    for (ULONG i = 0; i < LOGIC_COUNT_OF(registers.GPFSEL); i++)
    {
        logic_key(key, prefix, ".function.%lu", (unsigned long)i);
        kv_hex(key, mmio_read32(&registers.GPFSEL[i]));
    }
    for (ULONG i = 0; i < LOGIC_COUNT_OF(registers.GPIO_PUP_PDN_CNTRL_REG); i++)
    {
        logic_key(key, prefix, ".pull.%lu", (unsigned long)i);
        kv_hex(key, mmio_read32(&registers.GPIO_PUP_PDN_CNTRL_REG[i]));
    }
    return operands == NULL;
}

/**
 * print_state() - After each step: nothing but the balance of Forbid().
 * @context: the unit.
 * @prefix: the step's prefix.
 */
static void print_state(const void *context, const char *prefix)
{
    char key[LOGIC_KEY_TEXT];

    (void)context;
    logic_key(key, prefix, ".forbids");
    kv_num(key, logic_forbids());
}

static const struct LogicStep steps[] = {
    {"tree", step_tree},
    {"ram", step_ram},
    {"parse", step_parse},
    {"pins", step_pins},
};

static const struct LogicProgram program = {"tree", steps, LOGIC_COUNT_OF(steps), print_state};

/**
 * main() - Make each step.
 * @argc: the argument count.
 * @argv: the steps.
 *
 * Return: logic_main()'s.
 */
int main(int argc, char **argv)
{
    return logic_main(&program, logic_unit_create(), argc, argv);
}
