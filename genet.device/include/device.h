// SPDX-License-Identifier: MPL-2.0 OR GPL-2.0+
#ifndef _GENET_DEVICE_H
#define _GENET_DEVICE_H

/*
 * This driver speaks the netdev ABI (<devices/netdev.h>) exclusively. There are
 * no openers, no buffer-management callbacks and no per-protocol queues:
 * packets move zero-copy between the stack's DMA memory and the hardware rings.
 */

#if defined(__INTELLISENSE__)
#define asm(x)
#define __attribute__(x)
#endif

#include <exec/devices.h>
#include <exec/interrupts.h>
#include <exec/semaphores.h>
#include <exec/types.h>

#include <errors.h>
#include <types.h>
#include <bcm_gpio.h>
#include <devtree.h>
#include <dma_mem.h>
#include <intline.h>
#include <reset_guard.h>
#include <timing.h>

#include <devices/netdev.h>
#include <perf.h> /* datapath timing (PERF_T0/PERF_ADD, struct perf) */

#include <genet/phy.h>
#include <genet/bcmgenet.h>
#include <genet/bcmgenet-regs.h> /* GENET_MDF_MCAST_MAX sizes the unit's filter list */
#include <runtime_config.h>

/* Datapath perf slots (emu68-common <perf.h>), reported as [genet] by
 * bcmgenet_perf_tick(). Order must match genet_perf_names[] in device.c. */
enum GenetProfSlot
{
	GP_RX_DRAIN,  /* whole RX drain ring walk (netdev: excl. recycle) */
	GP_RX_SCAN,   /*   its first pass: status reads, buffer swaps, NoSync invalidates */
	GP_RX_FLUSH,  /* nso_RxInput hand-up (lock wait + stack work) */
	GP_TX_SUBMIT, /* netdev tx_submit / SANA-II write: cache work + ring writes + doorbell */
	GP_TX_HARVEST,/* bcmgenet_tx_harvest completion sweep + nso_TxDone */
	GP_RX_WAKE,   /* RX interrupt -> the unit task reaches its RX poll */
	GP_RX_COPY,   /* SANA-II, per frame: the opener's CopyToBuff */
	GP_RX_REPLY,  /* SANA-II, per frame: ReplyMsg of the read */
	GP_SLOT_COUNT
};

/* RX interrupt-moderation histograms (emu68-common perf_hist), reported beside
 * the slots. Bucket counts = bounds in device.c + the open last bucket. */
#define GENET_RX_PENDING_BOUNDS 13 /* frames in the ring when a poll starts */
#define GENET_RX_IRQ_GAP_BOUNDS 13 /* us between two RX interrupts */
#define GENET_RX_HELD_BOUNDS 13	   /* RX buffers the stack holds when the ladder finds the ring quiet */

/*
 * Internal status codes, from emu68-common <errors.h>. None of these crosses the
 * netdev ABI — the command handlers in netdev_api.c translate to NDERR_*.
 *
 * Two sign conventions live in this driver, each for a reason:
 *   - Functions returning only a status use an unsigned result, 0 for success
 *     and a positive errno otherwise (GENET_OK / ENOMEM / EIO / EINVAL below).
 *   - The PHY layer keeps Linux's negative-errno convention, because its
 *     functions return a register value and an error through the same s32, so
 *     the sign is what tells them apart.
 */
#define GENET_OK 0

#define LIB_MIN_VERSION 39 /* we use memory pools */

/* Resident priority, in the device's own header rather than the runtime config:
 * it is baked into the ROM tag at build time, not read from ENV:genet.prefs. */
#define DEVICE_PRIORITY -90

/* Free-BD watermark: only re-read TDMA_CONS_INDEX when the producer's cached
 * view of the hardware consumer says free slots fell below this. Must exceed
 * the max descriptors per packet (ND_TX_MAX_SEGS). */
#define TX_CONS_REFRESH_BDS 16U

/* netdev geometry. The RX pool size resolves at ATTACH: an explicit
 * RX_POOL_BUFS runtime config is an absolute operator override; 0 (auto,
 * the default) sizes from the stack's declared hold budget. The ring uses
 * 256, the rest covers frames the stack holds in socket receive queues —
 * it must fit the sum of the open connections' receive windows or RX drops
 * to pool-dry. The recycle ring is sized with it at ATTACH (next power of
 * two ≥ pool). */
#define ND_TX_MAX_SEGS 8u	  /* scatter-gather bound advertised in the caps */
#define ND_TXDONE_RING_N 512u
#define ND_TXDONE_RING_MASK (ND_TXDONE_RING_N - 1u)

/* Auto-pool headroom over ring + stack budget: buffers parked in the SPSC
 * recycle ring between a stack release and the unit-task drain. */
#define ND_RX_RECLAIM_SLACK 64u

/*
 * Unit-task pacing. Not configurable. The housekeeping tick is the
 * interrupt watchdog and the TX-done sweep of last resort; the link poll rides
 * on it, rounded up to whole ticks.
 *
 * GENET v5 (BCM2711) does not reliably raise the link-up interrupt at 10 Mbps,
 * so polling — not the interrupt — is what converges the link; the interrupt is
 * only a latency optimisation. 1 s matches Linux phylib's PHY_STATE_TIME.
 */
#define GENET_UNIT_STACK_BYTES 65536UL /* 64 KB */
#define GENET_PERIODIC_TASK_MS 200u
#define GENET_LINK_POLL_MS 1000u

/* The poll period as the unit task counts it: housekeeping ticks, rounded up,
 * so the poll never comes early. */
#define GENET_LINK_POLL_TICKS \
	((GENET_LINK_POLL_MS + GENET_PERIODIC_TASK_MS - 1u) / GENET_PERIODIC_TASK_MS)

/*
 * The pins of the SoC's GPIO block that a Pi 4 and CM4 wire to the Ethernet PHY.
 *
 * The two management pins are in the range Emu68 keeps (0 to 29). It rewrites their
 * function, GENET's, with every change of the PiStorm bus's direction, so the driver
 * leaves the function alone and sets only their pulls, which Emu68 does not touch.
 * The data pins are the driver's to set up, unless the tree marks one as taken.
 */
#define PIN_RGMII_MDIO 28u
#define PIN_RGMII_MDC 29u
#define PIN_RGMII_DATA_FIRST 46u /* RXCLK; this one and RXCTL are pulled up, the others down */
#define PIN_RGMII_RXCTL 47u
#define PIN_RGMII_DATA_LAST 57u  /* TXD3 */

/*
 * Interrupt-moderation seed values, replaced at runtime by
 * NETDEV_CMD_SET_COALESCE (which `netdev-stats RXUSECS/RXFRAMES/TXFRAMES`
 * reaches by hand). The frame thresholds must stay within the hardware's
 * DMA_INTR_THRESHOLD_MASK (511) and the timeout within DMA_TIMEOUT_MASK.
 *
 * GENET_COAL_RX_USECS is the compromise for a stack that states no RX profile,
 * and the top rung of the latency profile's burst ladder. GENET_COAL_RX_BULK_USECS
 * is the longer timeout for traffic nobody waits for: everything under the
 * throughput profile, and a consumer that has fallen behind under the latency
 * one. At line rate the frame threshold fires first either way.
 */
#define GENET_COAL_RX_USECS 500u
#define GENET_COAL_RX_FRAMES 64u
#define GENET_COAL_TX_FRAMES 32u
#define GENET_COAL_RX_BULK_USECS 1000u

struct GenetDevice;
struct GenetS2; /* the SANA-II side, sana2_unit.h */

/*
 * Unit lifecycle. UNCONFIGURED -> CONFIGURED at the first NETDEV_CMD_ATTACH,
 * which probes the controller and creates the PHY; CONFIGURED <-> ONLINE on
 * START/STOP, which only start and stop hardware. STOP therefore returns to
 * CONFIGURED, and everything a START needs is still there.
 */
typedef enum
{
	STATE_UNCONFIGURED = 0,
	STATE_CONFIGURED,
	STATE_ONLINE
} UnitState;

/*
 * TX ring state — PRODUCER-OWNED IN FULL (ndo_TxSubmit context; the stack's
 * core lock makes that a single logical producer). The descriptors live in
 * the controller's own BD RAM and are read by the DMA engine alone, so BD
 * slots are recycled straight off the hardware consumer index: no consumer
 * state takes part, and the ring needs no lock. Cookies travel to the unit
 * task through the separate ndTxDone FIFO (see struct GenetTxDone).
 */
struct bcmgenet_tx_ring
{
	u16 tx_prod_index; /* BDs handed to hardware (16-bit modular) */
	u16 hw_cons_cache; /* cached TDMA_CONS_INDEX; refreshed on low water */
};

/*
 * TX-done FIFO element. gtd_End is the producer BD index just past the
 * packet, so the entry is complete once the hardware consumer has reached it
 * — see bcmgenet_tx_harvest(). A packet the sanity gate rejects is pushed
 * with gtd_End == tx_prod_index: a zero-BD packet, completed in submission
 * order behind whatever is already queued.
 *
 * gtd_Bytes is the frame length, carried so the byte and packet counters can
 * be tallied where the frame actually reaches the wire (bcmgenet_tx_harvest)
 * rather than where it is queued. It also identifies the sanity-gate rejects:
 * they are the only entries with a length of zero. A frame is at most
 * ND_TX_MAX_SEGS full segments, well inside 16 bits.
 */
struct GenetTxDone
{
	APTR gtd_Cookie;
	u16 gtd_End;
	u16 gtd_Bytes;
};

struct bcmgenet_rx_ring
{
	struct enet_cb *rx_control_block; /* Rx ring buffer control block */
	u16 rx_cons_index;				  /* Rx last consumer index */
	u16 old_discards;
};

/* RX ring slot bookkeeping (the TX ring keeps none — see bcmgenet_tx_ring). */
struct enet_cb
{
	APTR descriptor_address;
	APTR data_buffer; /* the slot's pool buffer, its 68k address */
};

/*
 * Every counter the driver keeps.
 *
 * Written from three contexts and read from one: the RX drain and the TX
 * harvest run on the unit task, the submit path bumps tx_rejected/tx_bad in the
 * calling stack's context, and the ISR owns the irq0_ tallies. All of those are
 * single aligned longwords or 64-bit values the unit task alone accumulates, so
 * a read on the unit task needs no guard.
 */
struct internal_stats
{
	/* The four a normal packet bumps */
	u64 rx_packets;
	u64 rx_bytes;
	u64 tx_packets;
	u64 tx_bytes;

	/* RX, beyond the per-frame pair: everything here is an exception. */
	u64 rx_dropped;	 /* no pool buffer, or stack backpressure */
	u32 rx_pool_dry; /* the pool-dry share of rx_dropped */
	u32 rx_overruns; /* RX HW miss (discard counter) */
	/* RBUF FIFO overflow, accumulated. The hardware counter saturates and is
	 * rearmed by writing 0, so it cannot be reported raw and stay monotonic:
	 * bcmgenet_mib_rbuf_ovfl() folds each read's delta in here. */
	u32 rx_fifo_errors;
	u32 rx_fifo_last; /* last raw register value, for that delta */
	u32 rx_other_errors;
	u32 rx_crc_errors;
	u32 rx_over_errors;
	u32 rx_frame_errors;
	u32 rx_length_errors;
	u32 rx_fragmented_errors;

	/* TX, beyond the per-frame pair. */
	u64 tx_dropped;	  /* accepted, then completed unsent at STOP */
	u32 tx_rejected;  /* TxSubmit calls that accepted nothing (ring full) */
	u32 tx_bad;		  /* descriptors refused by the sanity gate (garbage SG) */

	/* ISR-owned: the total, then what each fire carried. */
	u32 irq0_count;		  /* IRQ0 fires (RX/TX/error) */
	u32 irq0_rx_count;	  /* IRQ0 fires that included RXDMA_DONE */
	u32 irq0_tx_count;	  /* IRQ0 fires that included TXDMA_DONE */
	u32 irq0_other_count; /* IRQ0 fires with neither TX nor RX DONE */

	/* Unit-task-owned: what the driver did about interrupt moderation. */
	u32 tx_irq_arms;	  /* times the unit task armed TXDMA_DONE (backpressure only) */
	u32 rx_level_changes; /* times the RX burst ladder reprogrammed the coalescer */
	u32 rx_bulk_arms;	  /* quiet re-arms at the bulk level: the consumer was behind, nobody waiting */
};

/*
 * Ordered by ACCESS PATH, not by topic: the fields a packet touches come
 * first and contiguously, the setup and teardown state last.
 *
 * Two placement rules, both load-bearing:
 *   - struct Unit MUST stay first. io_Unit points at this struct and the
 *     command path casts it straight back (device.c, netdev_api.c).
 *   - The PROFILE-only telemetry goes LAST. Its storage is unconditional so
 *     that every debug tier shares one layout, which means ~300 bytes that a
 *     release build never touches; in the middle of the struct they would
 *     push the datapath apart for nothing.
 *
 * Ownership is noted per block and is the real invariant: the datapath takes
 * no locks, so who writes a field is what makes it safe.
 */
struct GenetUnit
{
	struct Unit unit; /* FIRST, always: io_Unit is cast to this struct */
	struct ExecBase *sysBase; /* the device's, copied at unit creation */

	/* --- datapath: reached by both halves ---------------------------- */
	APTR genetBase;	  /* every MMIO access in the driver */
	struct GenetDevice *device;
	struct Task *task; /* the ISR's Signal() target */
	APTR ndStackCtx;   /* first argument of every nso_* callback */
	const struct NetDevStackOps *ndStackOps;
	volatile BOOL ndStarted; /* delivery gate: set/cleared by unit task */
	UnitState state;
	u32 dmaOffset; /* what genet_bus_addr() adds to a 68k address, modulo 2^32 */

	/* --- datapath: RX drain (unit task only) -------------------------- */
	struct bcmgenet_rx_ring rx_ring;
	u16 ndRxBatch;      /* frames handed up per nso_RxInput call = one stack lock
	                       hold = one GRO merge run; the capacity of ndRxBatchDescs,
	                       and the RX poll weight (one batch drained per wakeup).
	                       Negotiated at ATTACH from the stack's nda_RxBatch, clamped
	                       to RX_DESCS (a batch can't exceed the ring). */
	/* RX marshalling buffer: the drain fills it with up to ndRxBatch
	 * NetDevRxDesc and hands it to nso_RxInput. CPU-only (metaPool), sized
	 * at ATTACH to the negotiated ndRxBatch. */
	struct NetDevRxDesc *ndRxBatchDescs;
	APTR *rxFree;		/* free-buffer stack out of the rxSlab pool (bcmgenet-rxpool.c) */
	u32 rxFreeCount;
	u32 ndRxHeld;		/* buffers currently owned by the stack */

	/* RX recycle ring: producer = ndo_RxRelease (stack context), consumer =
	 * unit task. Sized at ATTACH to cover the whole pool (each buffer can
	 * be in flight at most once), so it never fills. */
	APTR *ndRecycle;
	u32 ndRecycleMask; /* ring capacity − 1 (power of two) */
	volatile u32 ndRecycleProd;
	volatile u32 ndRecycleCons;

	/* RX moderation by profile (NETDEV_CMD_SET_RX_PROFILE); the rules are with
	 * bcmgenet_rx_moderate(). All of it belongs to the unit task, and the
	 * drain reads rxLadder on every re-arm. */
	u32 rxProfile;		 /* NDRP_*; NDRP_UNSTATED (0) until the stack says */
	u32 rxLevel;		 /* burst ladder level in force */
	u8 rxLadder;		 /* the ladder drives the RX coalescer (else: static values) */
	u8 coalPinned;		 /* an explicit SET_COALESCE holds the static values, whatever the profile */

	/* --- datapath: TX submit (stack context) + harvest (unit task) ----
	 * The direct-call surface (TxSubmit/RxRelease/DmaAlloc/DmaFree) runs in
	 * FOREIGN task context, serialized against itself by the stack's core
	 * lock — one logical producer. Nothing here takes a lock: every object
	 * crossing the two contexts is a single-producer/single-consumer ring
	 * (ndRecycle above, ndTxDone below), and the TX BD ring is
	 * producer-to-hardware only. All nso_* callbacks come from the unit task. */
	struct bcmgenet_tx_ring tx_ring;
	APTR ndTxTsb; /* TX status blocks: one 64-byte block per ring slot,
	               * indexed by the packet's SOP slot and submitted as its
	               * first descriptor. */
	/* TX-done cookie FIFO: producer = ndo_TxSubmit, consumer = unit task
	 * (bcmgenet_tx_harvest). Sized well past the BD ring's packet capacity so
	 * a late harvest never throttles the producer — and so an unharvested
	 * entry can never age past the 16-bit half-window its completion test
	 * relies on. */
	struct GenetTxDone *ndTxDone;
	volatile u32 ndTxDoneProd;
	volatile u32 ndTxDoneCons;
	/* TX-done interrupt on demand. The submitter counts the ndo_TxSubmit calls
	 * it answered short — the one case in which the ABI tells the stack to
	 * wait for nso_TxDone; the unit task remembers how many it has settled
	 * (unit_task.c). One writer each, like the FIFO indices above. */
	volatile u32 ndTxRefused;
	u32 ndTxRefusedSeen;
	/* ndo_TxSubmit calls in progress. Single-writer (the stack serializes its
	 * own submits), read by the unit task's STOP quiesce, which must not
	 * complete while a submitter that passed the ndStarted gate is still
	 * queueing cookies. */
	volatile u32 ndTxBusy;
	/* Scanned per TX segment by tx_desc_ok() -> dma_addr_reachable(), so it
	 * sits with the TX path rather than with the pools it also describes.
	 * Only `count` and the first region or two are ever read on a Pi. */
	struct dma_mem_ctx dma_ctx; /* the Emu68 RAM GENET reaches, all of it at dmaOffset; backs dmaPool */

	/* --- counters, bumped per frame ----------------------------------- */
	struct internal_stats internalStats;

	/* --- warm: interrupt plumbing and link state ----------------------
	 * The ISR carries no state to the bottom half: Exec signals are the
	 * atomic, level-latched ISR->task channel, and the task reads the rings
	 * themselves rather than replaying status bits. One signal per source,
	 * because the sources want different treatment — see the unit task's
	 * datapath block.
	 *
	 * IRQ0 carries every source this driver uses. IRQ1 is per-priority-queue
	 * RX/TX only, and the driver runs one ring each way, so it never fires. */
	BYTE rx_signal;				  /* RX DMA done */
	BYTE tx_signal;				  /* TX DMA done, and the submit-path kick */
	BYTE link_signal;			  /* link/PHY-detect */
	BOOL irq0_installed;		  /* irq0_isr is on irq0_line */
	struct dt_interrupt irq0_interrupt; /* IRQ0 as the device tree names it: DevTreeParse() */
	struct int_line irq0_line;	  /* its line at the device's interrupt library, once the unit has started */
	struct Interrupt irq0_isr;
	struct phy_device *phydev;
	/* The link as last published (bcmgenet_link_publish), whoever holds the
	 * unit: the personalities are notified of changes to it, and
	 * NETDEV_CMD_GET_LINK reads it. */
	struct NetDevLinkState linkState;

	/* Interrupt moderation as the operator set it with NETDEV_CMD_SET_COALESCE,
	 * seeded from the GENET_COAL_* defaults at UnitOpen. Held here rather than
	 * programmed straight into the hardware so a value set while the unit is
	 * stopped survives to the next start, as the RX filter does. Read when the
	 * coalescer is reprogrammed, not per frame.
	 *
	 * The RX pair is the operator's OVERRIDE and is read only while coalPinned
	 * (bcmgenet_rx_moderation_reset). */
	u32 coalTxFrames;
	u32 coalRxFrames;
	u32 coalRxUsecs;

	/* --- cold: setup, configuration, teardown -------------------------- */
	struct dma_pool *dmaPool; /* region-restricted DMA pool (Emu68 RAM) */
	APTR metaPool;			  /* ordinary Exec pool for CPU-only metadata */
	u32 unitNumber;
	u8 currentMacAddress[6];
	/* RX frames 2 bytes further into the buffer (RBUF_ALIGN_2B), programmed at
	 * every START: set by a personality that copies frames out, whose copy
	 * source then has the IP header 4-aligned. netdev hands the buffer up and
	 * keeps the frame right behind the 64-byte RSB. */
	BOOL rxAlign2;
	struct Device *timerBase; /* the unit task's timer.device, for GetSysTime() */

	/* Device tree */
	const u8 *localMacAddress;
	struct tGpioRegs *gpioBase;
	struct clock clock; /* timing.h: what every wait and time stamp reads */

	/* PHY */
	phy_interface_t phy_interface;
	u8 phyaddr;

	/* The attaching request's reply port. Identifies the owning opener: only it
	 * may STOP, DETACH or SET_MAC, so a diagnostic tool holding the same unit
	 * open cannot tear the live stack's attachment down. */
	struct MsgPort *ndOwnerPort;

	/* RX buffer pool: rxPoolTotal × RX_BUF_LENGTH out of one DMA slab, made
	 * by bcmgenet_rx_pool_create(). The netdev personality sizes it at ATTACH
	 * from ndRxPoolBufs; the hot side of it (rxFree/Count, ndRxHeld) is up with
	 * the RX drain. */
	u32 ndRxPoolBufs; /* latched prefs value at UnitOpen; 0 = auto,
	                   * resolved at ATTACH from nda_RxHoldReq */
	u32 rxPoolTotal;  /* pool size (rxFree capacity) */
	APTR rxSlab;

	/* Reception filter, reprogrammed only by NETDEV_CMD_SET_RXFILTER. */
	UWORD ndFilterFlags;	 /* NDFF_* as requested by the stack */
	BOOL ndPromisc;			 /* effective promiscuity (incl. all-multi fallback) */
	UWORD ndMcastCount;		 /* exact multicast MACs held in the MDF slots */
	u8 ndMcastList[GENET_MDF_MCAST_MAX][6];

	/* The SANA-II personality: openers and what only SANA-II keeps. Allocated
	 * with the unit, freed with it. */
	struct GenetS2 *s2;

	/* --- cold: telemetry storage, written under PROFILE only -----------
	 * Last on purpose: the storage is unconditional so every tier shares one
	 * layout, so in a release build this is dead weight that must not sit
	 * between fields a packet touches.
	 *
	 * Datapath timing (emu68-common <perf.h>): the [genet] perf instance.
	 * Slots live in the allocated unit (ROM-able: no writable statics); the
	 * name table and prefix are rodata. bcmgenet_perf_tick reports it via
	 * perf_report() every ~2 s. */
	struct perf_counter gu_PerfSlots[GP_SLOT_COUNT];
	struct perf gu_Perf;
	u32 gu_ProfTicks; /* mib_check tick divider for the ~2 s report */

	/* What the RX coalescer actually does, which the averages cannot show:
	 * how many frames a poll finds waiting and how far apart RX interrupts
	 * are. The two stamps are get_time() values with 0 for "none":
	 * gu_RxIrqLast is the ISR's own (previous RX interrupt), gu_RxIrqPending
	 * is handed to the task, which clears it, so that a poll the task
	 * signalled itself does not count as an interrupt wakeup. */
	u32 gu_RxPendingBuckets[GENET_RX_PENDING_BOUNDS + 1];
	struct perf_hist gu_RxPendingHist;
	u32 gu_RxIrqGapBuckets[GENET_RX_IRQ_GAP_BOUNDS + 1];
	struct perf_hist gu_RxIrqGapHist;
	/* the burst ladder's view, taken whenever it finds the ring quiet */
	u32 gu_RxHeldBuckets[GENET_RX_HELD_BOUNDS + 1];
	struct perf_hist gu_RxHeldHist;
	u32 gu_RxIrqLast;
	u32 gu_RxIrqPending;
};

/**
 * genet_bus_addr() - Give the address GENET's DMA uses for a buffer.
 * @unit: the unit.
 * @buffer: the buffer, in the RAM GENET reaches: from dmaPool, or passed by dma_addr_reachable().
 *
 * Return: the address, for a descriptor.
 */
static inline u32 genet_bus_addr(const struct GenetUnit *unit, const void *buffer)
{
	return (u32)buffer + unit->dmaOffset;
}

struct GenetDevice
{
	struct Device device;
	ULONG segList;
	struct ExecBase *sysBase; /* cached: $4 is an Amiga-bus read on PiStorm */
	struct GenetRuntimeConfig runtimeConfig;
	struct Library *utilityBase;
	struct int_service interrupts; /* intline.h: interrupt.library, or gic400.library where there is none */
	struct reset_guard resetGuard; /* pre-reset DMA quiesce hooks */
	struct SignalSemaphore openLock; /* held through each open and close, whose waits break Exec's Forbid(); expunge only tries it */

	// For now, we'll just assume there can be only one unit
	struct GenetUnit *unit;
};

void beginIO(struct IOStdReq *io asm("a1"), struct GenetDevice *base asm("a6"));
LONG abortIO(struct IOStdReq *io asm("a1"), struct GenetDevice *base asm("a6"));

/* Unit interface */
u32 DevTreeParse(struct GenetUnit *unit);
u32 UnitTaskStart(struct GenetUnit *unit);
void UnitTaskStop(struct GenetUnit *unit);

u32 UnitOpen(struct GenetUnit *unit, u32 unitNumber, u32 flags);
u32 UnitConfigure(struct GenetUnit *unit);
u32 UnitOnline(struct GenetUnit *unit);
void UnitOffline(struct GenetUnit *unit);
u32 UnitClose(struct GenetUnit *unit);

/**
 * genet_rx_wake_account() - PROFILE: an RX interrupt's wakeup has reached its
 * poll; account it in the rx_wake slot (GP_RX_WAKE) from the ISR's
 * gu_RxIrqPending stamp, and clear the stamp.
 * @unit: the unit.
 *
 * Nothing outside PROFILE builds. A poll the task signalled itself carries no
 * stamp.
 */
static inline void genet_rx_wake_account(struct GenetUnit *unit)
{
#ifdef PROFILE
	if (unit->gu_RxIrqPending != 0)
	{
		PERF_ADD(&unit->gu_Perf, GP_RX_WAKE, unit->gu_RxIrqPending);
		unit->gu_RxIrqPending = 0;
	}
#else
	(void)unit;
#endif
}

/* Command processing (unit task context): ProcessCommand routes a request
 * from the unit port to its personality and replies when it is done. */
void ProcessCommand(struct IOStdReq *io);
BYTE netdev_process_command(struct GenetUnit *unit, struct IOStdReq *io); /* io_Error to set */

/* netdev plumbing (netdev_api.c), unit task only */
void netdev_drain_recycle(struct GenetUnit *unit);
/* The datapath half of a unit-task wakeup while the unit is online: TX harvest,
 * the RX poll its interrupt asked for, and the re-arm. @sigset is what woke it. */
void netdev_service(struct GenetUnit *unit, ULONG sigset);
/* Tell the attached stack about unit->linkState (bcmgenet_link_publish). */
void netdev_link_notify(struct GenetUnit *unit);
/* Last close while still attached: drop the attachment before the unit task
 * stops, then stop the datapath once it has, without calling the stack. */
void netdev_force_detach(struct GenetUnit *unit);
void netdev_force_stop(struct GenetUnit *unit);

#endif
