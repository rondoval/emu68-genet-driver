// SPDX-License-Identifier: GPL-2.0+
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#include <clib/devicetree_protos.h>
#else
#define __NOLIBBASE__
#define EXEC_BASE_NAME SysBase /* a local in every function: see GenetUnit.sysBase */
#include <proto/exec.h>
#include <proto/devicetree.h>
#endif

#include <exec/types.h>

#include <devtree.h>

#include <debug.h>
#include <device.h>
#include <types.h>

#define GENET_COMPATIBLE "brcm,bcm2711-genet-v5" /* the GENET of a Pi 4 and CM4, whose pins and PHY this driver knows */
#define GPIO_COMPATIBLE "brcm,bcm2711-gpio"		 /* the GPIO controller that the pins of device.h are on */
#define PHY_ADDRESS_MAX MDIO_PMD_MASK			 /* an address on the MDIO bus has 5 bits */
#define PHY_ADDRESS_NONE 0xffffffffu			 /* the tree gives none */

/**
 * open_ethernet() - Open the node of the unit's GENET, the device tree's ethernetN.
 * @unit: the unit; unitNumber says which.
 * @DeviceTreeBase: devicetree.resource.
 *
 * Return: the node; NULL when there is none, it is another kind of controller (a Pi 5's), or its status says that
 * a driver may not take it.
 */
static APTR open_ethernet(const struct GenetUnit *unit, APTR DeviceTreeBase)
{
	char alias[] = "ethernet0";
	alias[sizeof(alias) - 2] = (char)('0' + unit->unitNumber);
	CONST_STRPTR path = DT_GetAlias(DeviceTreeBase, (CONST_STRPTR)alias);
	APTR key = path != NULL ? DT_OpenKey(path) : NULL;

	if (!DT_IsCompatible(DeviceTreeBase, key, (CONST_STRPTR)GENET_COMPATIBLE) || !DT_IsAvailable(DeviceTreeBase, key))
	{
		Kprintf("[genet] %s: %s is no free " GENET_COMPATIBLE "\n", __func__, alias);
		DT_CloseKey(key);
		return NULL;
	}
	return key;
}

/**
 * find_mac_address() - Find the station address the firmware gave the port.
 * @unit: the unit; fills localMacAddress.
 * @DeviceTreeBase: devicetree.resource.
 * @key: the GENET's node.
 *
 * The station address is the one property with no fallback: it is copied into the unit at ATTACH and programmed
 * into UMAC_MAC0/1 at every start, so a missing or short property has to fail the open rather than be read past.
 *
 * Return: FALSE when the node has none.
 */
static BOOL find_mac_address(struct GenetUnit *unit, APTR DeviceTreeBase, APTR key)
{
	APTR property = DT_FindProperty(key, (CONST_STRPTR) "local-mac-address");
	if (property == NULL || DT_GetPropLen(property) < sizeof(unit->currentMacAddress))
	{
		Kprintf("[genet] %s: no usable local-mac-address property\n", __func__);
		return FALSE;
	}

	const u8 *mac = DT_GetPropValue(property);
	Kprintf("[genet] %s: local-mac-address: %02lx:%02lx:%02lx:%02lx:%02lx:%02lx\n", __func__, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	unit->localMacAddress = mac;
	return TRUE;
}

/**
 * find_registers() - Find GENET's registers and its interrupt.
 * @unit: the unit; fills genetBase and irq0_number.
 * @DeviceTreeBase: devicetree.resource.
 * @key: the GENET's node.
 *
 * Return: FALSE when the node lacks one of them.
 */
static BOOL find_registers(struct GenetUnit *unit, APTR DeviceTreeBase, APTR key)
{
	unit->genetBase = DT_GetBaseAddressVirtual(DeviceTreeBase, key, 0);
	if (unit->genetBase == NULL)
	{
		Kprintf("[genet] %s: Failed to get base address for GENET\n", __func__);
		return FALSE;
	}
	KprintfT("[genet] %s: register base: %08lx\n", __func__, unit->genetBase);

	/* Only IRQ0 is used; IRQ1 is read to confirm that the node names both, as a GENET's does. */
	s32 irq0 = DT_GetInterrupt(DeviceTreeBase, key, 0);
	s32 irq1 = DT_GetInterrupt(DeviceTreeBase, key, 1);
	if (irq0 < 0 || irq1 < 0)
	{
		Kprintf("[genet] %s: Failed to get interrupt numbers\n", __func__);
		return FALSE;
	}
	unit->irq0_number = (u32)irq0;
	return TRUE;
}

/**
 * find_phy() - Find the PHY the port is wired to: its address on the MDIO bus, and the mode of the link to it.
 * @unit: the unit; fills phy_interface and phyaddr.
 * @DeviceTreeBase: devicetree.resource.
 * @key: the GENET's node.
 *
 * Return: FALSE when the node leads to no PHY, or to one without a valid address.
 */
static BOOL find_phy(struct GenetUnit *unit, APTR DeviceTreeBase, APTR key)
{
	CONST_STRPTR mode = DT_GetPropValue(DT_FindProperty(key, (CONST_STRPTR) "phy-mode"));
	unit->phy_interface = mode ? interface_for_phy_string((const char *)mode) : PHY_INTERFACE_MODE_NA;

	const u32 handle = DT_GetPropertyValueULONG(DeviceTreeBase, key, "phy-handle", 0);
	APTR phy = DT_FindByPHandle(DeviceTreeBase, key, handle);
	if (phy == NULL)
	{
		Kprintf("[genet] %s: Failed to find phy key for handle %08lx\n", __func__, (ULONG)handle);
		return FALSE;
	}

	const u32 address = DT_GetPropertyValueULONG(DeviceTreeBase, phy, "reg", PHY_ADDRESS_NONE);
	if (address > PHY_ADDRESS_MAX)
	{
		Kprintf("[genet] %s: Invalid phy address %08lx\n", __func__, (ULONG)address);
		return FALSE;
	}
	unit->phyaddr = (u8)address;
	KprintfT("[genet] %s: %s at %lx, phy-mode %s\n", __func__, DT_GetKeyName(phy), (ULONG)address,
			 phy_string_for_interface(unit->phy_interface));
	return TRUE;
}

/**
 * dma_reaches() - Whether GENET reaches a block of RAM through a DMA window.
 * @window: the window.
 * @region: the block.
 *
 * GENET's addresses have 40 bits, but the driver writes the low word of a descriptor's address alone.
 *
 * Return: TRUE when the whole block is in the window, at addresses of 32 bits.
 */
static BOOL dma_reaches(const struct dt_dma_window *window, const struct dma_mem_region *region)
{
	const bus_addr_t last = region->end - 1u + window->offset;

	return region->start >= window->start && region->end <= window->end && (last >> 32) == 0;
}

/**
 * find_dma_window() - Find which of Emu68's RAM GENET reaches, and at which offset.
 * @unit: the unit; fills dmaOffset and keeps in dma_ctx only the blocks GENET reaches, so that dmaPool and
 * dma_addr_reachable() know of no others.
 * @DeviceTreeBase: devicetree.resource.
 * @key: the GENET's node.
 *
 * One offset holds for all: the window is that of the first block, Exec's order, that GENET reaches at all.
 *
 * Return: FALSE when GENET reaches none.
 */
static BOOL find_dma_window(struct GenetUnit *unit, APTR DeviceTreeBase, APTR key)
{
	struct dma_mem_ctx *ram = &unit->dma_ctx;
	struct dt_dma_window window;
	u32 first = 0;

	while (first < ram->count &&
		   !(DT_GetDmaWindow64(DeviceTreeBase, key, ram->regions[first].start,
							   ram->regions[first].end - ram->regions[first].start, &window) &&
			 dma_reaches(&window, &ram->regions[first])))
		first++;
	if (first == ram->count)
	{
		Kprintf("[genet] %s: GENET reaches none of the RAM\n", __func__);
		return FALSE;
	}

	u32 kept = 0;
	for (u32 i = first; i < ram->count; i++)
	{
		if (dma_reaches(&window, &ram->regions[i]))
			ram->regions[kept++] = ram->regions[i];
	}
	ram->count = kept;
	unit->dmaOffset = (u32)window.offset;
	Kprintf("[genet] %s: DMA reaches %08lx..%08lx, offset %08lx, %lu RAM block(s)\n", __func__, (ULONG)window.start,
			(ULONG)window.end, (ULONG)unit->dmaOffset, (ULONG)kept);
	return TRUE;
}

/**
 * find_gpio() - Find the registers of the GPIO controller the PHY's pins belong to, and ask for the data pins.
 * @unit: the unit; fills gpioBase.
 * @DeviceTreeBase: devicetree.resource.
 *
 * The management pins are not asked for: Emu68 keeps them, and sets them up for GENET (device.h).
 *
 * Return: FALSE when the device tree has no controller that a driver may take, or marks a data pin as taken.
 */
static BOOL find_gpio(struct GenetUnit *unit, APTR DeviceTreeBase)
{
	APTR key = DT_FindCompatible(DeviceTreeBase, NULL, (CONST_STRPTR)GPIO_COMPATIBLE, DT_STATUS_OKAY);

	unit->gpioBase = DT_GetBaseAddressVirtual(DeviceTreeBase, key, 0);
	BOOL usable = unit->gpioBase != NULL;
	if (!usable)
		Kprintf("[genet] %s: no free " GPIO_COMPATIBLE " with an address\n", __func__);
	for (u32 pin = PIN_RGMII_DATA_FIRST; usable && pin <= PIN_RGMII_DATA_LAST; pin++)
	{
		usable = DT_IsPinFree(DeviceTreeBase, key, pin);
		if (!usable)
			Kprintf("[genet] %s: GPIO %lu is taken\n", __func__, (ULONG)pin);
	}
	return usable;
}

/**
 * DevTreeParse() - Find the unit's GENET in the device tree: its registers, interrupt, station address, PHY and
 * GPIO, the RAM it reaches by DMA, and the clock.
 * @unit: the unit, with the RAM dma_mem_init() found in dma_ctx; fills localMacAddress, genetBase, irq0_number,
 * phy_interface, phyaddr, gpioBase, dmaOffset and clock, and cuts dma_ctx to what GENET reaches.
 *
 * Return: GENET_OK, or ENODEV when devicetree.resource, the node or something the driver needs of it is missing.
 */
u32 DevTreeParse(struct GenetUnit *unit)
{
	struct ExecBase *SysBase = unit->sysBase;
	APTR DeviceTreeBase = OpenResource((CONST_STRPTR) "devicetree.resource");
	if (DeviceTreeBase == NULL)
	{
		Kprintf("[genet] %s: Failed to open devicetree.resource\n", __func__);
		return ENODEV;
	}

	if (!DT_GetClock(DeviceTreeBase, &unit->clock))
	{
		Kprintf("[genet] %s: no clock in the device tree\n", __func__);
		return ENODEV;
	}

	APTR key = open_ethernet(unit, DeviceTreeBase);
	if (key == NULL)
		return ENODEV;

	const BOOL found = find_mac_address(unit, DeviceTreeBase, key) &&
					   find_registers(unit, DeviceTreeBase, key) &&
					   find_phy(unit, DeviceTreeBase, key) &&
					   find_dma_window(unit, DeviceTreeBase, key) &&
					   find_gpio(unit, DeviceTreeBase);
	DT_CloseKey(key);
	return found ? GENET_OK : ENODEV;
}
