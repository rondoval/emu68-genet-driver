// SPDX-License-Identifier: MPL-2.0 OR GPL-2.0+
/*
 * rings.c - the logic tier's program for netdev's rings (tests/README.md):
 * the addresses that bcmgenet-rx.c and bcmgenet-tx.c write into the
 * descriptors, over a fake register block, with bcmgenet-rxpool.c's buffers.
 *
 *     LogicRings <step>...
 *
 * Each step, then the state after it as step.N.*:
 *
 *     start=<offset>       the rings as START leaves them, a DMA address <offset> higher than the 68k's
 *     receive=<frames>     so many frames received: bcmgenet_netdev_rx(), the stack taking them all
 *     send=<segments>      one packet of so many segments, through bcmgenet_netdev_tx_submit()
 *
 * A descriptor's address prints less the offset, so as the 68k address it leads to.
 */

#include "genet.device/src/bcmgenet-rx.c"

#include <stdlib.h>
#include <string.h>

#include <dma_mem.h>
#include <genet/bcmgenet-tx.h>

#include <emu68test/kv.h>
#include "support.h"

#define POOL_SPARE 64u        /* pool buffers beyond the ring's */
#define FRAME_LENGTH 128u     /* a received frame, its status block included */
#define SEGMENT_LENGTH 100u   /* a segment to send */
#define ALL_RAM_END 0x7fffffffu /* every buffer here is in the RAM GENET reaches */

static UBYTE segments[ND_TX_MAX_SEGS][SEGMENT_LENGTH];
static APTR taken[RX_DESCS]; /* the buffers the stack took in the last receive= */
static ULONG takenCount;

/**
 * take_frames() - nso_RxInput(): the stack takes every frame.
 * @stack: the stack's context.
 * @descs: the frames.
 * @count: how many.
 *
 * Return: @count.
 */
static ULONG take_frames(APTR stack, const struct NetDevRxDesc *descs, ULONG count)
{
    (void)stack;
    for (ULONG i = 0; i < count && takenCount < RX_DESCS; i++)
        taken[takenCount++] = descs[i].nrd_Cookie;
    return count;
}

static const struct NetDevStackOps stackOps = {.nso_RxInput = take_frames};

/**
 * leads_to() - The 68k address a descriptor's address leads to.
 * @unit: the unit.
 * @ring: the ring's descriptors, GENET_RX_OFF or GENET_TX_OFF.
 * @slot: the descriptor.
 *
 * Return: the address.
 */
static APTR leads_to(const struct GenetUnit *unit, ULONG ring, ULONG slot)
{
    return (APTR)(logic_register(unit, ring + slot * DMA_DESC_SIZE + DMA_DESC_ADDRESS_LO) - unit->dmaOffset);
}

/**
 * step_start() - Make the pool, the rings and the TX bookkeeping.
 * @context: the unit.
 * @prefix: the step's prefix.
 * @operands: the DMA offset.
 *
 * Return: FALSE for no number, or without memory.
 */
static BOOL step_start(void *context, const char *prefix, const char *operands)
{
    struct GenetUnit *unit = context;
    ULONG offset;

    (void)prefix;
    if (!logic_numbers(operands, &offset, 1))
        return FALSE;
    unit->dmaOffset = offset;
    unit->dma_ctx.regions[0] = (struct dma_mem_region){.start = 0, .end = ALL_RAM_END};
    unit->dma_ctx.count = 1;
    unit->ndStackOps = &stackOps;
    unit->ndRxBatch = RX_DESCS;
    unit->ndRxBatchDescs = calloc(RX_DESCS, sizeof(struct NetDevRxDesc));
    unit->ndTxTsb = calloc(TX_DESCS, GENET_STATUS64_LEN);
    unit->ndTxDone = calloc(ND_TXDONE_RING_N, sizeof(struct GenetTxDone));
    unit->rx_ring.rx_control_block = calloc(RX_DESCS, sizeof(struct enet_cb));
    if (unit->ndRxBatchDescs == NULL || unit->ndTxTsb == NULL || unit->ndTxDone == NULL ||
        unit->rx_ring.rx_control_block == NULL)
        return FALSE;
    if (bcmgenet_rx_pool_create(unit, RX_DESCS + POOL_SPARE) != GENET_OK || bcmgenet_init_rx_queues(unit) != GENET_OK)
        return FALSE;
    unit->ndStarted = TRUE;
    return TRUE;
}

/**
 * step_receive() - Let the hardware complete frames, and take them.
 * @context: the unit.
 * @prefix: the step's prefix.
 * @operands: how many frames.
 *
 * Prints as buffers_ok whether the stack got the buffers the descriptors led to, in order.
 *
 * Return: FALSE for no number of frames that fits the ring.
 */
static BOOL step_receive(void *context, const char *prefix, const char *operands)
{
    struct GenetUnit *unit = context;
    ULONG frames;
    APTR filled[RX_DESCS];

    if (!logic_numbers(operands, &frames, 1) || frames == 0 || frames > RX_DESCS)
        return FALSE;
    const ULONG first = unit->rx_ring.rx_cons_index;
    for (ULONG i = 0; i < frames; i++)
    {
        const ULONG slot = (first + i) % RX_DESCS;
        filled[i] = leads_to(unit, GENET_RX_OFF, slot);
        logic_register_set(unit, GENET_RX_OFF + slot * DMA_DESC_SIZE + DMA_DESC_LENGTH_STATUS,
                           (FRAME_LENGTH << DMA_BUFLENGTH_SHIFT) | DMA_SOP | DMA_EOP);
    }
    logic_register_set(unit, RDMA_PROD_INDEX, first + frames);

    takenCount = 0;
    logic_print_number(prefix, ".received", (ULONG)bcmgenet_netdev_rx(unit, RX_DESCS));
    logic_print_flag(prefix, ".buffers_ok", takenCount == frames && memcmp(filled, taken, frames * sizeof(APTR)) == 0);
    return TRUE;
}

/**
 * step_send() - Submit one packet, and compare its descriptors with it.
 * @context: the unit.
 * @prefix: the step's prefix.
 * @operands: how many segments.
 *
 * Prints as status_ok and segments_ok whether the descriptors lead to the packet's status block and to its
 * segments, in order.
 *
 * Return: FALSE for no number of segments the driver takes.
 */
static BOOL step_send(void *context, const char *prefix, const char *operands)
{
    struct GenetUnit *unit = context;
    struct NetDevSg list[ND_TX_MAX_SEGS];
    ULONG count;

    if (!logic_numbers(operands, &count, 1) || count == 0 || count > ND_TX_MAX_SEGS)
        return FALSE;
    for (ULONG i = 0; i < count; i++)
        list[i] = (struct NetDevSg){.nsg_Data = segments[i], .nsg_Len = SEGMENT_LENGTH};
    const struct NetDevTxDesc packet = {.ntd_Segs = list, .ntd_NumSegs = (UWORD)count};
    const ULONG first = unit->tx_ring.tx_prod_index;
    logic_print_number(prefix, ".accepted", (ULONG)bcmgenet_netdev_tx_submit(unit, &packet, 1));
    logic_print_number(prefix, ".descriptors", unit->tx_ring.tx_prod_index - first);

    logic_print_flag(prefix, ".status_ok", leads_to(unit, GENET_TX_OFF, first % TX_DESCS) ==
                                               (UBYTE *)unit->ndTxTsb + first % TX_DESCS * GENET_STATUS64_LEN);
    BOOL matching = TRUE;
    for (ULONG i = 0; i < count; i++)
        matching = matching && leads_to(unit, GENET_TX_OFF, (first + 1 + i) % TX_DESCS) == segments[i];
    logic_print_flag(prefix, ".segments_ok", matching);
    return TRUE;
}

/**
 * print_state() - After each step: how many RX descriptors lead to the buffer their slot holds.
 * @context: the unit.
 * @prefix: the step's prefix.
 */
static void print_state(const void *context, const char *prefix)
{
    const struct GenetUnit *unit = context;
    char key[LOGIC_KEY_TEXT];
    ULONG armed = 0;

    for (ULONG slot = 0; unit->ndStarted && slot < RX_DESCS; slot++)
    {
        const APTR buffer = unit->rx_ring.rx_control_block[slot].data_buffer;
        if (buffer != NULL && leads_to(unit, GENET_RX_OFF, slot) == buffer)
            armed++;
    }
    logic_print_number(prefix, ".armed", armed);
    logic_print_number(prefix, ".held", unit->ndRxHeld);
    logic_key(key, prefix, ".forbids");
    kv_num(key, logic_forbids());
}

static const struct LogicStep steps[] = {
    {"start", step_start},
    {"receive", step_receive},
    {"send", step_send},
};

static const struct LogicProgram program = {"rings", steps, LOGIC_COUNT_OF(steps), print_state};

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
